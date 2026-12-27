// The effect unit of one of the sound chip's cores as the game's driver sets it: LIBSD's mode 7, "echo".
//
// The chip's effect unit (public PlayStation hardware documentation, nocash's psx-spx, "SPU Reverb") is a ring of memory it walks
// through once every two samples, the left side in the even ones and the right side in the odd ones: two same-side and two cross-side
// reflections, four taps and two all-pass filters. A filter of 39 weights brings the sound down to that rate and back up again. The
// arithmetic is that of the runtime's emulated chip (runtime/src/iop/spu2.cpp, run_reverb), one sample at a time instead of 32, and
// gives the same samples. In the echo mode the taps 2 to 4 and the all-pass filters are at volume 0; they are kept because a store of
// one of them passes through the ring all the same.
#pragma once

#include "sd2snd/iface.hpp"

#include <cstdint>
#include <memory>

namespace sd2snd {

class Echo {
public:
    // sceSdSetEffectAttr(core, {mode 7, delay, feedback}), with the ring cleared. The driver's Init gives 0x30 and 0x18.
    Echo(std::uint32_t delay, std::uint32_t feedback);
    // One stereo sample of everything sent to the unit in, one stereo sample of echo out. right: this is an odd sample of the chip's.
    void run(const std::int32_t in[2], std::int32_t out[2], bool right);

    std::uint32_t delay() const { return delay_; }
    std::uint32_t feedback() const { return feedback_; }
    void state(Archive &a);

private:
    static constexpr std::uint32_t kSize = 0xC020;  // the ring LIBSD gives mode 7, in 16-bit words
    struct Cells {                                  // one side's places in the ring, from where the walk is
        std::uint32_t same_src, same_dst, same_prev, cross_src, cross_dst, cross_prev, tap, apf1_src, apf1_dst, apf2_src, apf2_dst;
    };
    void step(unsigned side);

    std::uint32_t delay_, feedback_;
    std::int32_t wall_;
    Cells cells_[2];
    std::unique_ptr<std::int16_t[]> ring_;
    std::uint32_t at_ = 0, loud_ = 0;  // loud_: cells of the ring that are not 0
    // The last 64 samples that went in and the last 32 results a side; a sum over 39 (20) of them reads backwards from the newest.
    std::int16_t in_[2][64] = {}, made_[2][32] = {};
    std::uint32_t in_at_ = 0, made_at_[2] = {0, 0};
    std::uint32_t still_ = 0;  // samples in a row with nothing going in and nothing in the ring
};

}
