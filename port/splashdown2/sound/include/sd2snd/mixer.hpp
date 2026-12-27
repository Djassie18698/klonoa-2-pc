// A 48-voice mixer at 48000 Hz that behaves like the part of the PS2's sound chip (SPU2, two cores of 24 voices) which
// PS2SOUND.IRX uses. It knows nothing about the game: the driver port (driver.hpp) sets it the way the IRX set the chip through
// libsd, and the methods are named after what they stood for there.
//
// Kept from the chip, because it decides what is heard: PS-ADPCM read block by block with the blocks' own end / repeat / loop-start
// flags (the loop address survives a key on, as on the emulated chip), the pitch counter (0x1000 = one sample a sample) with the
// four-point Gaussian interpolation, the ADSR envelope, voice volumes of 15 bits whose sign bit inverts the phase, volume sweeps,
// both cores' master volume with core 0 passing through core 1, saturation at each stage, and the block-transfer input of core 0
// (film sound), and the effect unit in the one mode the driver uses (echo.hpp). Left out: noise, pitch modulation, the IRQ address and
// the output rings in sound memory.
#pragma once

#include "sd2snd/echo.hpp"
#include "sd2snd/iface.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace sd2snd {

// Where a voice reads its sound from: 16-byte PS-ADPCM blocks by index. nullptr = nothing there (the voice stops).
// The pointer only has to stay valid until the next call.
struct BlockSource {
    virtual ~BlockSource() = default;
    virtual const std::uint8_t *block(std::uint32_t index) = 0;
    // A source that stands for a window of sound memory (a stream) says where in that memory a block of it lies: a voice keeps its loop
    // address as such a place, which outlives the stream. false: the source is the memory.
    virtual bool home(std::uint32_t, std::shared_ptr<BlockSource> &, std::uint32_t &) { return false; }
};
using SourcePtr = std::shared_ptr<BlockSource>;

class Mixer {
public:
    static constexpr int kCores = 2, kVoices = 24;
    static constexpr std::uint32_t kIdleBlock = 0x500;  // libsd's silent block, which every voice reads from power-on (address 0x5000)

    Mixer();
    void set_memory(SourcePtr memory);  // the chip's sound memory: where a voice's loop address points until a sound sets it. Resets.
    void reset();  // as libsd's sceSdInit leaves the chip

    // voice registers (sceSdSetParam / sceSdGetParam / sceSdSetAddr)
    void set_volume(int core, int voice, int side, std::uint16_t value);  // VOLL / VOLR, raw register value
    std::uint16_t volume(int core, int voice, int side) const;
    void set_pitch(int core, int voice, std::uint16_t value);
    void set_adsr(int core, int voice, std::uint16_t adsr1, std::uint16_t adsr2);
    void set_start(int core, int voice, SourcePtr source, std::uint32_t index = 0);  // SSA
    std::uint16_t envelope(int core, int voice) const;                               // ENVX
    // switches (sceSdSetSwitch / sceSdGetSwitch), one bit per voice
    void key_on(int core, std::uint32_t mask);
    void key_off(int core, std::uint32_t mask);
    std::uint32_t ended(int core) const;  // ENDX
    void set_dry(int core, std::uint32_t mask) { cores_[core].dry = mask; }  // VMIXL and VMIXR
    void set_wet(int core, std::uint32_t mask) {  // VMIXEL and VMIXER
        if (tap) tapped_wet_[core] = mask;
        if (!tap || !tap(core, 0x18C, mask)) cores_[core].wet = mask;
    }
    std::uint32_t wet(int core) const { return tap ? tapped_wet_[core] : cores_[core].wet; }  // (the driver reads back what it wrote)
    // core registers
    void set_master_volume(int core, int side, std::uint16_t value);  // MVOLL / MVOLR
    void set_effect_volume(int core, std::int16_t value) { if (!tap || !tap(core, 0x1004, static_cast<std::uint16_t>(value))) cores_[core].evol = value; }  // EVOLL and EVOLR
    void set_echo(int core, std::uint32_t delay, std::uint32_t feedback) { cores_[core].echo = std::make_unique<Echo>(delay, feedback); }  // sceSdSetEffectAttr
    void set_input_volume(std::int16_t left, std::int16_t right);  // BVOLL / BVOLR of core 0
    // sceSdBlockTrans on core 0: `pull` hands over the next 1024 bytes (512 left, 512 right) each time 256 frames of room are free
    void start_input(std::function<bool(std::uint8_t *)> pull);
    void stop_input();
    void set_input_phase(unsigned frames) { input_phase_ = frames % 512; }  // where the chip's input ring stands at frame 0 (tools)
    bool input_running() const { return static_cast<bool>(pull_); }

