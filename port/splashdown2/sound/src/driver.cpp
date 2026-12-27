// See driver.hpp. Function by function from evidence/PS2SOUND_decompiled.c; the comments name the IRX function and, where the
// behaviour is odd, say that it is the console's.
#include "sd2snd/driver.hpp"

#include "sd2snd/adpcm.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace sd2snd {

namespace {

constexpr unsigned kSounds = 200, kGroups = 25;
constexpr std::uint32_t kSoundMemoryEnd = 0x1D268F;  // LoadCDFile refuses a sound that would end past this SPU2 address
constexpr std::uint32_t kSectorBytes = 2048;

std::uint32_t be32(const std::uint8_t *p) { return static_cast<std::uint32_t>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

constexpr std::uint32_t kSoundMemoryBytes = 0x200000;

}

// The chip's sound memory with the loaded sounds in it, at the addresses the driver gives them. It is one memory and not a buffer a
// sound, because a voice keeps the loop address of the last looping sound it played: the reader runs on to there behind the last block of a
// sound that does not loop, and what it reads ahead there is in the last three samples of the sound.
struct SoundMemory : BlockSource {
    using Bytes = std::vector<std::uint8_t>;
    std::shared_ptr<Bytes> data = blank();  // copied before a write when somebody else holds it too (a run-ahead checkpoint)
    std::uint32_t used = 0;  // nothing was ever written behind it
    static std::shared_ptr<Bytes> blank() {
        static const std::shared_ptr<Bytes> one = [] {
            auto bytes = std::make_shared<Bytes>(kSoundMemoryBytes, std::uint8_t{0});
            std::fill_n(bytes->begin() + Mixer::kIdleBlock * 16, 16, std::uint8_t{7});
            return bytes;
        }();
        return one;
    }
    const std::uint8_t *block(std::uint32_t index) override { return data->data() + static_cast<std::size_t>(index % (kSoundMemoryBytes / 16)) * 16; }
    void write(std::uint32_t address, const std::uint8_t *from, std::size_t bytes) {
        if (address >= kSoundMemoryBytes) return;
        bytes = std::min<std::size_t>(bytes, kSoundMemoryBytes - address);
        own();
        std::memcpy(data->data() + address, from, bytes);
        used = std::max(used, static_cast<std::uint32_t>(address + bytes));
    }
    void own() {
        if (data.use_count() > 1) data = std::make_shared<Bytes>(*data);
    }
};

namespace {

// The file a stream slot (or a left/right pair of slots) plays, read 12 sectors at a time as the driver did.
struct StreamFile {
    DiscReader &disc;
    std::uint32_t lsn;
    std::vector<std::uint8_t> chunk[2];
    std::uint32_t chunk_at[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    unsigned oldest = 0;
    bool failed = false;
    StreamFile(DiscReader &d, std::uint32_t first) : disc(d), lsn(first) {}
    const std::uint8_t *at(std::uint32_t offset) {  // 16 bytes at a multiple of 16
        constexpr std::uint32_t kChunk = 12 * kSectorBytes;
        const std::uint32_t index = offset / kChunk;
        for (unsigned i = 0; i < 2; ++i)
            if (chunk_at[i] == index) return chunk[i].data() + offset % kChunk;
        const unsigned i = oldest;
        oldest ^= 1u;
        chunk[i].assign(kChunk, 0);
        chunk_at[i] = index;
        if (!disc.read(lsn + index * 12, 12, chunk[i].data())) failed = true;
        return chunk[i].data() + offset % kChunk;
    }
};

// LoadCDFile's upload of a file read whole into `file`: everything behind the first 0x40 bytes, with the loop flags ORed in
// (see LoadCDFile for where they land).
void upload(SoundMemory &memory, std::uint32_t address, std::vector<std::uint8_t> &file, std::uint32_t sectors, std::uint32_t bytes, bool loop) {
    if (loop) {
        file[0x41] |= 6;
        const std::uint32_t pieces = (sectors + 38) / 39;
        const std::uint32_t last_piece_bytes = bytes - (pieces - 1) * 39 * kSectorBytes;
        // first piece: (bytes - 0x40) + 0xC731 with the buffer at 0xC740; a later piece: its bytes + 0xC731
        const std::uint32_t flag = pieces == 1 ? bytes - 0x4F : (pieces - 1) * 39 * kSectorBytes + last_piece_bytes - 0xF;
        if (flag < file.size()) file[flag] |= 3;
    }
    memory.write(address, file.data() + 0x40, bytes - 0x40);
}

}

struct Driver::Sound {     // gSounds[i], 0x18 bytes
    std::int32_t group = 0;                // +0x00 (zero until first loaded: the IRX's bss)
    std::uint32_t address = 0;             // +0x04 the SPU2 address of its data, 0 = not loaded
    std::uint32_t duration = 0;            // +0x08 ms
    std::uint8_t dry = 0;                  // +0x0C 1 = not sent to the reverb
    std::int16_t vol_l = 0, vol_r = 0;     // +0x0E, +0x10 (set to 100, never used for loaded sounds)
    std::uint16_t pitch = 0;               // +0x12
    std::uint8_t stereo = 0;               // +0x14 'L' / 'R' half of a pair; only the host-file loader sets it
    std::uint8_t loop = 0;                 // +0x15
};

// One channel of a stream as the voice sees it. On the console the voice loops round a 0x6000 byte window of sound memory that the
// stream thread keeps refilling, so what is heard is the file's blocks one after the other; where the driver patched block flags
// or data on the way, block() does the same:
//  - not looping, 0x6000 bytes or more a channel: the block before the last gets flags 1 (the voice stops after it), the last 7;
//  - looping: the last block is replaced by zeros and the flags of the one before it are cleared, then the file starts over
//    (ReadNextIStreamBufferCD);
//  - a short file is uploaded as it is, with its own flags.
// A looping file of one channel is the exception: the driver's code for the end of such a file is faulty (it halves the bytes that are
// left, which is right for a left/right pair only), so what is heard there is not the file from its start. LoopWindow is that code.
struct LoopWindow {  // the fields of gStreams[i] it uses, and the driver's buffers
    std::uint8_t sound[0x6000] = {};    // the slot's window of sound memory
    std::uint8_t buffer[0x6000] = {};   // +0x95C gStreamingVagBuffer: what goes there next
    std::uint8_t temp[0x10000] = {};    // gTempReadNextBuffer (one for all streams there; here from 0x1000 on)
    std::uint8_t saved[0x800] = {};     // +0x140
    std::int32_t first = 0, last = 0;   // +0x130, +0x134 the file's sectors
    std::int32_t next = 0;              // +0x138
    std::int32_t skip = 0;              // +0x13C bytes of the next sector that were used already
    std::int32_t saved_bytes = 0;       // +0x940
    std::int32_t bytes = 0;             // +0x944
    std::uint8_t half = 0;              // +0x950
    std::uint8_t wanted = 0;            // +0x951 the next half must be read
    std::uint8_t state = 0;             // +0x955

