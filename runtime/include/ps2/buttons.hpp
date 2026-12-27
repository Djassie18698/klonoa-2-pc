#pragma once

// Which button names a game's prompts show: the PlayStation symbols the game draws, or those of an Xbox pad (A for cross, B for circle,
// X for square, Y for triangle, LB/LT/RB/RT for L1/L2/R1/R2: the same places on the pad).
//
// PS2_BUTTONS=auto   (default) by the controller in use: `ps` for a PlayStation or Nintendo pad and with none, `xbox` for the others
// PS2_BUTTONS=xbox   always the Xbox names
// PS2_BUTTONS=ps     always the game's own symbols
//
// The host says what is plugged in (host/window.cpp); a port that can swap its game's symbols asks xbox_prompts() for every one it draws.

namespace ps2 {

enum class PadLabels { None, PlayStation, Xbox };
void set_pad_labels(PadLabels labels);  // any thread; the controller in use changed
bool xbox_prompts();                    // any thread

}
