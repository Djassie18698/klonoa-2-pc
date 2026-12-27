#pragma once

// A ready-built release (CMake: PS2_RELEASE=ON, scripts/make_release.sh): the program is the whole game but for the player's disc image,
// and is started by its name alone. The port says what that means for its game (port/<game>/release.cpp); other builds have none of this.

#include <cstdint>
#include <string>
#include <vector>

namespace ps2::release {

// The first thing main does with the arguments. True: the run is over (the setup step, or the game is not set up), `exit_code` is the
// answer. False: `args` are ps2run's own arguments now.
bool begin(std::vector<std::string> &args, int &exit_code);

// The patches the code was translated with, put into the disc's program before it is loaded ("--patches built-in").
bool patch_program(std::vector<std::uint8_t> &elf);

}
