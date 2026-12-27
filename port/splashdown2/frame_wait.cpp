// Splashdown: Rides Gone Wild (USA, SLUS-20686): the frame limiter's waiting loop, told to the runtime.
//
// After each picture the game waits (0x001E39D0) until enough vertical blanks have been counted (0x00451AE8) or 17 ms for each of them
// have passed; then it only goes on for the blanks. A turn of the loop turns interrupts off, reads T0_COUNT and the number of times
// it ran over, turns them on again and works out the milliseconds since the first turn. The count changes every few turns, so the
// runtime's own skip of waiting loops does not see it. This says when a turn stays in the loop (hw::TimerWait); the runtime then moves
// the clock forward by whole turns. Every read that is still made gives what it gives without this, at the same cycle.
//
// PS2_NATIVE=-wait   off: every turn runs

#include "hw.hpp"
#include "ps2/cpu.hpp"
#include "ps2/fpu.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <iterator>

namespace {

using namespace ps2;

constexpr std::uint32_t kBlanks = 0x00451AE8u;
constexpr std::uint32_t kPerTick = 0x487A0000u, kTicks = 0x4D0CA000u;  // 256000 / 147456000: milliseconds of a tick of the count

// 0x001E3B0C to 0x001E3BE4 for this count. $16: how often the count ran over, $17: the blanks to wait for, $f20: the longest wait,
// $f21: the time of the first turn.
bool goes_on(const Cpu &c, std::uint32_t count) {
    const std::uint32_t over = c.r[16].w[0] * 100u;
    if (static_cast<std::int32_t>(over) < 0 || static_cast<std::int32_t>(ld32(kBlanks)) >= c.r[17].sw[0]) return false;
    const fp::GuestFloats guest;
    std::uint32_t flags = c.fcr31;
    std::uint32_t t = fp::ee::div(flags, fp::ee::mul(flags, kPerTick, fp::cvt_s_w(count)), kTicks);
    t = fp::ee::sub(flags, fp::ee::add(flags, t, fp::cvt_s_w(over)), c.f[21]);
    return fp::key(t) <= fp::key(c.f[20]);
}

constexpr hw::TimerWait kWait{0, 0x001E3B0Cu, goes_on};

bool start(const std::string &) {
    hw::know_timer_wait(&kWait);
    return true;
}

constexpr native::Check kChecks[] = {
    {0x001E39D0u, 0x23Cu, 0xAF6C8B2D6B0E697Full},  // the wait
    {0x00396160u, 0x60u, 0x30A42EA269A933CCull},   // interrupts off, on
};
constexpr native::Group kGroup = {"wait", "Splashdown: Rides Gone Wild, SLUS-20686", true, kChecks, std::size(kChecks), nullptr, 0, start};
const native::Register g_register(kGroup);

}
