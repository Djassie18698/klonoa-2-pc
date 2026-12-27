// See mixer.hpp. The arithmetic follows runtime/src/iop/spu2.cpp of the recompiler project (the "emulated chip" this is compared
// against), sample by sample instead of in batches of 32.
#include "sd2snd/mixer.hpp"

#include "sd2snd/adpcm.hpp"
#include "gauss.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace sd2snd {

namespace {

constexpr std::uint32_t kBlockSpan = 28u << 12;
constexpr int kStepAt = 0x8000;
// what a voice finds where there is no sound data: a silent last block that does not repeat
constexpr std::uint8_t kNothing[16] = {0, kFlagEnd};

std::int16_t clamp16(std::int32_t v) { return static_cast<std::int16_t>(std::clamp(v, -32768, 32767)); }

// How an envelope or a volume sweep moves (psx-spx, "Envelope Operation depending on Shift/Step/Mode/Direction"): each sample adds
// `count` to a counter, and when it reaches 0x8000 the level moves by `delta`.
struct Rate {
    int count = 0, delta = 0;
    bool slow_top = false, scaled = false;
};
Rate make_rate(int rate, bool decrease, bool exponential, bool never) {
    const int shift = rate >> 2;
    Rate r;
    r.count = never ? 0 : std::max(1, kStepAt >> std::max(0, shift - 11));
    r.delta = (decrease ? -8 + (rate & 3) : 7 - (rate & 3)) << std::max(0, 11 - shift);
    r.slow_top = exponential && !decrease;
    r.scaled = exponential && decrease;
    return r;
}
int count_at(const Rate &r, std::int32_t level) { return r.slow_top && level > 0x6000 && r.count > 1 ? std::max(r.count >> 2, 1) : r.count; }
std::int32_t step_at(const Rate &r, std::int32_t level) { return r.scaled ? (r.delta * level) >> 15 : r.delta; }

}

Mixer::Mixer() { reset(); }

void Mixer::set_memory(SourcePtr memory) {
    memory_ = std::move(memory);
    reset();
}

// LIBSD.IRX's start (read in its code, see README "ADSR"): every voice gets volume 0, pitch 0x3FFF, ADSR1 = ADSR2 = 0 and a start
// address at a silent block; both cores send every voice to the dry and the wet mix; the block-transfer volume is 0x7FFF.
void Mixer::reset() {
    for (Core &k : cores_) {
        for (Voice &v : k.voices) {
            v = Voice{};
            v.start = v.loop = v.next = v.block[0] = v.block[1] = Place{memory_, kIdleBlock};
            v.flags[0] = v.flags[1] = 7;
            v.end = true;
        }
        k.dry = k.wet = 0xFFFFFF;
        k.mvol[0] = k.mvol[1] = 0;
        k.master[0] = k.master[1] = Envelope{};
        k.evol = 0;
        k.bvol[0] = k.bvol[1] = 0;
        k.echo = nullptr;
    }
    cores_[0].bvol[0] = cores_[0].bvol[1] = 0x7FFF;
    stop_input();
}

void Mixer::set_volume(int core, int voice, int side, std::uint16_t value) {
    if (tap && tap(core, static_cast<std::uint32_t>(voice * 0x10 + side * 2), value)) return;
    Voice &v = cores_[core].voices[voice];
    v.vol[side] = value;
    if (!(value & 0x8000u)) v.sweep[side].level = static_cast<std::int16_t>(value << 1);
}
std::uint16_t Mixer::volume(int core, int voice, int side) const { return cores_[core].voices[voice].vol[side]; }
void Mixer::set_pitch(int core, int voice, std::uint16_t value) {
    if (tap && tap(core, static_cast<std::uint32_t>(voice * 0x10 + 4), value)) return;
    cores_[core].voices[voice].pitch = value;
}

