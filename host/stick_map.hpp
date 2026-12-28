#pragma once

// A game controller's analog stick as the console's pad bytes. No SDL here, so a test can run it without a window.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace stick_map {

// The stick's two axes as SDL reports them (-32768..32767, 0 in the middle) become the two pad bytes (0..255, 0x80 in the middle).
//
// A modern pad's stick moves in a round gate: pushed all the way on a diagonal it reads about 0.71 on each axis. A console pad
// reads close to the corner of the square there. A game that tests each axis on its own (Harvest Moon: A Wonderful Life runs only
// on a full push) then never sees a full push on a diagonal. So the push is stretched from the circle to the square: the same
// direction, and the longer of the two axes takes the length of the whole push. A push along one axis is not changed, and a push
// that is already in a corner stays there.
inline void to_bytes(int vx, int vy, std::uint8_t &x, std::uint8_t &y) {
    const int m = std::max(std::abs(vx), std::abs(vy));
    const double scale = m ? std::min(std::hypot(static_cast<double>(vx), static_cast<double>(vy)), 32768.0) / m : 1.0;
    const auto byte = [scale](int v) {
        const long s = std::clamp(std::lround(v * scale), -32768L, 32767L);
        return static_cast<std::uint8_t>((s + 32768) >> 8);
    };
    x = byte(vx);
    y = byte(vy);
}

// The left stick as the D-pad, for games that only read the D-pad (PS2_STICK_DPAD=1). Bits: 1 up, 2 right, 4 down, 8 left.
// A direction starts at 45 % of the way and holds until the stick is back at 30 %, so it does not flicker at the edge. Left and right get
// the wider part of the circle: a push up to 35 degrees off the horizontal walks without also pressing up or down.
inline unsigned dpad(std::uint8_t bx, std::uint8_t by, unsigned before) {
    const int x = bx - 0x80, y = by - 0x80, ax = std::abs(x), ay = std::abs(y);
    if (std::max(ax, ay) < (before ? 38 : 57)) return 0;
    unsigned now = 0;
    if (ax * 10 >= ay * 4) now |= x > 0 ? 2u : 8u;  // all but 22 degrees round straight up and down
    if (ay * 10 >= ax * 7) now |= y > 0 ? 4u : 1u;
    return now;
}

}  // namespace stick_map
