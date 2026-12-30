// Klonoa 2: Lunatea's Veil (USA, SLUS-20151): a 16:9 picture that shows more at the sides.
//
// The window stretches the console's 4:3 picture to 16:9 while widescreen is on. Every 3D matrix of the game that goes to the screen is
// made by one function of Sony's library, sceVu0ViewScreenMatrix, and its argument ax is how wide things are drawn. With 3/4 of it the
// stretch puts the right shape back and the camera sees a third more. The game leaves out what is off the screen by where that same
// matrix puts it, so it draws the new parts too. The 3D models of the status display (hearts, lives, keys) have matrices of their own,
// made by the same function around their own place on the screen, and keep their shape too. What the game draws flat (letters, pictures)
// is stretched.
//
// Asked at every call, so the F1 menu switches it while the game runs. The function is translated as it is: only the argument changes.
//
// PS2_NATIVE=-wide   off: widescreen only stretches

#include "ps2/cpu.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <bit>
#include <iterator>

namespace {

using namespace ps2;

constexpr std::uint32_t kWipeReturns = 0x001B5244u;  // nkWipeSetMatrix: a picture wipe has to cover the whole screen

bool view_screen_matrix(Cpu &c) {
    if (g_options.widescreen && c.r[31].w[0] != kWipeReturns)
        c.f[13] = std::bit_cast<std::uint32_t>(std::bit_cast<float>(c.f[13]) * 0.75f);
    return false;  // the game's own function goes on with it
}

constexpr native::Check kChecks[] = {
    {0x00305308u, 0x104u, 0xD67E9B19C8E01DA5ull},  // sceVu0ViewScreenMatrix
};
constexpr native::Hook kHooks[] = {
    {0x00305308u, view_screen_matrix, "sceVu0ViewScreenMatrix"},
};
constexpr native::Group kGroup = {"wide", "Klonoa 2: Lunatea's Veil, SLUS-20151", true, kChecks, std::size(kChecks), kHooks, std::size(kHooks), nullptr};
const native::Register g_register(kGroup);

}