void Mixer::apply(int core, std::uint32_t offset, std::uint32_t value) {
    auto held = std::exchange(tap, nullptr);
    if (offset < 0x180) {
        const int voice = static_cast<int>(offset >> 4);
        if ((offset & 0xFu) == 4) set_pitch(core, voice, static_cast<std::uint16_t>(value));
        else set_volume(core, voice, (offset & 0xFu) >> 1, static_cast<std::uint16_t>(value));
    } else if (offset == 0x18C) set_wet(core, value);
    else if (offset == 0x1A0) key_on(core, value);
    else if (offset == 0x1A4) key_off(core, value);
    else if (offset == 0x1000 || offset == 0x1002) set_master_volume(core, static_cast<int>(offset - 0x1000) >> 1, static_cast<std::uint16_t>(value));
    else if (offset == 0x1004) set_effect_volume(core, static_cast<std::int16_t>(value));
    tap = std::move(held);
}
void Mixer::set_adsr(int core, int voice, std::uint16_t adsr1, std::uint16_t adsr2) {
    cores_[core].voices[voice].adsr1 = adsr1;
    cores_[core].voices[voice].adsr2 = adsr2;
}
void Mixer::set_start(int core, int voice, SourcePtr source, std::uint32_t index) { cores_[core].voices[voice].start = Place{std::move(source), index}; }

// A voice keyed on a moment ago still has the level 0 it starts from until its first sample is made; a driver takes 0 for "this
// sound is over", so it reads as 1 until then (the emulated chip works the level out up to now for the same reason).
std::uint16_t Mixer::envelope(int core, int voice) const {
    const Voice &v = cores_[core].voices[voice];
    if (v.phase == kAttack && v.env.level == 0) return 1;
    return static_cast<std::uint16_t>(v.env.level);
}

void Mixer::decode(Voice &v, int slot, bool samples) {
    const std::uint8_t *data = v.next.source ? v.next.source->block(v.next.index) : nullptr;
    if (!data) data = kNothing;
    if (samples) decode_block(data, v.buffer + slot * 28, v.s1, v.s2);
    v.block[slot] = v.next;
    v.flags[slot] = data[1];
    ++v.next.index;
}

// The reader is at the start of block[0]: a loop start there sets the loop address, and the block after it is read ahead, behind a
// last block from the loop address.
void Mixer::enter_block(Voice &v, bool samples) {
    if (v.flags[0] & kFlagLoopStart) {
        v.loop = v.block[0];
        if (v.loop.source) {
            SourcePtr memory;
            std::uint32_t index = 0;
            if (v.loop.source->home(v.loop.index, memory, index)) v.loop = Place{std::move(memory), index};
        }
    }
    if (v.flags[0] & kFlagEnd) v.next = v.loop;
    decode(v, 1, samples);
}

// The reader of a voice whose envelope has ended runs on: it still sets ENDX, and its loop address when it comes by a loop start. The driver
// stops it (pitch 0) at its next pass. A voice that has nothing but one block to go round (libsd's silent one) is left alone.
void Mixer::run_silent(Voice &v) {
    v.position += std::min<std::uint32_t>(v.pitch, 0x3FFFu);
    while (v.position >= kBlockSpan) {
        v.position -= kBlockSpan;
        if (v.flags[0] & kFlagEnd) v.end = true;
        v.block[0] = v.block[1];
        v.flags[0] = v.flags[1];
        enter_block(v, false);
    }
}

void Mixer::start(Voice &v) {
    v.end = false;
    v.next = v.start;
    v.s1 = v.s2 = 0;
    v.position = 0;
    v.phase = kAttack;
    v.env = Envelope{};
    decode(v, 0);
    enter_block(v);
}

void Mixer::key_on(int core, std::uint32_t mask) {
    if (tap && tap(core, 0x1A0, mask)) {  // (replay: it is heard a batch or two later, but the driver must not find the last sound's end)
        for (int i = 0; i < kVoices; ++i)
            if (mask >> i & 1u) cores_[core].voices[i].end = false;
        return;
    }
    for (int i = 0; i < kVoices; ++i)
        if (mask >> i & 1u) start(cores_[core].voices[i]);
}

