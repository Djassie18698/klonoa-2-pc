#pragma once

#include "ps2/native.hpp"

namespace sd2 {
// A driver for test runs (PS2_AUTOPILOT, autopilot.cpp): adds the throttle and the steering for `player` (0 or 1) to what
// the host's controller says. Changes nothing when the switch is not set.
void autopilot(int player, ps2::native::Pad &pad);
}