    bool preload(DiscReader &disc);     // PreLoadStreamCD
    void transfer();                    // XferNextStreamBuffer
    bool read_next(DiscReader &disc);   // ReadNextStreamBufferCD
    void archive(Archive &a);
};

struct StreamSource : BlockSource {
    std::shared_ptr<StreamFile> file;
    std::uint32_t base = 0, stride = 16, count = 0;
    bool loop = false, small = false;
    std::shared_ptr<LoopWindow> window;
    std::shared_ptr<SoundMemory> memory;  // and the slot's window in it, for what a voice reads there when the stream is over
    std::uint32_t address = 0, halves = 0;  // halves of the window filled so far
    std::uint8_t scratch[16] = {};
    const std::uint8_t *block(std::uint32_t index) override;
    bool home(std::uint32_t index, SourcePtr &in, std::uint32_t &at) override;
    std::uint32_t half_start(std::uint32_t half) const { return half * 0x300 - (half >= 2 && stride == 16 ? 4 : 0); }  // a one-channel file starts 0x40 bytes in
    void fill(std::uint32_t half);
    void fill_window(const LoopWindow &w) { memory->write(address, w.sound, sizeof w.sound); }
};

struct Driver::Stream {    // gStreams[i], 0x964 bytes
    std::int32_t group = -1;               // +0x000
    std::int16_t vol_l = 100, vol_r = 100; // +0x00E, +0x010 percent
    std::uint16_t play_pitch = 0x1000;     // +0x012
    std::uint8_t free = 1;                 // +0x020
    std::uint8_t preload_requested = 0;    // +0x021
    std::uint8_t play_requested = 0;       // +0x022
    std::int32_t handle = 0;               // +0x024 voice handle
    std::uint8_t stop_requested = 0;       // +0x028
    std::uint8_t playing = 0;              // +0x029
    std::uint16_t pitch = 0x1000;          // +0x02C the file's own
    std::uint32_t lsn = 0xFFFFFFFFu;       // +0x130
    std::uint32_t last = 0xFFFFFFFFu;      // +0x134
    std::uint32_t bytes = 0;               // +0x944
    std::uint32_t duration = 0;            // +0x94C ms
    std::uint8_t loop = 0;                 // +0x952
    std::uint8_t side = 0;                 // +0x953 'L', 'R' or 0 (mono)
    std::uint8_t slot = 0;                 // +0x956
    std::int16_t partner = -1;             // +0x958 the other slot of a stereo pair
    std::uint32_t notify = 0;              // +0x960 EE address told when the stream starts
    std::shared_ptr<StreamSource> source;  // stands for the slot's window of sound memory (+0x004)
};

struct Driver::Voice {     // gVoices[core][voice], 0x38 bytes
    std::int16_t pct_l = 0, pct_r = 0;             // +0x00, +0x02
    std::int16_t cur_l = 0, cur_r = 0;             // +0x04, +0x06 what the chip has now
    std::int16_t vol_rem = 0, vol_acc = 0;         // +0x08, +0x0A
    std::int16_t last_us = 0;                      // +0x0C the stream thread's clock for this voice
    std::int32_t vol_rate = 0;                     // +0x10 volume units per second, 0 = the default slew
    std::int16_t tgt_l = 0, tgt_r = 0;             // +0x14, +0x16
    std::uint16_t pitch = 0x1000;                  // +0x18
    std::uint8_t paused = 0;                       // +0x1A
    std::uint32_t saved_pitch = 0x1000;            // +0x1C
    std::int16_t pitch_rem = 0, pitch_acc = 0, pitch_rate = 0;  // +0x20, +0x22, +0x24
    std::uint16_t pitch_tgt = 0;                   // +0x26
    std::int32_t partner = -1;                     // +0x28 handle of the other voice of a stereo pair
    std::uint8_t phase = 0;                        // +0x2C 'L' / 'R': that side is played inverted
    std::uint8_t playing = 0;                      // +0x2D
    std::uint8_t is_stream = 0;                    // +0x2E
    std::uint8_t stop_when_silent = 0;             // +0x2F
    Sound *sound = nullptr;                        // +0x30
    Stream *stream = nullptr;                      // +0x34
};

bool LoopWindow::preload(DiscReader &disc) {
    std::uint8_t *const b = buffer;
    if (!disc.read(static_cast<std::uint32_t>(first), 12, b)) return false;
    b[0x41] |= 6;
    b[0x5FF1] |= 3;
    std::memcpy(sound, b + 0x40, 0x5FC0);
    if (!disc.read(static_cast<std::uint32_t>(first + 12), 12, b)) return false;
    next = first + 24;
    std::int32_t end = 0x6000;
    if (last < next) {
        end = std::min(bytes - 0x6000, 0x6000);
        state = end < 0x3000 ? 2 : 3;
    }
    b[1] |= 6;
    if (state == 0) b[end - 0xF] |= 3;
    else if (end >= 0x20) {
        b[end - 0x1F] = 1;
        b[end - 0xF] = 7;
    }
    return true;
}

void LoopWindow::transfer() {
    const std::uint32_t at = half ? 0x3000 : 0;
    std::memcpy(sound + at, buffer + at, 0x3000);
    if (state == 0) wanted = 1;
    if (state > 1) {
        --state;
        half = half ? 0 : 1;
    }
}

bool LoopWindow::read_next(DiscReader &disc) {
    std::uint8_t nothing = 0;
    const auto t = [&](std::int32_t at) -> std::uint8_t & { return at >= -0x1000 && at < 0xF000 ? temp[0x1000 + at] : nothing = 0; };
    const auto read = [&](std::int32_t sectors, std::int32_t at) {
        return sectors > 0 && at >= -0x1000 && at + sectors * 0x800 <= 0xF000 && disc.read(static_cast<std::uint32_t>(next), static_cast<std::uint32_t>(sectors), temp + 0x1000 + at);
    };
    const auto halved = [](std::int32_t v) { return (v < 0 ? v + 1 : v) >> 1; };
    const std::int32_t rest = bytes & 0x7FF;  // bytes of the file in its last sector
    const bool second = half != 0;
    std::int32_t to = second ? 0x3000 : 0, size = 0x3000, left = 0;
    bool exact = false, kept = false;
    half = second ? 0 : 1;
    if (saved_bytes < 1) {
        if (!read(skip < 1 ? 6 : 7, 0)) return false;
        next += 6;
    } else {
        for (std::int32_t i = 0; i < saved_bytes && i < 0x800; ++i) t(i) = saved[i];
        next = last + 1;
    }
    // the rest of this half comes from the file's start again, behind its first 0x40 bytes
    const auto start_over = [&](std::int32_t missing, std::int32_t read_to, std::int32_t shift_at) {
        std::int32_t sectors = missing >> 11;
        left = missing & 0x7FF;
        if (left > 0) ++sectors;
        if (sectors <= 0) return true;
        if (!read(sectors, read_to)) return false;
        next += sectors;
        for (std::int32_t i = 0; i < missing; ++i) t(shift_at + i) = t(shift_at + i + 0x40);
        if (left > 0) --next;
        if (left > 0x40) left -= 0x40;
        else if (left < 0x40) {
            left = 0x800 - (0x40 - left);
            --next;
        } else {
            left = 0;
            exact = true;
        }
        return true;
    };
    if (last < next) {
        size = saved_bytes;
        if (size < 1) {
            size = bytes - (skip + (next - 6 - first) * 0x800);
            next = first;
            if (size < 1 && skip < 1) {
                if (!read(12, 0)) return false;
                next += 12;
                size = halved(bytes);
                skip = 0;
                if (second) {
                    std::memset(buffer + 0x2FF0, 0, 0x10);
                    buffer[0x2FE1] = 0;
                } else {
                    std::memset(buffer + 0x5FF0, 0, 0x10);
                    buffer[0x5FE1] = 0;
                }
            } else {
                const std::int32_t from = std::max(skip, 0);
                for (std::int32_t i = 0; i < 0x10; ++i) t(size + from - 0x10 + i) = 0;
                t(size + from - 0x1F) = 0;
                const std::int32_t missing = 0x3000 - size;
                if (missing > 0) {
                    if (!start_over(missing, size + from, size + from)) return false;
                    size += missing;
                }
            }
        } else saved_bytes = 0;
    } else if (next >= last) {
        size = halved(bytes - (skip + (next - 6 - first) * 0x800));
        if (skip > 0) {
            if (rest - 0x40 < 0x800 - skip) {
                next = first;
                size = rest + 0x27C0;
            } else {
                const std::int32_t more = rest - 0x40 - (0x800 - skip);
                size = 0x3000;
                for (std::int32_t i = 0; i < more; ++i) saved[i] = t(skip + i + 0x3000);
                for (std::int32_t i = 0; i < 0x10; ++i)
                    if (more - 0x20 + i >= 0) saved[more - 0x20 + i] = 0;
                if (more >= 0x1F) saved[more - 0x1F] = 0;
                saved_bytes = more;
                kept = true;
                next = first;
            }
        }
        if (!kept) {
            const std::int32_t from = skip < 1 ? 0 : rest - 0x40;
            for (std::int32_t i = 0; i < 0x10; ++i) t(size + from - 0x10 + i) = 0;
            t(size + from - 0x1F) = 0;
            const std::int32_t missing = 0x3000 - size;
            if (missing > 0) {
                if (!start_over(missing, size + from, size + std::max(skip, 0))) return false;
                size = 0x3000;
            }
        }
    }
    for (std::int32_t i = 0; i < size && to + i < 0x6000; ++i) buffer[to + i] = t(skip + i);
    if (left > 0) skip = left;
    if (exact) skip = 0;
    const auto flag = [&](std::int32_t at) -> std::uint8_t & { return at >= 0 && at < 0x6000 ? buffer[at] : nothing = 0; };
    if (second) {
        if (state == 0) flag(to + size - 0xF) |= 3;
        else flag(to + size - 0xF) = 3;
    } else {
        flag(to + 1) |= 6;
        if (state != 0) flag(size < 0x20 ? 0x5FF1 : to + size - 0xF) = 3;
    }
    return true;
}

void LoopWindow::archive(Archive &a) {
    a.pod(sound);
    a.pod(buffer);
    a.pod(temp);
    a.pod(saved);
    a.pod(first);
    a.pod(last);
    a.pod(next);
    a.pod(skip);
    a.pod(saved_bytes);
    a.pod(bytes);
    a.pod(half);
    a.pod(wanted);
    a.pod(state);
    if (a.loading() && (saved_bytes < 0 || saved_bytes > 0x800)) saved_bytes = 0;
}

const std::uint8_t *StreamSource::block(std::uint32_t index) {
    if (!count) return nullptr;
    const bool at_window = index == 0 || (index >= half_start(2) && (index - half_start(2)) % 0x600 == 0);
    if (loop) index %= count;
    else if (index >= count) return nullptr;
    if (loop && index == count - 1) {
        std::memset(scratch, 0, sizeof scratch);
        return scratch;
    }
    std::memcpy(scratch, file->at(base + index * stride), 16);
    if (loop) {
        if (index + 2 == count) scratch[1] = 0;
    } else if (small) {
        if (index + 1 == count) scratch[1] |= kFlagEnd;
    } else if (index + 2 == count) scratch[1] = kFlagEnd;
    else if (index + 1 == count) scratch[1] = 7;
    if (!small && at_window) scratch[1] |= kFlagLoopStart;
    return scratch;
}

bool StreamSource::home(std::uint32_t index, SourcePtr &in, std::uint32_t &at) {
    if (!small && index >= half_start(2)) index = (index - half_start(2)) % 0x600;
    in = memory;
    at = address / 16 + index;
    return true;
}

// The upload of one half of the window (XferNextStreamBuffer; the first two are PreLoadStreamCD's). The first four halves were read by the preload,
// whole sectors, so behind a file that ends in them come the bytes that follow it on the disc. (A voice whose sound is over runs on through the
// window, and those bytes have no flag that would send it back: it goes on into the next slot, and its loop address with it.)
void StreamSource::fill(std::uint32_t half) {
    std::uint8_t bytes[0x3000];
    std::uint32_t n = 0;
    for (const std::uint32_t from = half_start(half), end = half_start(half + 1); from + n < end; ++n) {
        const std::uint8_t *b = block(from + n);
        if (!b && half < 4 && (stride == 32 || !small) && (n || half < 2)) b = file->at(base + (from + n) * stride);
        if (!b) break;
        std::memcpy(bytes + n * 16, b, 16);
    }
    if (!small && (half & 1u) && half_start(half) + n == half_start(half + 1) && half_start(half + 1) <= count && !(bytes[n * 16 - 15] & kFlagEnd)) bytes[n * 16 - 15] |= 3;
    memory->write(address + (half & 1u) * 0x3000, bytes, n * 16);
}

namespace {

std::uint32_t slot_address(std::uint32_t slot) { return slot * 0x6000u + 0x15020u; }  // gStreams[i] +4

struct Handle {
    unsigned core, number;
};
// DecodeVoiceInst: handle = instance << 6 | voice << 1 | core
Handle decode(std::int32_t handle) { return {static_cast<unsigned>(handle) & 1u, static_cast<unsigned>(handle >> 1) & 0x1Fu}; }

void say(Host &host, const char *format, ...) __attribute__((format(printf, 2, 3)));
void say(Host &host, const char *format, ...) {
    char text[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    host.print(text);
}

}

Driver::Driver(DiscReader &disc, Host &host)
    : disc_(disc), host_(host), memory_(std::make_shared<SoundMemory>()), sounds_(new Sound[kSounds]), voices_(new Voice[Mixer::kCores * Mixer::kVoices]) {
    std::fill(std::begin(group_volume_), std::end(group_volume_), 0);
    mixer_.set_memory(memory_);
}

Driver::~Driver() = default;

Driver::Voice *Driver::voice(unsigned core, unsigned number) {
    return core < 2 && number < static_cast<unsigned>(Mixer::kVoices) ? &voices_[core * Mixer::kVoices + number] : nullptr;
}
Driver::Voice *Driver::voice(std::int32_t handle) {
    const Handle h = decode(handle);
    return voice(h.core, h.number);  // a voice number of 24..31 would run into the next core's voices on the console; nothing sends one
}

// The group whose volume applies to a voice: its sound's, else its stream's. (A voice with neither made the IRX read through a
// null pointer; nothing audible depends on it, here that is "no group".)
int Driver::group_of(const Voice &v) const { return v.sound ? v.sound->group : v.stream ? v.stream->group : -1; }

// percent to a chip volume, with the group's volume: the IRX's "(pct * 0x3FFF) / 100, then * gGroupVolume / 100" in unsigned 32 bits
std::uint32_t Driver::scaled(std::int32_t percent, int group) const {
    std::uint32_t v = static_cast<std::uint32_t>((percent * 0x3FFF) / 100);
    if (group >= 0 && group < static_cast<int>(kGroups)) v = (v * static_cast<std::uint32_t>(group_volume_[group])) / 100;
    return v;
}

// RampVolume: mode 0 = left only, 1 = right only, 2 = both
void Driver::ramp_volume(Voice &v, std::int16_t step, int left, int right, int mode) {
    if (mode == 0 || mode == 2) {
        if (left < v.cur_l) {
            v.cur_l = static_cast<std::int16_t>(v.cur_l - step);
            if (v.cur_l < left) v.cur_l = static_cast<std::int16_t>(left);
        } else if (v.cur_l < left) {
            v.cur_l = static_cast<std::int16_t>(v.cur_l + step);
            if (left < v.cur_l) v.cur_l = static_cast<std::int16_t>(left);
        }
    }
    if (mode == 1 || mode == 2) {
        if (right < v.cur_r) {
            v.cur_r = static_cast<std::int16_t>(v.cur_r - step);
            if (v.cur_r < right) v.cur_r = static_cast<std::int16_t>(right);
        } else if (v.cur_r < right) {
            v.cur_r = static_cast<std::int16_t>(v.cur_r + step);
            if (right < v.cur_r) v.cur_r = static_cast<std::int16_t>(right);
        }
    }
    v.cur_l = std::clamp<std::int16_t>(v.cur_l, 0, 0x3FFF);
    v.cur_r = std::clamp<std::int16_t>(v.cur_r, 0, 0x3FFF);
}

// the two volume registers of a voice, a side whose phase flag matches as 0x7FFF - v (same loudness, inverted)
void Driver::write_volumes(unsigned core, unsigned number, const Voice &v) {
    mixer_.set_volume(core, number, 0, static_cast<std::uint16_t>(v.phase == 'L' ? 0x7FFF - v.cur_l : v.cur_l));
    mixer_.set_volume(core, number, 1, static_cast<std::uint16_t>(v.phase == 'R' ? 0x7FFF - v.cur_r : v.cur_r));
}
void Driver::write_pitch(unsigned core, unsigned number, std::uint16_t pitch) { mixer_.set_pitch(core, number, pitch); }

// VMIXEL / VMIXER of a core with one voice's bit set or cleared, as the IRX writes them from gReverbedVoicesCoreN
void Driver::set_reverb_bit(unsigned core, unsigned number, bool on) {
    const std::uint32_t bit = 1u << (number & 0x1Fu);
    mixer_.set_wet(core, on ? reverbed_[core] | bit : reverbed_[core] & ~bit);
    reverbed_[0] = mixer_.wet(0);
    reverbed_[1] = mixer_.wet(1);
}

void Driver::init_voice(unsigned core, unsigned number) {
    if (Voice *v = voice(core, number)) *v = Voice{};
}

// InitStream (with InitSound)
void Driver::init_stream(Stream &s, unsigned slot, bool stop_requested) {
    s = Stream{};
    s.slot = static_cast<std::uint8_t>(slot);
    s.stop_requested = stop_requested;
}

void Driver::notify(std::uint32_t address, std::uint32_t value) {
    if (address) host_.write_ee32(address, value);
}

// ---------------------------------------------------------------------------------------------------------------- the RPC side

std::uint32_t Driver::rpc(std::uint32_t server, std::uint32_t function, const void *send, std::size_t send_size, std::uint32_t reply[8]) {
    std::uint32_t result;
    if (server == kServerNormal) {
        std::uint32_t words[76] = {};  // the driver's buffer for normal calls is 300 bytes, cleared by the EE before each call
        std::memcpy(words, send, std::min<std::size_t>(send_size, 300));
        result = normal(function, words);
    } else if (server == kServerBatch1 || server == kServerBatch2) {
        // RpcRouteBatch: only marks the batch as waiting; ServiceVoices executes it on the next pass
        if (function == (server == kServerBatch1 ? kBatch1 : kBatch2)) {
            std::vector<std::uint8_t> copy(kBatchBytes, 0);
            std::memcpy(copy.data(), send, std::min(send_size, kBatchBytes));
            batches_[server == kServerBatch1 ? 0 : 1].push_back(std::move(copy));
            result = 0;
        } else {
            host_.print("Unknown Batch Rpc command");
            result = kUnknownCommand;
        }
        return_ = result;
    } else {
        result = kUnknownCommand;
    }
    if (reply) {
        std::memset(reply, 0, 32);
        reply[0] = result;
    }
    return result;
}

// what core 0's block transfer asks for: the next 1024 bytes of the film buffer, round and round
std::function<bool(std::uint8_t *)> Driver::movie_pull() {
    return [this](std::uint8_t *out) {
        if (!host_.read_iop(movie_buffer_ + movie_position_, out, 1024)) std::memset(out, 0, 1024);
        movie_position_ = (movie_position_ + 1024) % 0x6000u;
        return true;
    };
}

// RpcRouteNormal
std::uint32_t Driver::normal(std::uint32_t fn, const std::uint32_t *w) {
    if (fn < 40) ++stats.commands[fn];
    switch (fn) {
    case kSetMasterVolume: SetMasterVolume(w); return_ = 0; break;
    case kSetMasterReverb: SetMasterReverb(w); return_ = 0; break;
    case kPauseGroup: PauseGroup(w); return_ = 0; break;
    case kStopVoice: StopVoice(w); return_ = 0; break;
    case kPlaySound: PlaySound(w); return_ = 0; break;
    case kAreBatchesWaiting: return_ = !batches_[0].empty() || !batches_[1].empty(); break;
    case kIsPlaying: return_ = IsPlaying(w); break;
    case kShowMemoryUsed:
        say(host_, "sound memory: streams 0x15020..0x%X, sounds up to 0x%X", static_cast<unsigned>(streams_.size()) * 0x6000u + 0x15020u, next_vag_address_);
        return_ = 0;
        break;
    case kGetMovieStatus: return_ = (movie_buffer_ + movie_position_) & 0xFFFFFFu; break;  // sceSdBlockTransStatus
    case kGetMovieSoundBuffer: return_ = host_.movie_buffer(static_cast<std::uint32_t>(static_cast<std::int32_t>(w[0]) >> 16)); break;
    case kStopMovieSound:
        mixer_.set_input_volume(0, 0);
        mixer_.stop_input();
        movie_started_ = false;
        movie_stop_address_ = (movie_buffer_ + movie_position_) & 0xFFFFFFu;
        return_ = 0;
        break;
    case kPauseMovieSound:
        // toggles: stop the block transfer and remember where it was, or start it again
        if (movie_paused_) {
            if (movie_started_) mixer_.start_input(movie_pull());
        } else {
            mixer_.stop_input();
            movie_stop_address_ = (movie_buffer_ + movie_position_) & 0xFFFFFFu;
        }
        movie_paused_ = !movie_paused_;
        return_ = 0;
        break;
    case kStartMovieSound:
        // sceSdBlockTrans(0, write | loop, buffer, 0x6000): core 0 plays the buffer round and round, 1024 bytes at a time
        movie_buffer_ = host_.movie_buffer(static_cast<std::uint32_t>(static_cast<std::int32_t>(w[0]) >> 16));
        movie_position_ = 0;
        mixer_.set_input_volume(0x7FFF, 0x7FFF);
        mixer_.stop_input();
        mixer_.start_input(movie_pull());
        movie_started_ = true;
        movie_paused_ = false;
        return_ = 0;
        break;
    case kInitMovieSound: {
        // sets the pitch field of slot (w0 >> 16); the game passes the slot in the low half, so this is always slot 0
        const std::uint32_t slot = static_cast<std::uint32_t>(static_cast<std::int32_t>(w[0]) >> 16);
        if (slot < streams_.size()) streams_[slot].pitch = 0x1000;
        return_ = 0;
        break;
    }
    case kGetSoundPitch: {
        const std::uint32_t id = w[0] >> 16;
        return_ = w[1] == 0 ? (id < kSounds ? sounds_[id].pitch : 0) : (id < streams_.size() ? streams_[id].pitch : 0);
        break;
    }
    case kGetSoundDuration: {
        const std::uint32_t id = w[0] >> 16;
        return_ = w[1] == 0 ? (id < kSounds ? sounds_[id].duration : 0) : (id < streams_.size() ? streams_[id].duration : 0);
        break;
    }
    case kLoadSoundCD: return_ = LoadSoundCD(w); break;
    case kLoadSound:
        // loads from the development host's file system ("host0:"); the retail game never sends it
        host_.print("LoadSound (host file) is not supported");
        return_ = 0xFFFFFFFFu;
        break;
    case kClearMemory: return_ = ClearMemory(w); break;
    case kInit: return_ = Init(w); break;
    default:
        // this includes 11 (StopAllVoices), which the game sends as a normal call although the driver only knows it in a batch:
        // the console answers -104 and stops nothing. Kept.
        say(host_, "Unknown Normal Rpc command %u", fn);
        ++stats.unknown;
        return_ = kUnknownCommand;
        break;
    }
    return return_;
}

// one command of a batch (the switch of ProcessBatch)
void Driver::batched(std::uint32_t cmd, const std::uint32_t *w) {
    if (cmd < 40) ++stats.commands[cmd];
    cost_us_ += cmd == kPlaySound ? timing.play : timing.settings;
    std::uint32_t copy[66];
    switch (cmd) {
    case kSetMasterReverb: SetMasterReverb(w); break;
    case kSetMasterVolume: SetMasterVolume(w); break;
    case kLoadStream: host_.print("LoadStream (host file) is not supported"); break;
    case kLoadStreamCD: LoadStreamCD(w); break;
    case kPlaySound: PlaySound(w); break;
    case kStopVoice: StopVoice(w); break;
    case kPauseVoice: PauseVoice(w); break;
    case kStopAllVoices: StopAllVoices(); break;
    case kFadeOutAllVoices: FadeOutAllVoices(); break;
    case kReverbSound: ReverbSound(w); break;
    case kPanVoice: PanVoice(w); break;
    case kPitchVoice: std::memcpy(copy, w, sizeof copy); PitchVoice(copy); break;
    case kVolumeVoice: VolumeVoice(w); break;
    case kReverbVoice: ReverbVoice(w); break;
    case kSettingsVoice: std::memcpy(copy, w, sizeof copy); SettingsVoice(copy); break;
    case kVolumeGroup: VolumeGroup(w); break;
    case kPauseGroup: PauseGroup(w); break;
    case kStopGroup: StopGroup(w); break;
    case kReverbGroup: ReverbGroup(w); break;
    default: break;  // ProcessBatch ignores anything else
    }
}

// ProcessBatch: u32 count, u32 sequence, then 268 bytes a command
void Driver::process_batch(const std::vector<std::uint8_t> &batch) {
    std::uint32_t count;
    std::memcpy(&count, batch.data(), 4);
    return_ = 0;
    for (std::uint32_t i = 0; i < count && i < 64; ++i) {
        std::uint32_t words[67];
        std::memcpy(words, batch.data() + 8 + i * 268, 268);
        batched(words[0], words + 1);
    }
}

// for tools: a command as the recorded driver executed it (its handler was entered), whichever way it came in
void Driver::exec(std::uint32_t command, const std::uint32_t *args) {
    std::uint32_t words[76] = {};
    std::memcpy(words, args, 16 * 4);
    switch (command) {
    case kPauseVoice: case kStopAllVoices: case kFadeOutAllVoices: case kReverbSound: case kPanVoice: case kPitchVoice: case kVolumeVoice:
    case kReverbVoice: case kSettingsVoice: case kVolumeGroup: case kStopGroup: case kReverbGroup: case kLoadStreamCD: case kLoadStream:
        batched(command, words);
        break;
    default: normal(command, words); break;
    }
}

// ------------------------------------------------------------------------------------------------------------------- commands

// Init: w0 = number of stream slots
std::uint32_t Driver::Init(const std::uint32_t *w) {
    const std::uint32_t slots = std::min<std::uint32_t>(w[0], 64);
    next_vag_address_ = slots * 0x6000u + 0x15020u;
    streams_.assign(slots, Stream{});
    for (std::uint32_t i = 0; i < slots; ++i) init_stream(streams_[i], i, false);
    mixer_.reset();  // sceSdInit(0)
    // both cores: effect (reverb) enabled in mode 7 "echo" with delay 0x30 and feedback 0x18, effect volume 0, every voice to the
    // dry and the wet mix, master volume 0x3FFF
    for (int core = 0; core < 2; ++core) {
        mixer_.set_echo(core, 0x30, 0x18);
        mixer_.set_effect_volume(core, 0);
        mixer_.set_wet(core, 0xFFFFFF);
        mixer_.set_dry(core, 0xFFFFFF);
        mixer_.set_master_volume(core, 0, 0x3FFF);
        mixer_.set_master_volume(core, 1, 0x3FFF);
    }
    reverbed_[0] = mixer_.wet(0);
    reverbed_[1] = mixer_.wet(1);
    for (unsigned i = 0; i < kGroups; ++i) {
        group_volume_[i] = 100;
        group_pause_[i] = 0;
    }
    init_done_ = true;
    return 0x302;
}

// SetMasterReverb: w0 relative, w1 depth %, w2 delay, w3 feedback (-1 -1 = leave the echo as it is)
void Driver::SetMasterReverb(const std::uint32_t *w) {
    if (w[0] == 0) reverb_ = static_cast<std::int16_t>((static_cast<std::int32_t>(w[1]) * 0x3FFF) / 100);
    else reverb_ = static_cast<std::int16_t>(reverb_ * static_cast<std::int16_t>(w[1]));
    if (reverb_ > 0x3FFF) reverb_ = 0x3FFF;
    if (reverb_ < 0) reverb_ = 0;
    if (w[2] != 0xFFFFFFFFu || w[3] != 0xFFFFFFFFu)  // the echo is set again, its memory cleared (console: that takes about 60 ms, here none)
        for (int core = 0; core < 2; ++core) mixer_.set_echo(core, w[2], w[3]);
    mixer_.set_effect_volume(0, reverb_);
    mixer_.set_effect_volume(1, reverb_);
}

// SetMasterVolume: w0 relative, w1 volume %
void Driver::SetMasterVolume(const std::uint32_t *w) {
    if (w[0] == 0) volume_ = (static_cast<std::int32_t>(w[1]) * 0x3FFF) / 100;
    else volume_ = (volume_ * static_cast<std::int32_t>(w[1])) / 100;
    for (int core = 0; core < 2; ++core)
        for (int side = 0; side < 2; ++side) mixer_.set_master_volume(core, side, static_cast<std::uint16_t>(volume_));
    // console: the voices of streams also get their volume registers written straight from the master volume
    for (unsigned core = 0; core < 2; ++core)
        for (unsigned n = 0; n < 24; ++n) {
            Voice &v = *voice(core, n);
            if (v.playing != 1 || !v.is_stream || !v.stream) continue;
            const Stream &s = *v.stream;
            std::uint32_t l = 0, r = 0;
            if (s.side != 'R') l = static_cast<std::uint32_t>((volume_ * s.vol_l) / 100);
            if (s.side != 'L') r = static_cast<std::uint32_t>((volume_ * s.vol_r) / 100);
            mixer_.set_volume(core, n, 0, static_cast<std::uint16_t>(l));
            mixer_.set_volume(core, n, 1, static_cast<std::uint16_t>(r));
        }
}

// LoadCDFile: reads the file (sceCdRead, 39 sectors at a time), fills the sound's entry, uploads everything behind the first
// 0x40 bytes. With `loop` it ORs loop flags into the data: 6 into the first uploaded block, 3 into the last block of the LAST
// 39-sector piece. In a file of one piece (up to 39 sectors) that address is worked out without the 0x40 bytes that were skipped,
// so the flag lands four blocks before the last one and the loop is 112 samples shorter than the file. Console behaviour, kept.
std::int32_t Driver::LoadCDFile(unsigned id, std::uint32_t lsn, std::uint32_t sectors, std::uint32_t bytes, std::uint8_t group, std::uint8_t loop) {
    if (bytes - 0x40u + next_vag_address_ >= kSoundMemoryEnd) {
        say(host_, "out of sound memory at 0x%X for %u bytes", next_vag_address_, bytes - 0x40u);
        ++stats.load_failures;
        return static_cast<std::int32_t>(0xFFFFFF8Bu);
    }
    if (id >= kSounds || sectors == 0) return 0;
    std::vector<std::uint8_t> file(static_cast<std::size_t>(sectors) * kSectorBytes);
    if (!disc_.read(lsn, sectors, file.data())) {
        say(host_, "sceCdRead failed at sector %u", lsn);
        ++stats.load_failures;
        return static_cast<std::int32_t>(0xFFFFFF8Eu);
    }
    bytes = std::min<std::uint32_t>(bytes, static_cast<std::uint32_t>(file.size()));
    if (bytes < 0x50) return 0;
    Sound &s = sounds_[id];
    s = Sound{};  // InitSound
    s.group = group;
    s.dry = 1;
    s.vol_l = s.vol_r = 100;
    s.address = next_vag_address_;
    next_vag_address_ += bytes - 0x40u;
    const std::uint32_t rate = be32(file.data() + 0x10), size = be32(file.data() + 0x0C);
    s.duration = rate / 28 ? static_cast<std::uint32_t>(size * 1000u) / (rate / 28 << 4) : 0;
    s.pitch = static_cast<std::uint16_t>((rate << 12) / 48000);
    if (loop) s.loop = 'L';
    upload(*memory_, s.address, file, sectors, bytes, loop != 0);
    ++stats.sounds_loaded;
    stats.bytes_loaded += bytes;
    return 0;
}

// LoadSoundCD: w0 = id << 16 | id_right; b4 already loaded; b5 group; b6 stereo marker; b7 loop; w2/w3 first sector; w6/w7
// sectors; w8/w9 bytes. The right file is loaded only when b6 is the letter 'S'; the game sends 1, so it never is, and the "_r"
// files of its stereo sounds stay unloaded. Console behaviour, kept: such a sound plays as one mono voice.
std::uint32_t Driver::LoadSoundCD(const std::uint32_t *w) {
    const std::uint8_t loaded = w[1] & 0xFF, group = (w[1] >> 8) & 0xFF, stereo = (w[1] >> 16) & 0xFF, loop = (w[1] >> 24) & 0xFF;
    if (loaded != 1) {
        LoadCDFile(w[0] >> 16, w[2], w[6], w[8], group, loop);
        if (stereo == 'S') LoadCDFile(w[0] & 0xFFFF, w[3], w[7], w[9], group, loop);
    }
    return 0;
}

// LoadStreamCD: w0 = slot << 16 | slot_right; b4 must be set; b5 group; b6 1 = stereo interleaved (.VIG); b7 loop;
// w2 first sector, w4 last sector, w8 bytes
void Driver::LoadStreamCD(const std::uint32_t *w) {
    const std::uint32_t left = w[0] >> 16, right = w[0] & 0xFFFF;
    const std::uint8_t group = (w[1] >> 8) & 0xFF, stereo = (w[1] >> 16) & 0xFF, loop = (w[1] >> 24) & 0xFF;
    return_ = 0;
    if ((w[1] & 0xFF) == 0 || left >= streams_.size()) return;
    Stream &s = streams_[left];
    if (s.preload_requested == 1 || s.play_requested == 1 || s.stop_requested == 1 || s.playing == 1) return;
    if (!stereo) {
        init_stream(s, left, false);
        s.lsn = w[2];
        s.last = w[4];
        s.bytes = w[8];
        s.free = 0;
        s.side = 0;
        s.loop = loop;
        s.group = group;
        s.preload_requested = 1;
    } else {
        if (right >= streams_.size()) return;
        Stream &r = streams_[right];
        init_stream(s, left, false);
        init_stream(r, right, false);
        s.lsn = w[2];
        s.bytes = w[8] - 0x800u;
        s.free = 0;
        r.free = 0;
        s.side = 'L';
        r.side = 'R';
        s.loop = r.loop = loop;
        s.group = r.group = group;
        s.partner = static_cast<std::int16_t>(right);
        r.partner = static_cast<std::int16_t>(left);
        s.preload_requested = 1;
        r.preload_requested = 1;
    }
}

// InitSoundForPlaying
void Driver::init_sound_for_playing(Voice &v, Sound &s, unsigned core, unsigned number, std::int32_t left, std::int32_t right, std::uint32_t pitch) {
    if (left != -1) v.pct_l = static_cast<std::int16_t>(left);
    if (right != -1) v.pct_r = static_cast<std::int16_t>(right);
    std::int32_t l = static_cast<std::int32_t>(scaled(v.pct_l, s.group)), r = static_cast<std::int32_t>(scaled(v.pct_r, s.group));
    if (s.stereo) {
        if (s.stereo == 'L') r = 0;
        else l = 0;
    }
    l = std::clamp(l, 0, 0x3FFF);
    r = std::clamp(r, 0, 0x3FFF);
    v.cur_l = v.tgt_l = static_cast<std::int16_t>(l);
    v.cur_r = v.tgt_r = static_cast<std::int16_t>(r);
    const bool group_paused = s.group >= 0 && s.group < static_cast<int>(kGroups) && group_pause_[s.group] == 1;
    if (group_paused) {  // starts frozen: the pitch is parked until the group resumes
        v.saved_pitch = pitch == 0xFFFFFFFFu ? s.pitch : pitch;
        pitch = 0;
        v.paused = 1;
    } else if (pitch == 0xFFFFFFFFu) pitch = s.pitch;
    v.pitch = static_cast<std::uint16_t>(pitch);
    write_volumes(core, number, v);
    write_pitch(core, number, v.pitch);
    mixer_.set_start(core, number, memory_, s.address / 16);
    const bool group_reverb = s.group >= 0 && s.group < static_cast<int>(kGroups) && group_reverb_[s.group] == 1;
    set_reverb_bit(core, number, !(s.dry == 1 && !group_reverb));
}

// InitStreamForPlaying
void Driver::init_stream_for_playing(Stream &s, unsigned core, unsigned number) {
    Voice &v = *voice(core, number);
    const std::int32_t l = std::min<std::int32_t>(static_cast<std::int32_t>(scaled(s.vol_l, s.group)), 0x3FFF);
    const std::int32_t r = std::min<std::int32_t>(static_cast<std::int32_t>(scaled(s.vol_r, s.group)), 0x3FFF);
    v.cur_l = v.tgt_l = static_cast<std::int16_t>(l);
    v.cur_r = v.tgt_r = static_cast<std::int16_t>(r);
    const bool in_range = s.group >= 0 && s.group < static_cast<int>(kGroups);
    if (in_range && group_pause_[s.group] == 1) {
        v.saved_pitch = s.play_pitch;
        v.pitch = 0;
        v.paused = 1;
    } else v.pitch = s.play_pitch;
    set_reverb_bit(core, number, in_range && group_reverb_[s.group] != 0);
    mixer_.set_volume(core, number, 0, static_cast<std::uint16_t>(l));
    mixer_.set_volume(core, number, 1, static_cast<std::uint16_t>(r));
    write_pitch(core, number, v.pitch);
    if (s.source && s.source->window) mixer_.set_start(core, number, memory_, s.source->address / 16);
    else mixer_.set_start(core, number, s.source);
}

// PrivateStopVoice: pitch 0, key off, and the voice (and its stereo partner) is free again
void Driver::release_stream(Voice &v) {
    if (v.is_stream && v.stream) {
        Stream &s = *v.stream;
        s.stop_requested = 0;
        s.preload_requested = 0;
        s.play_requested = 0;
        s.playing = 0;
        s.free = 1;
    }
    v.is_stream = 0;
    v.sound = nullptr;
    v.stream = nullptr;
}
void Driver::private_stop_voice(std::int32_t handle) {
    const Handle h = decode(handle);
    Voice *v = voice(h.core, h.number);
    if (!v) return;
    ++stats.voices_ended;
    cost_us_ += timing.stop;
    if (on_voice_stop) on_voice_stop(handle);
    if (v->partner < 0) {
        v->playing = 0;
        write_pitch(h.core, h.number, 0);
        mixer_.key_off(h.core, 1u << h.number);
    } else {
        const Handle ph = decode(v->partner);
        Voice *p = voice(ph.core, ph.number);
        v->playing = 0;
        write_pitch(h.core, h.number, 0);
        mixer_.key_off(h.core, 1u << h.number);
        if (p) {
            p->playing = 0;
            write_pitch(ph.core, ph.number, 0);
            mixer_.key_off(ph.core, 1u << ph.number);
            release_stream(*p);
        }
    }
    release_stream(*v);
}

// PlayStream (stream thread): the slot's voice, and its partner's for a stereo pair, are set up and keyed on, and the EE is told
void Driver::play_stream(Stream &s) {
    const Handle h = decode(s.handle);
    Voice *v = voice(h.core, h.number);
    if (!v) return;
    if (v->playing == 1) host_.print("PlayStream: voice already playing");
    init_voice(h.core, h.number);
    v->is_stream = 1;
    v->stream = &s;
    init_stream_for_playing(s, h.core, h.number);
    Stream *r = nullptr;
    Voice *rv = nullptr;
    Handle rh{};
    if (s.side != 0 && s.partner >= 0 && static_cast<std::size_t>(s.partner) < streams_.size()) {
        r = &streams_[s.partner];
        rh = decode(r->handle);
        rv = voice(rh.core, rh.number);
    }
    if (r && rv) {
        init_voice(rh.core, rh.number);
        rv->is_stream = 1;
        rv->stream = r;
        init_stream_for_playing(*r, rh.core, rh.number);
        v->partner = r->handle;
        rv->partner = s.handle;
    }
    mixer_.key_on(h.core, 1u << h.number);
    if (r && rv) mixer_.key_on(rh.core, 1u << rh.number);
    s.play_requested = 0;
    s.playing = 1;
    v->playing = 1;
    if (r && rv) {
        r->play_requested = 0;
        r->playing = 1;
        rv->playing = 1;
    }
    ++stats.streams_started;
    notify(s.notify, 1);
    if (r) notify(r->notify, 1);
}

// StopStream (stream thread): stops the voice that plays this slot
void Driver::stop_stream(Stream &s) {
    for (unsigned core = 0; core < 2; ++core)
        for (unsigned n = 0; n < 24; ++n) {
            const Voice &v = *voice(core, n);
            if (v.playing && v.is_stream && v.stream == &s) {
                private_stop_voice(static_cast<std::int32_t>(n << 1 | core));
                return;
            }
        }
    s.stop_requested = 0;
    s.playing = 0;
}

// PlaySound: w0 ids, w1 0 = loaded sound / 1 = stream slot, w2/w3 voice handles, w4/w5 volume % (-1 = keep), w6 phase flag,
// w7 pitch (-1 = the file's own), w8/w9 EE addresses to notify (streams)
void Driver::PlaySound(const std::uint32_t *w) {
    const std::uint32_t id = static_cast<std::uint32_t>(static_cast<std::int32_t>(w[0]) >> 16), id2 = w[0] & 0xFFFF;
    return_ = 0;
    if (w[1] == 0) {
        if (id >= kSounds) return;
        Sound &s = sounds_[id];
        Sound *s2 = s.stereo && id2 < kSounds ? &sounds_[id2] : nullptr;
        const Handle h = decode(static_cast<std::int32_t>(w[2])), h2 = decode(static_cast<std::int32_t>(w[3]));
        Voice *v = voice(h.core, h.number), *v2 = s2 ? voice(h2.core, h2.number) : nullptr;
        if (!v) return;
        // a voice that still plays a stream is taken away from it first
        if (v->playing == 1 && v->is_stream == 1 && v->stream && v->stream->free == 0) {
            host_.print("PlaySound: stopping the stream on this voice");
            const std::int32_t partner = v->partner;
            stop_stream(*v->stream);
            if (partner >= 0)
                if (Voice *p = voice(partner); p && p->stream) stop_stream(*p->stream);
        }
        if (v2 && v2->playing == 1 && v2->stream) {
            const std::int32_t partner = v2->partner;
            stop_stream(*v2->stream);
            if (partner >= 0)
                if (Voice *p = voice(partner); p && p->stream) stop_stream(*p->stream);
        }
        init_voice(h.core, h.number);
        v->phase = static_cast<std::uint8_t>(w[6]);
        v->sound = &s;
        if (v2) {
            init_voice(h2.core, h2.number);
            v2->sound = s2;
        }
        init_sound_for_playing(*v, s, h.core, h.number, static_cast<std::int32_t>(w[4]), static_cast<std::int32_t>(w[5]), w[7]);
        if (v2) init_sound_for_playing(*v2, *s2, h2.core, h2.number, static_cast<std::int32_t>(w[4]), static_cast<std::int32_t>(w[5]), w[7]);
        if (v2) {
            v->partner = static_cast<std::int32_t>(w[3]);
            v2->partner = static_cast<std::int32_t>(w[2]);
        }
        mixer_.key_on(h.core, 1u << h.number);
        if (v2) mixer_.key_on(h2.core, 1u << h2.number);
        v->playing = 1;
        if (v2) v2->playing = 1;
        ++stats.voices_started;
    } else if (w[1] == 1) {
        // a stream is only asked for here; the stream thread starts it when its first data is in (service_streams)
        if (id >= streams_.size()) return;
        Stream &s = streams_[id];
        if (s.play_requested == 1 || s.playing == 1 || s.stop_requested == 1) return;
        s.handle = static_cast<std::int32_t>(w[2]);
        s.vol_l = static_cast<std::int32_t>(w[4]) < 0 ? 100 : static_cast<std::int16_t>(w[4]);
        s.vol_r = static_cast<std::int32_t>(w[5]) < 0 ? 100 : static_cast<std::int16_t>(w[5]);
        s.play_requested = 1;
        Stream *r = s.side != 0 && id2 < streams_.size() ? &streams_[id2] : nullptr;
        if (r) {  // a stereo pair: the left slot plays left only, the right slot right only
            r->handle = static_cast<std::int32_t>(w[3]);
            r->vol_l = 0;
            r->vol_r = static_cast<std::int32_t>(w[5]) < 0 ? 100 : static_cast<std::int16_t>(w[5]);
            s.vol_r = 0;
            r->play_requested = 1;
        }
        s.notify = w[8];
        if (r) r->notify = w[9];
    }
}

// StopVoice: w0 = handle << 16
void Driver::StopVoice(const std::uint32_t *w) {
    const std::int32_t handle = static_cast<std::int32_t>(w[0]) >> 16;
    Voice *v = voice(handle);
    if (!v) return;
    if (!v->is_stream) {
        private_stop_voice(handle);
    } else if (v->stream) {
        Stream &s = *v->stream;
        if (s.playing == 1) s.stop_requested = 1;  // the stream thread stops it
        if (s.preload_requested == 1 || s.play_requested == 1) s.preload_requested = s.play_requested = 0;
    }
}

// PauseVoice: w0 = handle << 16 | handle2, w8 = 1 pause / 0 resume. A paused voice has pitch 0: it freezes in place.
void Driver::PauseVoice(const std::uint32_t *w) {
    const std::int32_t h1 = static_cast<std::int32_t>(w[0]) >> 16, h2 = static_cast<std::int32_t>(w[0] & 0xFFFF);
    Voice *v = voice(h1), *p = nullptr;
    if (!v) return;
    if (v->partner >= 0) p = voice(h2);
    bool changed = false;
    for (Voice *x : {v, p}) {
        if (!x) continue;
        if (x->paused == 0 && w[8] == 1) {
            changed = true;
            x->saved_pitch = x->pitch;
            x->pitch = 0;
            x->paused = 1;
        } else if (x->paused == 1 && w[8] == 0) {
            changed = true;
            x->pitch = static_cast<std::uint16_t>(x->saved_pitch);
            x->paused = 0;
        }
    }
    if (changed) {
        const Handle a = decode(h1), b = decode(h2);
        write_pitch(a.core, a.number, v->pitch);
        if (p) write_pitch(b.core, b.number, p->pitch);
    }
}

// StopAllVoices: only reachable inside a batch (see normal()); keys everything off
void Driver::StopAllVoices() {
    mixer_.key_off(0, 0xFFFFFF);
    mixer_.key_off(1, 0xFFFFFF);
    for (unsigned core = 0; core < 2; ++core)
        for (unsigned n = 0; n < 24; ++n) {
            Voice &v = *voice(core, n);
            if (v.playing && v.is_stream && v.stream) {
                v.stream->stop_requested = 0;
                v.stream->playing = 0;
                v.stream->free = 1;
            }
            v.playing = 0;
            v.sound = nullptr;
            v.is_stream = 0;
            v.stream = nullptr;
        }
}

// FadeOutAllVoices: every playing voice's volumes go into the chip's own sweep (0xA048: exponential, down) and it stops when silent
void Driver::FadeOutAllVoices() {
    for (unsigned core = 0; core < 2; ++core)
        for (unsigned n = 0; n < 24; ++n) {
            Voice &v = *voice(core, n);
            if (!v.playing) continue;
            v.stop_when_silent = 1;
            mixer_.set_volume(core, n, 0, 0xA048);
            mixer_.set_volume(core, n, 1, 0xA048);
        }
}

// ReverbSound: w0 ids, w2 stereo, w3 on/off
void Driver::ReverbSound(const std::uint32_t *w) {
    const std::uint32_t id = w[0] >> 16, id2 = w[0] & 0xFFFF;
    if (id < kSounds) sounds_[id].dry = w[3] == 0;
    if (w[2] != 0 && id2 < kSounds) sounds_[id2].dry = w[3] == 0;
}

// PanVoice: w0 handles, w3/w4 left/right %, w5 phase flag
void Driver::PanVoice(const std::uint32_t *w) {
    Voice *v = voice(static_cast<std::int32_t>(w[0]) >> 16), *p = nullptr;
    if (!v) return;
    if (v->partner >= 0) p = voice(v->partner);
    v->phase = static_cast<std::uint8_t>(w[5]);
    for (Voice *x : {v, p}) {
        if (!x) continue;
        const int group = group_of(*x);
        x->tgt_l = static_cast<std::int16_t>(std::min<std::uint32_t>(scaled(static_cast<std::int32_t>(w[3]), group), 0x3FFF));
        x->tgt_r = static_cast<std::int16_t>(std::min<std::uint32_t>(scaled(static_cast<std::int32_t>(w[4]), group), 0x3FFF));
    }
}

// PitchVoice: w0 handles, w6 relative, w7 ramp time in ms, w8 pitch
void Driver::PitchVoice(std::uint32_t *w) {
    const std::int32_t h1 = static_cast<std::int32_t>(w[0]) >> 16, h2 = static_cast<std::int32_t>(w[0] & 0xFFFF);
    Voice *v = voice(h1), *p = nullptr;
    if (!v) return;
    if (v->partner >= 0) p = voice(h2);
    if (v->paused == 1) return;
    const std::int32_t time = static_cast<std::int32_t>(w[7]);
    if (time == 0) {
        if (w[6] == 0) {
            v->pitch = static_cast<std::uint16_t>(w[8]);
            if (p) p->pitch = static_cast<std::uint16_t>(w[8]);
        } else {
            v->pitch = static_cast<std::uint16_t>(static_cast<std::int32_t>(v->pitch * static_cast<std::int32_t>(w[8])) / 100);
            if (p) p->pitch = static_cast<std::uint16_t>(static_cast<std::int32_t>(p->pitch * static_cast<std::int32_t>(w[8])) / 100);
        }
        const Handle a = decode(h1), b = decode(h2);
        write_pitch(a.core, a.number, v->pitch);
        if (p) write_pitch(b.core, b.number, p->pitch);
    } else {
        v->pitch_rem = v->pitch_acc = 0;
        if (w[6] != 0) w[8] = static_cast<std::uint32_t>(static_cast<std::int32_t>(w[8] * v->pitch) / 100);
        const std::int32_t now = v->pitch, target = static_cast<std::int32_t>(w[8]);
        v->pitch_rate = static_cast<std::int16_t>((target < now ? (now - target) * 1000 : (target - now) * 1000) / time);
        v->pitch_tgt = static_cast<std::uint16_t>(w[8]);
    }
}

// VolumeVoice: w0 handles, w1 relative, w2 ramp time in ms, w3/w4 left/right %
void Driver::VolumeVoice(const std::uint32_t *w) {
    const std::int32_t h1 = static_cast<std::int32_t>(w[0]) >> 16, h2 = static_cast<std::int32_t>(w[0] & 0xFFFF);
    Voice *v = voice(h1), *p = nullptr;
    if (!v) return;
    if (v->partner >= 0) p = voice(h2);
    const std::int32_t time = static_cast<std::int32_t>(w[2]), left = static_cast<std::int32_t>(w[3]), right = static_cast<std::int32_t>(w[4]);
    if (time == 0) {
        for (Voice *x : {v, p}) {
            if (!x) continue;
            if (w[1] == 0) {
                x->pct_l = static_cast<std::int16_t>(w[3]);
                x->pct_r = static_cast<std::int16_t>(w[4]);
                const int group = group_of(*x);
                x->tgt_l = static_cast<std::int16_t>(std::min<std::int32_t>(static_cast<std::int32_t>(scaled(left, group)), 0x3FFF));
                x->tgt_r = static_cast<std::int16_t>(std::min<std::int32_t>(static_cast<std::int32_t>(scaled(right, group)), 0x3FFF));
            } else {
                x->tgt_l = static_cast<std::int16_t>((x->cur_l * left) / 100);
                x->tgt_r = static_cast<std::int16_t>((x->cur_r * right) / 100);
            }
        }
    } else {
        // a ramp: both sides go to the left value, in `time` ms (the partner voice is not touched)
        v->pct_l = v->pct_r = static_cast<std::int16_t>(w[3]);
        std::int32_t target = static_cast<std::int32_t>(scaled(left, group_of(*v)));
        if (w[1] != 0) target = (v->cur_l * left) / 100;
        const std::int32_t now = v->cur_l;
        v->vol_rate = (target < now ? (now - target) * 1000 : (target - now) * 1000) / time;
        v->vol_acc = 0;
        v->vol_rem = 0;
        v->tgt_l = v->tgt_r = static_cast<std::int16_t>(target);
        if (target == 0) v->stop_when_silent = 1;
    }
}

// ReverbVoice: w0 = handle << 16, w3 on/off
void Driver::ReverbVoice(const std::uint32_t *w) {
    const Handle h = decode(static_cast<std::int32_t>(w[0]) >> 16);
    if (h.number < 24) set_reverb_bit(h.core, h.number, w[3] != 0);
}

// SettingsVoice: the command the game sends all the time (about 8 a frame in a race). w0 handles, w1 volume relative, w2 volume
// ramp ms, w3/w4 left/right % (-1 -1 = leave), w5 phase flag, w6 pitch relative, w7 pitch ramp ms, w8 pitch (-1 = leave)
void Driver::SettingsVoice(std::uint32_t *w) {
    const std::int32_t h1 = static_cast<std::int32_t>(w[0]) >> 16, h2 = static_cast<std::int32_t>(w[0] & 0xFFFF);
    Voice *v = voice(h1), *p = nullptr;
    if (!v) return;
    if (v->partner >= 0) p = voice(h2);
    v->phase = static_cast<std::uint8_t>(w[5]);
    const std::int32_t left = static_cast<std::int32_t>(w[3]), right = static_cast<std::int32_t>(w[4]);
    if (left != -1 || right != -1) {
        const std::int32_t time = static_cast<std::int32_t>(w[2]);
        if (time == 0) {
            for (Voice *x : {v, p}) {
                if (!x) continue;
                if (w[1] == 0) {
                    const int group = group_of(*x);
                    x->tgt_l = static_cast<std::int16_t>(std::min<std::uint32_t>(scaled(left, group), 0x3FFF));
                    x->tgt_r = static_cast<std::int16_t>(std::min<std::uint32_t>(scaled(right, group), 0x3FFF));
                } else {
                    x->tgt_l = static_cast<std::int16_t>((x->cur_l * left) / 100);
                    x->tgt_r = static_cast<std::int16_t>((x->cur_r * right) / 100);
                }
            }
        } else {
            std::int32_t target = static_cast<std::int32_t>(scaled(left, group_of(*v)));
            if (w[1] != 0) target = (v->cur_l * left) / 100;
            const std::int32_t now = v->cur_l;
            v->vol_rate = (target < now ? (now - target) / time : (target - now) / time) * 1000;  // (here the division comes first)
            v->vol_acc = 0;
            v->vol_rem = 0;
            v->tgt_l = v->tgt_r = static_cast<std::int16_t>(target);
            if (target == 0) v->stop_when_silent = 1;
        }
    }
    std::int32_t pitch = static_cast<std::int32_t>(w[8]);
    if (pitch != -1 && v->paused != 1) {
        const std::int32_t time = static_cast<std::int32_t>(w[7]);
        if (time == 0) {
            if (w[6] == 0) {
                v->pitch = static_cast<std::uint16_t>(pitch);
                if (p) p->pitch = static_cast<std::uint16_t>(w[8]);
            } else {
                v->pitch = static_cast<std::uint16_t>(static_cast<std::int32_t>(v->pitch * pitch) / 100);
                if (p) p->pitch = static_cast<std::uint16_t>(static_cast<std::int32_t>(p->pitch * pitch) / 100);
            }
            if (v->pitch == 0) v->pitch = 1;
            if (v->pitch > 0x3FFF) v->pitch = 0x3FFF;
            const Handle a = decode(h1), b = decode(h2);
            write_pitch(a.core, a.number, v->pitch);
            if (p) {
                if (p->pitch == 0) p->pitch = 1;
                if (p->pitch > 0x3FFF) p->pitch = 0x3FFF;
                write_pitch(b.core, b.number, p->pitch);
            }
        } else {
            // a pitch ramp: only the rate is set here. Unlike PitchVoice this does not store the target, so the ramp runs towards
            // whatever target the voice had (0 after a start). Console behaviour; the game never sent a ramp time in the recorded runs.
            if (w[6] != 0) pitch = static_cast<std::int32_t>(pitch * v->pitch) / 100;
            pitch = std::clamp(pitch, 1, 0x3FFF);
            const std::int32_t now = v->pitch;
            v->pitch_rate = static_cast<std::int16_t>((pitch < now ? (now - pitch) * 1000 : (pitch - now) * 1000) / time);
        }
    }
}

// IsPlaying: w0 handles, w4 stereo
std::uint32_t Driver::IsPlaying(const std::uint32_t *w) {
    const Voice *v = voice(static_cast<std::int32_t>(w[0]) >> 16), *p = voice(static_cast<std::int32_t>(w[0] & 0xFFFF));
    if (!v) return 0;
    if (w[4] == 1) return v->playing && p && p->playing;
    return v->playing != 0;
}

// VolumeGroup: byte 0 group, w2 volume %. Every playing voice of the group gets a new target from its own percent values.
void Driver::VolumeGroup(const std::uint32_t *w) {
    const unsigned group = w[0] & 0xFF;
    if (group >= kGroups) return;
    group_volume_[group] = static_cast<std::int32_t>(w[2]);
    for (unsigned core = 0; core < 2; ++core)
        for (unsigned n = 0; n < 24; ++n) {
            Voice &v = *voice(core, n);
            if (v.playing != 1) continue;
            if (v.is_stream && v.stream && static_cast<unsigned>(v.stream->group) == group) {
                const Stream &s = *v.stream;
                if (s.side == 'L') {
                    v.tgt_l = v.tgt_r = static_cast<std::int16_t>(std::min<std::uint32_t>(scaled(s.vol_l, s.group), 0x3FFF));
                } else if (s.side != 'R') {
                    v.tgt_l = static_cast<std::int16_t>(std::min<std::uint32_t>(scaled(s.vol_l, s.group), 0x3FFF));
                    v.tgt_r = static_cast<std::int16_t>(std::min<std::uint32_t>(scaled(s.vol_r, s.group), 0x3FFF));
                }
            }
            if (!v.is_stream && v.sound && static_cast<unsigned>(v.sound->group) == group) {
                const Sound &s = *v.sound;
                std::uint32_t l = scaled(v.pct_l, s.group), r = scaled(v.pct_r, s.group);
                if (s.stereo == 'L') r = 0;
                else if (s.stereo == 'R') l = 0;
                v.tgt_l = static_cast<std::int16_t>(std::min<std::uint32_t>(l, 0x3FFF));
                v.tgt_r = static_cast<std::int16_t>(std::min<std::uint32_t>(r, 0x3FFF));
            }
        }
}

// PauseGroup: byte 0 group, w2 = 1 pause / 0 resume
void Driver::PauseGroup(const std::uint32_t *w) {
    const unsigned group = w[0] & 0xFF;
    if (group >= kGroups) return;
    if (group_pause_[group] == 0 && w[2] == 1) group_pause_[group] = 1;
    else if (group_pause_[group] == 1 && w[2] == 0) group_pause_[group] = 0;
    else return;
    const bool pause = group_pause_[group] == 1;
    for (unsigned core = 0; core < 2; ++core)
        for (unsigned n = 0; n < 24; ++n) {
            Voice &v = *voice(core, n);
            if (v.playing != 1 || static_cast<unsigned>(group_of(v)) != group) continue;
            if (v.paused == 0 && pause) {
                v.saved_pitch = v.pitch;
                v.pitch = 0;
                v.paused = 1;
                write_pitch(core, n, v.pitch);
            } else if (v.paused == 1 && !pause) {
                v.pitch = static_cast<std::uint16_t>(v.saved_pitch);
                v.paused = 0;
                write_pitch(core, n, v.pitch);
            }
        }
}

// StopGroup: byte 0 group
void Driver::StopGroup(const std::uint32_t *w) {
    const unsigned group = w[0] & 0xFF;
    for (unsigned core = 0; core < 2; ++core)
        for (unsigned n = 0; n < 24; ++n) {
            const Voice &v = *voice(core, n);
            if (v.playing == 1 && static_cast<unsigned>(group_of(v)) == group) private_stop_voice(static_cast<std::int32_t>(n << 1 | core));
        }
}

// ReverbGroup: byte 0 group, w2 on/off: the group's playing voices go to (or leave) the reverb, and later starts follow the flag
void Driver::ReverbGroup(const std::uint32_t *w) {
    const unsigned group = w[0] & 0xFF;
    if (group >= kGroups) return;
    group_reverb_[group] = static_cast<std::uint8_t>(w[2]);
    for (unsigned core = 0; core < 2; ++core)
        for (unsigned n = 0; n < 24; ++n) {
            const Voice &v = *voice(core, n);
            if (v.playing == 1 && static_cast<unsigned>(group_of(v)) == group) set_reverb_bit(core, n, w[2] != 0);
        }
}

// ClearMemory: w0 = streams to keep room for, or 99. Sound memory starts over (the sounds' entries stay as they are) and every
// stream slot is marked free; voices are not touched.
std::uint32_t Driver::ClearMemory(const std::uint32_t *w) {
    std::uint32_t keep = static_cast<std::uint32_t>(streams_.size());
    if (w[0] != 99 && w[0] <= streams_.size()) keep = w[0];
    next_vag_address_ = keep * 0x6000u + 0x15020u;
    for (Stream &s : streams_) {
        s.free = 1;
        s.preload_requested = 0;
        s.play_requested = 0;
        s.handle = -1;
        s.stop_requested = 0;
        s.playing = 0;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------- the driver's two threads over time

// PreLoadStreamCD / PreLoadIStreamCD: the header gives the duration and the pitch; the first data goes into sound memory
bool Driver::preload(Stream &s) {
    Stream *r = s.side == 'L' && s.partner >= 0 && static_cast<std::size_t>(s.partner) < streams_.size() ? &streams_[s.partner] : nullptr;
    auto file = std::make_shared<StreamFile>(disc_, s.lsn);
    const std::uint8_t *header = file->at(0);
    if (file->failed) {
        say(host_, "sceCdRead failed at sector %u", s.lsn);
        s.preload_requested = 0;
        notify(s.notify, 99);
        if (r) {
            r->preload_requested = 0;
            notify(r->notify, 99);
        }
        return false;
    }
    const std::uint32_t rate = be32(header + 0x10), size = be32(header + 0x0C);
    s.duration = rate / 28 ? ((size >> 4) * 1000u) / (rate / 28) : 0;
    s.pitch = s.play_pitch = static_cast<std::uint16_t>((rate << 12) / 48000);
    auto source = std::make_shared<StreamSource>();
    source->file = file;
    source->loop = s.loop != 0;
    source->memory = memory_;
    source->address = slot_address(s.slot);
    if (r) {
        const std::uint32_t per_channel = s.bytes / 2;
        source->base = 0x800;
        source->stride = 32;
        source->count = per_channel / 16;
        source->small = static_cast<std::int32_t>(s.bytes) < 0xC800;
        auto right = std::make_shared<StreamSource>(*source);
        right->file = std::make_shared<StreamFile>(disc_, s.lsn);  // its own read-ahead, so the two voices do not fight over one
        right->base = 0x810;
        right->address = slot_address(r->slot);
        for (right->halves = 0; right->halves < 2; ++right->halves) right->fill(right->halves);
        r->duration = s.duration;
        r->pitch = r->play_pitch = s.pitch;
        r->source = std::move(right);
    } else {
        source->base = 0x40;
        source->stride = 16;
        source->count = s.bytes > 0x40 ? (s.bytes - 0x40) / 16 : 0;
        source->small = static_cast<std::int32_t>(s.bytes) < 0x6000;
        if (s.loop && static_cast<std::int32_t>(s.bytes) > 0x6000) {
            source->window = std::make_shared<LoopWindow>();
            source->window->first = static_cast<std::int32_t>(s.lsn);
            source->window->last = static_cast<std::int32_t>(s.last);
            source->window->bytes = static_cast<std::int32_t>(s.bytes);
            if (!source->window->preload(disc_)) source->window = nullptr;
            else source->fill_window(*source->window);
        }
    }
    if (!source->window)
        for (; source->halves < 2; ++source->halves) source->fill(source->halves);
    s.source = std::move(source);
    return true;
}

void Driver::end_stream_voice(Voice &v, unsigned core, unsigned number) {
    Stream &s = *v.stream;
    mixer_.key_off(core, 1u << number);
    s.stop_requested = 0;
    s.playing = 0;
    v.playing = 0;
    s.free = 1;
    v.is_stream = 0;
    v.stream = nullptr;
    ++stats.streams_ended;
}

void Driver::force_stream_start(unsigned slot) {
    if (slot >= streams_.size()) return;
    Stream &s = streams_[slot];
    if (s.preload_requested == 1 && s.stop_requested == 0 && s.side != 'R') {
        if (preload(s)) {
            s.preload_requested = 0;
            if (s.side == 'L' && s.partner >= 0) streams_[s.partner].preload_requested = 0;
        }
        if (preloading_ == static_cast<int>(slot)) {
            preloading_ = -1;
            stream_thread_free_at_us_ = 0;
        }
    }
    if (s.play_requested && !s.preload_requested && !s.playing && s.side != 'R') play_stream(s);
}

// StreamEntry, one pass of its loop: stream voices' volumes and ends, stop requests, preloads, starts
void Driver::service_streams() {
    if (!init_done_ || now_us_ < stream_thread_free_at_us_) return;  // the thread is inside a preload (disc read and upload)
    bool resume = false;
    if (preloading_ >= 0) {  // that preload is done now
        Stream &s = streams_[preloading_];
        s.preload_requested = 0;
        if (s.side == 'L' && s.partner >= 0) streams_[s.partner].preload_requested = 0;
        preloading_ = -1;
        resume = true;
    }
    if (!resume) {
        for (unsigned core = 0; core < 2; ++core)
            for (unsigned n = 0; n < 24; ++n) {
                Voice &v = *voice(core, n);
                if (v.playing != 1 || !v.is_stream || !v.stream) continue;
                Stream &s = *v.stream;
                if (v.stop_when_silent && v.cur_l <= 0 && v.cur_r <= 0) {
                    private_stop_voice(static_cast<std::int32_t>(n << 1 | core));
                    continue;
                }
                if ((v.tgt_l != v.cur_l || v.tgt_r != v.cur_r) && (!recorded_clocks_ || !stream_clocks_.empty())) {
                    std::int16_t clock = static_cast<std::int16_t>(now_us_);  // each voice reads the clock for itself
                    if (recorded_clocks_) clock = static_cast<std::int16_t>(stream_clocks_.back()), stream_clocks_.pop_back();
                    std::int16_t elapsed = 0;
                    if (v.last_us != 0) elapsed = static_cast<std::int16_t>(clock - v.last_us);
                    v.last_us = clock;
                    std::int32_t step;
                    if (v.vol_rate == 0) step = 0x100;
                    else {
                        v.vol_acc = static_cast<std::int16_t>(v.vol_acc + elapsed);
                        step = v.vol_acc < 1000 ? 0 : ((v.vol_rate + v.vol_rem) / 1000) * (v.vol_acc / 1000);
                    }
                    if (step > 0 && (s.side == 0 || s.side == 'L')) {
                        if (s.side == 0) {
                            ramp_volume(v, static_cast<std::int16_t>(step), v.tgt_l, v.tgt_r, 2);
                            write_volumes(core, n, v);
                        } else {
                            // a stereo pair: the left voice's left side, and the right voice's right side towards the same target
                            ramp_volume(v, static_cast<std::int16_t>(step), v.tgt_l, 0, 0);
                            const Handle ph = decode(v.partner);
                            if (Voice *p = voice(ph.core, ph.number)) {
                                ramp_volume(*p, static_cast<std::int16_t>(step), 0, v.tgt_l, 1);
                                mixer_.set_volume(ph.core, ph.number, 1, static_cast<std::uint16_t>(p->cur_r));
                            }
                            mixer_.set_volume(core, n, 0, static_cast<std::uint16_t>(v.cur_l));
                        }
                        if (v.vol_rate != 0) {
                            while (v.vol_acc > 1000) v.vol_acc = static_cast<std::int16_t>(v.vol_acc - 1000);
                            v.vol_rem = static_cast<std::int16_t>((v.vol_rate + v.vol_rem) % 1000);
                        }
                    }
                }
                // the next half of the slot's window goes into sound memory once the voice plays the other one (a StreamSource without a
                // window reads the disc itself and only keeps the memory as it was)
                if (StreamSource *w = s.source.get(); w && !w->window && !w->small && mixer_.next_block(core, n) > w->half_start(w->halves - 1) && mixer_.next_block(core, n) < w->half_start(w->halves)) {
                    w->fill(w->halves++);
                    if (s.side != 'R') filled_streams_ |= s.side == 'L' ? 2 : 1;
                }
                if (LoopWindow *w = s.source ? s.source->window.get() : nullptr; w && w->state != 1 && !w->wanted) {
                    const std::uint32_t at = mixer_.next_block(core, n) * 16 - s.source->address;
                    if (w->half ? at < 0x3000 : at > 0x3000) {
                        w->transfer();
                        s.source->fill_window(*w);
                        filled_streams_ |= 1;
                    }
                    if (w->wanted) {
                        w->wanted = 0;
                        if (!w->read_next(disc_)) s.stop_requested = 1;
                    }
                }
                // the end of a stream that does not loop: its last block has stopped the voice
                if (s.loop == 0 && mixer_.envelope(core, n) == 0 && (mixer_.ended(core) >> n & 1u)) {
                    end_stream_voice(v, core, n);
                    continue;
                }
                // half of a stereo pair whose other half is gone stops too
                if (s.side != 0 && s.partner >= 0) {
                    const Handle ph = decode(v.partner);
                    const Voice *p = voice(ph.core, ph.number);
                    if (!p || !p->playing || !p->is_stream || !p->stream || p->stream->slot != static_cast<std::uint8_t>(s.partner))
                        end_stream_voice(v, core, n);
                }
            }
        for (Stream &s : streams_)
            if (s.stop_requested && s.side != 'R' && s.lsn != 0xFFFFFFFFu) stop_stream(s);
    }
    for (Stream &s : streams_) {
        if (s.preload_requested != 1 || s.stop_requested != 0 || s.side == 'R') continue;
        if (!preload(s)) continue;
        const std::uint32_t wait = recorded_starts_ ? 0 : s.side == 'L' ? timing.preload_stereo : s.source->small ? timing.preload_short + timing.preload_short_sector * ((s.bytes + kSectorBytes - 1) / kSectorBytes) : timing.preload_mono;
        if (wait == 0) {
            s.preload_requested = 0;
            if (s.side == 'L' && s.partner >= 0) streams_[s.partner].preload_requested = 0;
            continue;
        }
        preloading_ = s.slot;
        stream_thread_free_at_us_ = now_us_ + wait;
        if (s.side == 'L')
            for (const auto &w : timing.preload_wait) hold_main(now_us_ + w[0], now_us_ + w[1]);
        return;
    }
    if (recorded_starts_) return;
    for (Stream &s : streams_)
        if (s.play_requested && !s.preload_requested && !s.playing && s.side != 'R') play_stream(s);
}

// ServiceVoices (main thread), once a pass: waiting batches, then every playing voice of a loaded sound: its end, its pitch
// ramp, its volume slew
void Driver::service_voices(std::int16_t elapsed) {
    // at most one batch per server a pass, as RainbowSifRpcLoop takes them
    for (auto &queue : batches_)
        if (!queue.empty()) {
            process_batch(queue.front());
            queue.pop_front();
        }
    for (unsigned core = 0; core < 2; ++core)
        for (unsigned n = 0; n < 24; ++n) {
            Voice &v = *voice(core, n);
            if (v.is_stream || v.playing != 1 || !v.sound) continue;
            const Sound &s = *v.sound;
            const std::int32_t handle = static_cast<std::int32_t>(n << 1 | core);
            if ((mixer_.ended(core) >> n & 1u) && !s.loop) {
                // a sound that does not loop has reached its last block: the voice is stopped once it is silent
                if (mixer_.envelope(core, n) == 0) private_stop_voice(handle);
                continue;
            }
            // "stop when silent" (a ramp to 0) only works on looping sounds, and reads the volume registers back
            if (s.loop && v.stop_when_silent && static_cast<std::int16_t>(mixer_.volume(core, n, 0)) == 0 &&
                static_cast<std::int16_t>(mixer_.volume(core, n, 1)) == 0) {
                private_stop_voice(handle);
                continue;
            }
            if (v.pitch_rate != 0) {
                v.pitch_acc = static_cast<std::int16_t>(v.pitch_acc + elapsed);
                if (v.pitch_acc > 999) {
                    const std::int16_t step = static_cast<std::int16_t>((v.pitch_rate + v.pitch_rem) / 1000);
                    Voice *p = v.partner >= 0 ? voice(v.partner) : nullptr;
                    const Handle ph = decode(v.partner);
                    if (v.pitch_tgt < v.pitch) {
                        v.pitch = static_cast<std::uint16_t>(v.pitch - step);
                        if (v.pitch < v.pitch_tgt) v.pitch = v.pitch_tgt;
                        if (v.pitch == 0) v.pitch = 1;
                        if (p) {
                            p->pitch = static_cast<std::uint16_t>(p->pitch - step);
                            write_pitch(ph.core, ph.number, v.pitch);
                        }
                        write_pitch(core, n, v.pitch);
                        v.pitch_rem = static_cast<std::int16_t>((v.pitch_rate + v.pitch_rem) % 1000);
                        v.pitch_acc = static_cast<std::int16_t>(v.pitch_acc - 1000);
                    } else if (v.pitch < v.pitch_tgt) {
                        v.pitch = static_cast<std::uint16_t>(v.pitch + step);
                        if (v.pitch_tgt < v.pitch) v.pitch = v.pitch_tgt;
                        if (v.pitch > 0x3FFF) v.pitch = 0x3FFF;
                        if (p) {
                            p->pitch = static_cast<std::uint16_t>(p->pitch + step);
                            write_pitch(ph.core, ph.number, v.pitch);
                        }
                        write_pitch(core, n, v.pitch);
                        v.pitch_rem = static_cast<std::int16_t>((v.pitch_rate + v.pitch_rem) % 1000);
                        v.pitch_acc = static_cast<std::int16_t>(v.pitch_acc - 1000);
                    }
                }
            }
            if (v.tgt_l != v.cur_l || v.tgt_r != v.cur_r) {
                std::int32_t step;
                if (v.vol_rate == 0) step = 0x100;  // the default slew: 0x100 a pass, 0 to full in about 70 ms
                else {
                    v.vol_acc = static_cast<std::int16_t>(v.vol_acc + elapsed);
                    if (v.vol_acc < 1000) continue;
                    step = (v.vol_rate + v.vol_rem) / 1000;
                }
                if (s.stereo == 0) {
                    ramp_volume(v, static_cast<std::int16_t>(step), v.tgt_l, v.tgt_r, 2);
                    write_volumes(core, n, v);
                } else if (s.stereo == 'L') {
                    ramp_volume(v, static_cast<std::int16_t>(step), v.tgt_l, 0, 0);
                    const Handle ph = decode(v.partner);
                    if (Voice *p = voice(ph.core, ph.number)) {
                        ramp_volume(*p, static_cast<std::int16_t>(step), 0, v.tgt_l, 1);
                        mixer_.set_volume(ph.core, ph.number, 1, static_cast<std::uint16_t>(p->cur_r));
                    }
                    mixer_.set_volume(core, n, 0, static_cast<std::uint16_t>(v.cur_l));
                } else continue;
                if (v.vol_rate != 0) {
                    v.vol_rem = static_cast<std::int16_t>((v.vol_rate + v.vol_rem) % 1000);
                    v.vol_acc = static_cast<std::int16_t>(v.vol_acc - 1000);
                }
            }
        }
}

void Driver::service_streams_at(std::vector<std::uint64_t> clocks) {
    stream_clocks_ = std::move(clocks);
    std::reverse(stream_clocks_.begin(), stream_clocks_.end());
    service_streams();
    stream_clocks_.clear();
}
void Driver::service(std::uint64_t at_us) {
    now_us_ = at_us;
    const std::int16_t elapsed = static_cast<std::int16_t>(static_cast<std::int16_t>(now_us_) - static_cast<std::int16_t>(previous_us_));
    service_voices(elapsed);
    previous_us_ = now_us_;
    service_streams();
    ++stats.passes;
}

// The main thread cannot run between these two times: the stream thread, which has the higher priority, copies.
void Driver::hold_main(std::uint64_t from_us, std::uint64_t to_us) {
    auto *slot = &held_[0];
    for (auto &h : held_)
        if (h[1] < (*slot)[1]) slot = &h;
    (*slot)[0] = from_us;
    (*slot)[1] = to_us;
}

// The normal calls that wait; `at_us` moves on by what they take.
void Driver::take_calls(std::uint64_t &at_us) {
    while (!calls_.empty()) {
        const Call call = calls_.front();
        calls_.pop_front();
        std::uint32_t reply[8] = {normal(call.function, call.words)}, answer = timing.answer;
        const bool there = (call.words[1] & 0xFF) == 1;  // the sound is loaded already
        if (call.function == kLoadSoundCD && !there) at_us += timing.load + timing.load_sector * std::min<std::uint32_t>(call.words[6], 0x4000);
        if (call.function == kInit) at_us += timing.init;
        if (call.function == kShowMemoryUsed) answer = timing.show_memory;
        host_.answered(call.ret, call.ret_size, reply, at_us + answer);
    }
}

void Driver::main_pass(std::uint64_t at_us) {
    cost_us_ = 0;
    last_main_us_ = at_us;
    take_calls(at_us);
    now_us_ = at_us;
    const std::int16_t elapsed = static_cast<std::int16_t>(static_cast<std::int16_t>(now_us_) - static_cast<std::int16_t>(previous_us_));
    service_voices(elapsed);
    previous_us_ = now_us_;
    ++stats.passes;
    bool playing = false;
    for (int i = 0; i < Mixer::kCores * Mixer::kVoices; ++i) playing |= voices_[i].playing == 1;
    main_next_us_ = at_us + (playing ? timing.pass : timing.pass_idle) + cost_us_;
}

void Driver::submit(std::uint32_t server, std::uint32_t function, const void *send, std::size_t send_size, std::uint32_t ret, std::uint32_t ret_size, std::uint64_t at_us) {
    const bool taken = last_main_us_ && last_main_us_ >= at_us;  // the pass that would have taken it has run (run() is up to 32 frames ahead): it goes in there
    if (server == kServerNormal) {
        Call call;
        call.function = function;
        call.ret = ret;
        call.ret_size = ret_size;
        std::memcpy(call.words, send, std::min<std::size_t>(send_size, 300));
        calls_.push_back(call);
        if (!taken) return;
        std::uint64_t done = last_main_us_;
        take_calls(done);
        main_next_us_ += done - last_main_us_;
        return;
    }
    rpc(server, function, send, send_size, nullptr);
    auto &queue = batches_[server == kServerBatch1 ? 0 : 1];
    if (!taken || queue.size() != 1) return;
    cost_us_ = 0;
    process_batch(queue.front());
    queue.pop_front();
    main_next_us_ += cost_us_;
}

void Driver::run(std::size_t frames, AudioSink &sink) {
    std::int16_t buffer[512 * 2];
    while (frames) {
        std::size_t n = std::min<std::size_t>(frames, 512);
        if (!manual_service_) n = std::min<std::size_t>(n, 32 - frames_ % 32);
        mixer_.render(buffer, n);
        sink.push(buffer, n);
        frames_ += n;
        frames -= n;
        if (manual_service_ || frames_ % 32) continue;
        for (const std::uint64_t end = now_us();;) {  // the passes during these 32 frames
            for (const auto &h : held_)
                if (main_next_us_ >= h[0] && main_next_us_ < h[1]) main_next_us_ = h[1];
            if (std::min(main_next_us_, stream_next_us_) >= end) break;
            if (main_next_us_ <= stream_next_us_) {
                main_pass(main_next_us_);
                continue;
            }
            const std::uint64_t at = now_us_ = stream_next_us_;
            cost_us_ = 0;
            filled_streams_ = 0;
            service_streams();
            std::uint64_t next = at + timing.stream_pass + cost_us_;
            if (filled_streams_ & 1u) {
                hold_main(next - timing.stream_pass + timing.mono_from, next - timing.stream_pass + timing.mono_to);
                next += timing.mono_to;
            }
            if (filled_streams_ & 2u) {
                hold_main(next - timing.stream_pass + timing.stereo_from, next - timing.stream_pass + timing.stereo_to);
                next += timing.stereo_to;
            }
            stream_next_us_ = std::max(next, std::min(stream_thread_free_at_us_, next + 1000000));
        }
    }
    now_us_ = frames_ * 1000000ull / 48000ull;
}

}

// ------------------------------------------------------------------------------------------------------------------ save states

namespace sd2snd {

namespace {
constexpr std::uint32_t kStateMagic = 0x53324453u, kStateVersion = 3;  // "SD2S"; 1: without the echo and the looping streams' windows; 2: without sound memory
// names of what a mixer voice reads from (Mixer::Names): 0 nothing, 0x800 sound memory, 0x1000 + i the stream slot i; 1 + i the sound i
// (before version 3)
constexpr std::uint32_t kNameSound = 1, kNameMemory = 0x800, kNameStream = 0x1000;
}

// as the constructor leaves it
void Driver::clear() {
    *memory_ = SoundMemory{};
    mixer_.reset();
    for (unsigned i = 0; i < kSounds; ++i) sounds_[i] = Sound{};
    streams_.clear();
    for (int i = 0; i < Mixer::kCores * Mixer::kVoices; ++i) voices_[i] = Voice{};
    std::fill(std::begin(group_volume_), std::end(group_volume_), 0);
    std::fill(std::begin(group_pause_), std::end(group_pause_), 0);
    std::fill(std::begin(group_reverb_), std::end(group_reverb_), 0);
    next_vag_address_ = return_ = 0;
    reverb_ = 0;
    volume_ = 0x3FFF;
    reverbed_[0] = reverbed_[1] = 0xFFFFFF;
    init_done_ = false;
    batches_[0].clear();
    batches_[1].clear();
    movie_buffer_ = movie_position_ = movie_stop_address_ = 0;
    movie_started_ = movie_paused_ = false;
    frames_ = now_us_ = previous_us_ = main_next_us_ = stream_next_us_ = last_main_us_ = stream_thread_free_at_us_ = 0;
    std::memset(held_, 0, sizeof held_);
    calls_.clear();
    preloading_ = -1;
}

bool Driver::state(Archive &a) {
    std::uint32_t magic = kStateMagic, version = kStateVersion;
    a.pod(magic);
    a.pod(version);
    if (a.loading() && (!a.ok() || magic != kStateMagic || version < 1 || version > kStateVersion)) {
        clear();
        return false;
    }
    a.version = version;
    // the sounds: an entry's fields, then sound memory
    std::uint32_t old_address = 0x39020;  // (before version 3: any place will do, they are laid one behind the other)
    for (unsigned i = 0; i < kSounds; ++i) {
        Sound &s = sounds_[i];
        std::uint8_t loaded = s.address != 0;
        std::uint32_t lsn = 0, sectors = 0, bytes = 0;  // before version 3: where the sound was read from, not its address
        a.pod(s.group);
        a.pod(loaded);
        if (a.version >= 3) a.pod(s.address);
        else {
            a.pod(lsn);
            a.pod(sectors);
            a.pod(bytes);
        }
        a.pod(s.duration);
        a.pod(s.dry);
        a.pod(s.vol_l);
        a.pod(s.vol_r);
        a.pod(s.pitch);
        a.pod(s.stereo);
        a.pod(s.loop);
        if (a.saving()) continue;
        if (a.version >= 3) {
            s.address %= kSoundMemoryBytes;
            continue;
        }
        s.address = 0;
        if (!loaded) continue;
        if (sectors == 0 || sectors > 0x4000 || bytes < 0x50 || bytes > sectors * kSectorBytes) continue;
        std::vector<std::uint8_t> file(static_cast<std::size_t>(sectors) * kSectorBytes);
        if (!disc_.read(lsn, sectors, file.data())) {
            say(host_, "state: sound %u could not be read again (sector %u)", i, lsn);
            continue;
        }
        s.address = old_address;
        old_address += bytes - 0x40u;
        upload(*memory_, s.address, file, sectors, bytes, s.loop != 0);
    }
    if (a.version >= 3) {
        std::uint32_t used = memory_->used;
        a.pod(used);
        if (used > kSoundMemoryBytes) {
            clear();
            return false;
        }
        memory_->used = used;
        if (a.memory && a.saving()) *a.memory = memory_->data;
        else if (a.memory && *a.memory) memory_->data = *a.memory;
        else {
            if (a.loading()) memory_->own();
            a.raw(memory_->data->data(), used);
        }
    }
    // the stream slots
    std::uint32_t slots = static_cast<std::uint32_t>(streams_.size());
    a.pod(slots);
    if (a.loading()) {
        if (slots > 64) {
            clear();
            return false;
        }
        streams_.resize(slots);
    }
    for (Stream &s : streams_) {
        a.pod(s.group);
        a.pod(s.vol_l);
        a.pod(s.vol_r);
        a.pod(s.play_pitch);
        a.pod(s.free);
        a.pod(s.preload_requested);
        a.pod(s.play_requested);
        a.pod(s.handle);
        a.pod(s.stop_requested);
        a.pod(s.playing);
        a.pod(s.pitch);
        a.pod(s.lsn);
        a.pod(s.bytes);
        a.pod(s.duration);
        a.pod(s.loop);
        a.pod(s.side);
        a.pod(s.slot);
        a.pod(s.partner);
        a.pod(s.notify);
        std::uint8_t has = s.source != nullptr, loop = has && s.source->loop, small = has && s.source->small;
        std::uint32_t lsn = has ? s.source->file->lsn : 0, base = has ? s.source->base : 0, stride = has ? s.source->stride : 16, count = has ? s.source->count : 0;
        a.pod(has);
        a.pod(lsn);
        a.pod(base);
        a.pod(stride);
        a.pod(count);
        a.pod(loop);
        a.pod(small);
        std::uint8_t windowed = a.saving() && has && s.source->window;
        if (a.version >= 2) {
            a.pod(s.last);
            a.pod(windowed);
        }
        std::shared_ptr<LoopWindow> window;
        if (windowed) {
            if (a.loading()) window = std::make_shared<LoopWindow>();
            (window ? *window : *s.source->window).archive(a);
        }
        std::uint32_t halves = a.saving() && has ? s.source->halves : 0;
        if (a.version >= 3) a.pod(halves);
        else halves = 2;  // the window is caught up with at the stream's next one
        if (a.saving()) continue;
        if (!has) {
            s.source = nullptr;
            continue;
        }
        const StreamSource *now = s.source.get();
        if (now && now->file->lsn == lsn && now->base == base && now->stride == stride && now->count == count && now->loop == (loop != 0) && now->small == (small != 0)) {
            s.source->window = std::move(window);
            s.source->halves = halves;
            continue;  // the same file through the same window: keep it, with what it has read ahead
        }
        auto source = std::make_shared<StreamSource>();
        source->window = std::move(window);
        source->memory = memory_;
        source->address = slot_address(s.slot);
        source->halves = halves;
        if (a.version < 3 && source->window) source->fill_window(*source->window);
        source->file = std::make_shared<StreamFile>(disc_, lsn);
        source->base = base;
        source->stride = stride ? stride : 16;
        source->count = count;
        source->loop = loop != 0;
        source->small = small != 0;
        s.source = std::move(source);
    }
    // the driver's voices
    for (int i = 0; i < Mixer::kCores * Mixer::kVoices; ++i) {
        Voice &v = voices_[i];
        a.pod(v.pct_l);
        a.pod(v.pct_r);
        a.pod(v.cur_l);
        a.pod(v.cur_r);
        a.pod(v.vol_rem);
        a.pod(v.vol_acc);
        a.pod(v.last_us);
        a.pod(v.vol_rate);
        a.pod(v.tgt_l);
        a.pod(v.tgt_r);
        a.pod(v.pitch);
        a.pod(v.paused);
        a.pod(v.saved_pitch);
        a.pod(v.pitch_rem);
        a.pod(v.pitch_acc);
        a.pod(v.pitch_rate);
        a.pod(v.pitch_tgt);
        a.pod(v.partner);
        a.pod(v.phase);
        a.pod(v.playing);
        a.pod(v.is_stream);
        a.pod(v.stop_when_silent);
        std::int32_t sound = v.sound ? static_cast<std::int32_t>(v.sound - sounds_.get()) : -1;
        std::int32_t stream = v.stream ? static_cast<std::int32_t>(v.stream - streams_.data()) : -1;
        a.pod(sound);
        a.pod(stream);
        if (a.loading()) {
            v.sound = sound >= 0 && sound < static_cast<std::int32_t>(kSounds) ? &sounds_[sound] : nullptr;
            v.stream = stream >= 0 && static_cast<std::size_t>(stream) < streams_.size() ? &streams_[stream] : nullptr;
        }
    }
    a.pod(group_volume_);
    a.pod(group_pause_);
    a.pod(group_reverb_);
    a.pod(next_vag_address_);
    a.pod(return_);
    a.pod(reverb_);
    a.pod(volume_);
    a.pod(reverbed_);
    a.pod(init_done_);
    for (auto &queue : batches_) {
        std::uint32_t waiting = static_cast<std::uint32_t>(queue.size());
        a.pod(waiting);
        if (a.loading()) queue.assign(std::min<std::uint32_t>(waiting, 64), std::vector<std::uint8_t>(kBatchBytes, 0));
        for (auto &batch : queue) a.raw(batch.data(), kBatchBytes);
    }
    a.pod(movie_buffer_);
    a.pod(movie_position_);
    a.pod(movie_stop_address_);
    a.pod(movie_started_);
    a.pod(movie_paused_);
    a.pod(frames_);
    if (a.version >= 3) {
        a.pod(stream_next_us_);
        a.pod(main_next_us_);
        a.pod(last_main_us_);
        a.pod(held_);
        std::uint32_t waiting = static_cast<std::uint32_t>(calls_.size());
        a.pod(waiting);
        if (a.loading()) calls_.assign(std::min<std::uint32_t>(waiting, 64), Call{});
        for (Call &call : calls_) a.pod(call);
    } else {
        std::uint64_t frame = 0;
        a.pod(frame);
        a.pod(main_next_us_);
        stream_next_us_ = main_next_us_;
        last_main_us_ = 0;
        std::memset(held_, 0, sizeof held_);
        calls_.clear();
    }
    a.pod(now_us_);
    a.pod(previous_us_);
    a.pod(stream_thread_free_at_us_);
    a.pod(preloading_);
    if (a.loading()) {
        movie_position_ %= 0x6000u;
        if (preloading_ >= static_cast<int>(streams_.size())) preloading_ = -1;
    }
    // the mixer, whose voices read from the sounds and the stream slots above
    Mixer::Names names;
    names.name_of = [this](const SourcePtr &source) -> std::uint32_t {
        if (source == memory_) return kNameMemory;
        for (std::size_t i = 0; i < streams_.size(); ++i)
            if (streams_[i].source == source) return kNameStream + static_cast<std::uint32_t>(i);
        return 0;  // a sound or stream that was replaced while the voice still held it: the voice reads nothing after a load
    };
    names.source_of = [this](std::uint32_t name, std::uint32_t &index) -> SourcePtr {
        if (name == kNameMemory) return memory_;
        if (name >= kNameStream) {
            const SourcePtr source = name - kNameStream < streams_.size() ? streams_[name - kNameStream].source : nullptr;
            if (!source || !streams_[name - kNameStream].source->window) return source;
            index += slot_address(name - kNameStream) / 16;  // before version 3 a stream's window was a source of its own
            return memory_;
        }
        if (name - kNameSound >= kSounds || !sounds_[name - kNameSound].address) return nullptr;
        index += sounds_[name - kNameSound].address / 16;  // before version 3 the index counted from the sound's start
        return memory_;
    };
    mixer_.state(a, names, movie_pull());
    std::uint32_t end = kStateMagic;
    a.pod(end);
    if (a.loading() && (!a.ok() || end != kStateMagic)) {
        clear();
        return false;
    }
    return true;
}

}