void Mixer::key_off(int core, std::uint32_t mask) {
    if (tap && tap(core, 0x1A4, mask)) return;
    for (int i = 0; i < kVoices; ++i) {
        Voice &v = cores_[core].voices[i];
        if ((mask >> i & 1u) && v.phase != kOff && v.phase != kRelease) {
            v.phase = kRelease;
            v.env.counter = 0;
        }
    }
}

std::uint32_t Mixer::ended(int core) const {
    std::uint32_t bits = 0;
    for (int i = 0; i < kVoices; ++i)
        if (cores_[core].voices[i].end) bits |= 1u << i;
    return bits;
}

bool Mixer::sounding(int core, int voice) const { return cores_[core].voices[voice].phase != kOff; }

void Mixer::set_master_volume(int core, int side, std::uint16_t value) {
    if (tap && tap(core, static_cast<std::uint32_t>(0x1000 + side * 2), value)) return;
    Core &k = cores_[core];
    k.mvol[side] = value;
    if (!(value & 0x8000u)) k.master[side].level = static_cast<std::int16_t>(value << 1);
}

void Mixer::set_input_volume(std::int16_t left, std::int16_t right) {
    cores_[0].bvol[0] = left;
    cores_[0].bvol[1] = right;
}

void Mixer::start_input(std::function<bool(std::uint8_t *)> pull) {
    pull_ = std::move(pull);
    if (!input_count_) {
        // The buffer is a ring of 512 frames that the chip reads round and round from power-on, and a piece only goes into the half
        // that is not playing: the first piece is heard from the next half boundary on, up to 256 frames (5.3 ms) after the start.
        const unsigned pos = static_cast<unsigned>((rendered_ + input_phase_) % 512), silence = 256 - pos % 256;
        input_read_ = pos;
        for (unsigned i = 0; i < silence; ++i) input_[(pos + i) % 512][0] = input_[(pos + i) % 512][1] = 0;
        input_count_ = silence;
    }
    feed_input();
}

void Mixer::stop_input() {
    pull_ = nullptr;
    input_read_ = input_count_ = 0;
}

// The chip's input buffer is a ring of 512 frames; it asks for the next 256 whenever that many are free.
void Mixer::feed_input() {
    std::uint8_t piece[1024];
    while (pull_ && input_count_ + 256 <= 512) {
        if (!pull_(piece)) break;
        for (unsigned i = 0; i < 256; ++i) {
            const unsigned slot = (input_read_ + input_count_ + i) % 512;
            std::memcpy(&input_[slot][0], piece + i * 2, 2);
            std::memcpy(&input_[slot][1], piece + 512 + i * 2, 2);
        }
        input_count_ += 256;
    }
}

namespace {

void sweep(std::uint16_t reg, int &counter, std::int32_t &level) {
    const bool negative = reg & 0x1000u, decrease = reg & 0x2000u, exponential = reg & 0x4000u;
    Rate rate = make_rate(reg & 0x7F, decrease, exponential, (reg & 0x7Fu) == 0x7Fu);
    if (negative && !rate.scaled) rate.delta = -rate.delta;
    const std::int32_t low = !decrease || (negative && !exponential) ? -0x8000 : 0, high = decrease && negative && !exponential ? 0 : 0x7FFF;
    counter += count_at(rate, level);
    if (counter >= kStepAt) {
        counter = 0;
        level = std::clamp(level + step_at(rate, level), low, high);
    }
}

}