    void render(std::int16_t *out, std::size_t frames);  // interleaved stereo

    // Save states. The mixer does not own what its voices read from: `name_of` gives a source a number the owner can find it by again
    // (0 = none, also for a source the owner no longer knows), `source_of` is the way back. When loading, `pull` is the block-transfer
    // input as start_input() would get it; it is taken only if the state had the input running.
    struct Names {
        std::function<std::uint32_t(const SourcePtr &)> name_of;
        std::function<SourcePtr(std::uint32_t name, std::uint32_t &index)> source_of;
    };
    void state(Archive &a, const Names &names, std::function<bool(std::uint8_t *)> pull);

    // where the voice's reader goes on after the blocks it has decoded (the chip's NAX): the block's index in what it plays
    std::uint32_t next_block(int core, int voice) const { return cores_[core].voices[voice].next.index; }

    // for tools (replay --writes): sees every register write before it takes effect, by the chip's register offset (0x1000 + offset for the
    // cores' volumes). True: the tool keeps it and brings it back with apply() when it is due.
    std::function<bool(int core, std::uint32_t offset, std::uint32_t value)> tap;
    void apply(int core, std::uint32_t offset, std::uint32_t value);

    // for tests and reports
    bool sounding(int core, int voice) const;
    void set_solo(std::uint64_t mask) { solo_ = mask; }  // bit core*24+voice: only these voices are mixed (all when 0)

private:
    enum Phase : std::uint8_t { kOff, kAttack, kDecay, kSustain, kRelease };
    struct Envelope {
        int counter = 0;
        std::int32_t level = 0;
    };
    struct Place {
        SourcePtr source;
        std::uint32_t index = 0;
    };
    struct Voice {
        std::uint16_t vol[2] = {0, 0}, pitch = 0x3FFF, adsr1 = 0, adsr2 = 0;
        Envelope sweep[2];
        Place start, loop, next, block[2];
        std::uint8_t flags[2] = {};
        bool end = false;
        Phase phase = kOff;
        Envelope env;
        std::int16_t buffer[56] = {};
        std::int32_t s1 = 0, s2 = 0;
        std::uint32_t position = 0;
    };
    struct Core {
        Voice voices[kVoices];
        std::uint32_t dry = 0xFFFFFF, wet = 0xFFFFFF;
        std::uint16_t mvol[2] = {0, 0};
        Envelope master[2];
        std::int16_t evol = 0, bvol[2] = {0, 0};
        std::unique_ptr<Echo> echo;  // nothing: the effect unit is off
    };

    void decode(Voice &v, int slot, bool samples = true);
    void enter_block(Voice &v, bool samples = true);
    void run_silent(Voice &v);
    void start(Voice &v);
    std::int32_t step(Voice &v);
    void feed_input();

    SourcePtr memory_;
    Core cores_[kCores];
    std::uint32_t tapped_wet_[kCores] = {0xFFFFFF, 0xFFFFFF};
    std::function<bool(std::uint8_t *)> pull_;
    std::int16_t input_[512][2] = {};
    unsigned input_read_ = 0, input_count_ = 0, since_feed_ = 0, input_phase_ = 0;
    std::uint64_t rendered_ = 0;
    std::uint64_t solo_ = 0;
};

}
