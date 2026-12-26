// See echo.hpp.
#include "sd2snd/echo.hpp"

#include <algorithm>
#include <cstring>

namespace sd2snd {

namespace {

// Every second weight of the 39 is 0 but the middle one, and they are the same from both ends.
constexpr std::int32_t kTaps[10] = {-1, 2, -10, 35, -103, 266, -616, 1332, -2960, 10246}, kMiddle = 16384;
// the volumes LIBSD sets in mode 7, besides the feedback
constexpr std::int32_t kReflection = 0x7FFF, kTap = 0x7FFF, kInput = -0x8000;

std::int16_t clamp16(std::int32_t v) { return static_cast<std::int16_t>(std::clamp(v, -32768, 32767)); }
std::int32_t mul15(std::int32_t sample, std::int32_t volume) { return sample * volume >> 15; }

}

Echo::Echo(std::uint32_t delay, std::uint32_t feedback) : delay_(delay), feedback_(feedback), ring_(std::make_unique<std::int16_t[]>(kSize)) {
    wall_ = static_cast<std::int16_t>(static_cast<std::uint16_t>(feedback * 0x102u));
    // LIBSD works the places out in units of four words from the delay, in 16 bits
    const std::uint32_t n = delay + 1;
    const auto place = [](std::uint32_t units) { return ((units & 0xFFFFu) * 4u) % kSize; };
    const auto back = [](std::uint32_t from, std::uint32_t by) { return (from + kSize - by) % kSize; };
    const std::uint32_t same_l = place(n * 0x40u - 3u), same_r = place(n * 0x20u - 3u), src_l = place(n * 0x20u + 9u), src_r = place(9u);
    const std::uint32_t cross_dst = place(0x1FFFu), cross_src = place(0x1FFEu), all_pass = 0xCu;  // the cross-side reflections do not move
    const std::uint32_t apf1_l = place(n * 0x20u + 8u), apf1_r = place(n * 0x20u + 4u), apf2_l = place(8u), apf2_r = place(4u);
    cells_[0] = {src_l, same_l, back(same_l, 1), cross_src, cross_dst, back(cross_dst, 1), src_l, back(apf1_l, all_pass), apf1_l, back(apf2_l, all_pass), apf2_l};
    cells_[1] = {src_r, same_r, back(same_r, 1), cross_src, cross_dst, back(cross_dst, 1), src_r, back(apf1_r, all_pass), apf1_r, back(apf2_r, all_pass), apf2_r};
}

// One step of a side: at this sample the filter sees the 39 samples before it.
void Echo::step(unsigned side) {
    const auto before = [&](std::uint32_t n) { return static_cast<std::int32_t>(in_[side][(in_at_ - n) & 63u]); };  // 1 = the newest
    std::int32_t sum = before(20) * kMiddle;
    for (unsigned j = 0; j < 10; ++j) sum += kTaps[j] * (before(39 - 2 * j) + before(1 + 2 * j));
    const std::int32_t input = mul15(clamp16(sum >> 15), kInput);

    const auto place = [&](std::uint32_t offset) { return at_ + offset < kSize ? at_ + offset : at_ + offset - kSize; };
    const auto cell = [&](std::uint32_t offset) { return static_cast<std::int32_t>(ring_[place(offset)]); };
    const auto store = [&](std::uint32_t offset, std::int32_t value) {
        std::int16_t &to = ring_[place(offset)];
        const std::int16_t v = clamp16(value);
        loud_ += (v != 0) - (to != 0);
        to = v;
    };
    // everything is read before anything is written
    const Cells &c = cells_[side];
    const std::int32_t same_prev = cell(c.same_prev), cross_prev = cell(c.cross_prev), d1 = cell(c.apf1_src), d2 = cell(c.apf2_src);
    const std::int32_t same = mul15(input + mul15(cell(c.same_src), wall_) - same_prev, kReflection) + same_prev;
    const std::int32_t cross = mul15(input + mul15(cell(c.cross_src), wall_) - cross_prev, kReflection) + cross_prev;
    const std::int32_t tap = mul15(cell(c.tap), kTap);
    store(c.same_dst, same);
    store(c.cross_dst, cross);
    store(c.apf1_dst, tap);
    store(c.apf2_dst, d1);
    made_[side][made_at_[side]++ & 31u] = clamp16(d2);
}

void Echo::run(const std::int32_t in[2], std::int32_t out[2], bool right) {
    const std::int16_t l = clamp16(in[0]), r = clamp16(in[1]);
    still_ = l == 0 && r == 0 && loud_ == 0 ? still_ + 1 : 0;
    if (still_ > 128) {  // both filters have run empty too: nothing but zeros from here on (the place in an empty ring does not matter)
        still_ = 129;
        out[0] = out[1] = 0;
        return;
    }
    const unsigned side = right ? 1 : 0;
    step(side);
    if (right) at_ = at_ + 1 == kSize ? 0 : at_ + 1;
    in_[0][in_at_ & 63u] = l;
    in_[1][in_at_ & 63u] = r;
    ++in_at_;
    // Up again: the side that has just made a step gets the filter's sum, the other one its value in the middle.
    const auto made = [&](unsigned s, std::uint32_t n) { return static_cast<std::int32_t>(made_[s][(made_at_[s] - n) & 31u]); };  // 1 = the newest
    std::int32_t sum = 0;
    for (unsigned j = 0; j < 10; ++j) sum += kTaps[j] * (made(side, 20 - j) + made(side, 1 + j));
    out[side] = clamp16((sum * 2) >> 15);
    out[1 - side] = made(1 - side, 10) * 0x7FFF >> 15;
}

void Echo::state(Archive &a) {
    std::uint8_t loud = loud_ != 0;
    a.pod(loud);
    if (loud) a.raw(ring_.get(), kSize * sizeof(std::int16_t));  // an empty ring, the usual case, is not written
    else if (a.loading()) std::memset(ring_.get(), 0, kSize * sizeof(std::int16_t));
    a.pod(at_);
    a.pod(in_);
    a.pod(made_);
    a.pod(in_at_);
    a.pod(made_at_);
    a.pod(still_);
    if (a.loading()) {
        at_ %= kSize;
        loud_ = static_cast<std::uint32_t>(kSize - std::count(ring_.get(), ring_.get() + kSize, std::int16_t{0}));
    }
}

}