// One sample of a voice before its volumes: the envelope moves, the reader interpolates and moves on.
std::int32_t Mixer::step(Voice &v) {
    Rate rate;
    switch (v.phase) {
    case kAttack: rate = make_rate((v.adsr1 >> 8) & 0x7F, false, v.adsr1 & 0x8000u, (v.adsr1 & 0x7F00u) == 0x7F00u); break;
    case kDecay: rate = make_rate(((v.adsr1 >> 4) & 0xF) << 2, true, true, false); break;
    case kSustain: rate = make_rate((v.adsr2 >> 6) & 0x7F, v.adsr2 & 0x4000u, v.adsr2 & 0x8000u, (v.adsr2 & 0x1FC0u) == 0x1FC0u); break;
    case kRelease: rate = make_rate((v.adsr2 & 0x1F) << 2, true, v.adsr2 & 0x20u, (v.adsr2 & 0x1Fu) == 0x1Fu); break;
    default: return 0;
    }
    v.env.counter += count_at(rate, v.env.level);
    if (v.env.counter >= kStepAt) {
        v.env.counter = 0;
        v.env.level = std::clamp(v.env.level + step_at(rate, v.env.level), 0, 0x7FFF);
    }
    switch (v.phase) {
    case kAttack: if (v.env.level >= 0x7FFF) v.phase = kDecay; break;
    case kDecay: if (v.env.level <= ((v.adsr1 & 0xF) + 1) * 0x800) v.phase = kSustain; break;
    case kRelease: if (v.env.level <= 0) v.phase = kOff; break;
    default: break;
    }
    if (v.phase == kOff) return 0;

    const std::int16_t *const s = v.buffer + (v.position >> 12);
    const std::int16_t *const w = kGauss[(v.position >> 4) & 0xFFu];
    const std::int32_t sample = (s[0] * w[0] >> 15) + (s[1] * w[1] >> 15) + (s[2] * w[2] >> 15) + (s[3] * w[3] >> 15);
    const std::int32_t made = sample * v.env.level >> 15;

    v.position += std::min<std::uint32_t>(v.pitch, 0x3FFFu);
    while (v.position >= kBlockSpan) {
        v.position -= kBlockSpan;
        std::memmove(v.buffer, v.buffer + 28, 28 * sizeof(std::int16_t));
        if (v.flags[0] & kFlagEnd) {
            v.end = true;
            if (!(v.flags[0] & kFlagRepeat)) {  // the sound is over
                v.phase = kOff;
                v.env.level = 0;
            }
        }
        v.block[0] = v.block[1];
        v.flags[0] = v.flags[1];
        enter_block(v);
        if (v.phase == kOff) return 0;  // the sample that ends the sound is not heard on the emulated chip
    }
    return made;
}

void Mixer::state(Archive &a, const Names &names, std::function<bool(std::uint8_t *)> pull) {
    const auto place = [&](Place &p) {
        std::uint32_t name = a.saving() && p.source ? names.name_of(p.source) : 0;
        a.pod(name);
        a.pod(p.index);
        if (a.loading()) p.source = name ? names.source_of(name, p.index) : nullptr;
    };
    for (Core &k : cores_) {
        for (Voice &v : k.voices) {
            a.pod(v.vol);
            a.pod(v.pitch);
            a.pod(v.adsr1);
            a.pod(v.adsr2);
            a.pod(v.sweep);
            place(v.start);
            place(v.loop);
            place(v.next);
            place(v.block[0]);
            place(v.block[1]);
            a.pod(v.flags);
            a.pod(v.end);
            a.pod(v.phase);
            a.pod(v.env);
            a.pod(v.buffer);
            a.pod(v.s1);
            a.pod(v.s2);
            a.pod(v.position);
        }
        a.pod(k.dry);
        a.pod(k.wet);
        a.pod(k.mvol);
        a.pod(k.master);
        a.pod(k.evol);
        a.pod(k.bvol);
        if (a.version < 2) {  // saved before the engine had the echo: it starts with an empty one
            k.echo = std::make_unique<Echo>(0x30, 0x18);
            continue;
        }
        std::uint8_t on = k.echo != nullptr;
        std::uint32_t delay = on ? k.echo->delay() : 0, feedback = on ? k.echo->feedback() : 0;
        a.pod(on);
        a.pod(delay);
        a.pod(feedback);
        if (a.loading()) k.echo = on ? std::make_unique<Echo>(delay, feedback) : nullptr;
        if (k.echo) k.echo->state(a);
    }
    std::uint8_t input = static_cast<bool>(pull_);
    a.pod(input);
    a.pod(input_);
    a.pod(input_read_);
    a.pod(input_count_);
    a.pod(since_feed_);
    a.pod(input_phase_);
    a.pod(rendered_);
    if (a.loading()) {
        pull_ = input ? std::move(pull) : nullptr;
        input_read_ %= 512;
        if (input_count_ > 512) input_count_ = 0;
        for (Core &k : cores_)
            for (Voice &v : k.voices) {
                if (v.phase > kRelease) v.phase = kOff;
                if (v.position >= kBlockSpan) v.position = 0;
            }
    }
}

void Mixer::render(std::int16_t *out, std::size_t frames) {
    for (std::size_t n = 0; n < frames; ++n) {
        std::int32_t core0[2] = {0, 0};
        for (int c = 0; c < kCores; ++c) {
            Core &k = cores_[c];
            std::int32_t dry[2] = {0, 0}, wet[2] = {0, 0};
            for (int i = 0; i < kVoices; ++i) {
                Voice &v = k.voices[i];
                for (int side = 0; side < 2; ++side)
                    if (v.vol[side] & 0x8000u) sweep(v.vol[side], v.sweep[side].counter, v.sweep[side].level);  // moves whether the voice plays or not
                if (v.phase == kOff) {
                    if (v.pitch && !(v.block[0].index == kIdleBlock && v.block[0].source == memory_)) run_silent(v);
                    continue;
                }
                const std::int32_t made = step(v);
                if (solo_ && !(solo_ >> (c * kVoices + i) & 1u)) continue;
                const std::uint32_t bit = 1u << i;
                for (int side = 0; side < 2; ++side) {
                    const std::int32_t volume = v.vol[side] & 0x8000u ? v.sweep[side].level : static_cast<std::int16_t>(v.vol[side] << 1);
                    const std::int32_t part = made * volume >> 15;
                    if (k.dry & bit) dry[side] += part;
                    if (k.wet & bit) wet[side] += part;
                }
            }
            // the block-transfer input (core 0 only): libsd's MMIX sends it to the dry mix and to the reverb
            std::int32_t in[2] = {0, 0};
            if (c == 0 && input_count_) {
                in[0] = input_[input_read_][0] * k.bvol[0] >> 15;
                in[1] = input_[input_read_][1] * k.bvol[1] >> 15;
                input_read_ = (input_read_ + 1) % 512;
                --input_count_;
            }
            // core 1 takes in what core 0 made, at full volume (AVOL 0x7FFF), dry only (MMIX 0xFFC)
            std::int32_t mix[2], send[2];
            for (int side = 0; side < 2; ++side) {
                const std::int32_t from_core0 = c ? core0[side] * 0x7FFF >> 15 : 0;
                mix[side] = clamp16(dry[side]) + in[side] + from_core0;
                send[side] = clamp16(wet[side]) + in[side];
            }
            if (k.echo) {
                std::int32_t echo[2];
                k.echo->run(send, echo, rendered_ & 1u);
                for (int side = 0; side < 2; ++side) mix[side] += echo[side] * k.evol >> 15;
            }
            for (int side = 0; side < 2; ++side) {
                if (k.mvol[side] & 0x8000u) sweep(k.mvol[side], k.master[side].counter, k.master[side].level);
                const std::int32_t made = clamp16(mix[side]) * k.master[side].level >> 15;
                if (c) out[n * 2 + side] = clamp16(made);
                else core0[side] = made;
            }
        }
        ++rendered_;
        if (++since_feed_ >= 32) {
            since_feed_ = 0;
            feed_input();
        }
    }
}

}
