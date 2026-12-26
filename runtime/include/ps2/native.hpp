#pragma once

// Native hooks: places in a game's translated code where native C++ may take over.
//
// The translator writes a call to native_call() before every instruction listed with `eerecomp --natives <file>`
// (scripts/port.sh: games/<name>/natives.txt, or port/<name>/natives.txt). Mostly that is the first instruction of one of
// the game's functions. Native code registers a handler for the address; when the handler returns true the translated code
// returns to the function's caller at once (the handler has set v0/v1 or f0), when it returns false the translated
// instruction and everything after it run as if there were no hook.
//
// Handlers come in groups ("files", "pad", ...). A group is for one build of one game: it names bytes of the boot program
// (Check) that must be in memory as it expects, and it is only switched on when they are. PS2_NATIVE in the environment
// (or switches.txt) turns groups and single hooks on and off, see native.cpp.

#include "cpu.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2 {

namespace state {
class Stream;
}

// Called by translated code (the only caller). False: go on with the translated instruction at pc.
bool native_call(Cpu &c, std::uint32_t pc);

namespace native {

// True: the call is done, return to the caller (c.r[31]). False: run the translated code.
// A handler runs on the game's thread in the middle of translated code. It may read and write the registers and the
// game's memory (ps2/memory.hpp). It must not call translated code and must not wait for the game.
using Handler = bool (*)(Cpu &c);

struct Hook {
    std::uint32_t address;
    Handler handler;
    const char *name;  // for the log and for PS2_NATIVE=-name
};

// `size` bytes of main memory at `address`, as the boot program's file puts them there, hash to `hash` (FNV-1a, 64 bit;
// native::hash() computes it, and the log names the value found when it differs).
struct Check {
    std::uint32_t address;
    std::uint32_t size;
    std::uint64_t hash;
};

struct Group {
    const char *name;         // the word in PS2_NATIVE
    const char *game;         // which build it is for, for the log: "SLUS-20686"
    bool on_by_default;       // without a word about it in PS2_NATIVE
    const Check *checks;
    std::size_t check_count;
    const Hook *hooks;
    std::size_t hook_count;
    // Optional. Called when the group is about to be switched on, with what PS2_NATIVE gives after "name=" ("" when
    // nothing): false leaves the whole group off (a folder it needs is missing, say), and the game runs its own code.
    bool (*start)(const std::string &mode);
};

// Registers a group. Call it before the game's program is loaded, for example from the constructor of a static object
// (the group and what it points to must stay valid).
void add(const Group &group);
struct Register {
    explicit Register(const Group &group) { add(group); }
};

// The addresses the translation asks at (the generated table.cpp calls this). A hook at any other address can never
// run; the log says so.
void compiled(const std::uint32_t *addresses, std::size_t count);

// The boot program is in memory (system.cpp, load_elf): checks every group and switches the hooks on or off.
void program_loaded();

std::uint64_t hash(std::uint32_t address, std::uint32_t size);
bool active(const char *group);
// Switches a group on after the start, whatever PS2_NATIVE says: for a save state that was made with the group's native code and
// cannot go on without it (the module it stands in for is not in the state). The group's checks must fit and its start() is asked
// (with `mode`); false when it stays off. Nothing happens, and true, when it is on already.
bool activate(const char *group, const std::string &mode = {});

// ---- what the host offers a handler ----

// A controller as the host has it for this frame (latched once a frame, so a run repeats exactly; scripted --press and
// --axis input arrives the same way). `buttons` has a 1 for a pressed button, in the order of the controller's own
// report: select, l3, r3, start, up, right, down, left, l2, r2, l1, r1, triangle, circle, cross, square (bit 0 first).
struct Pad {
    bool connected = false;
    std::uint16_t buttons = 0;
    std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};  // right x, right y, left x, left y
    std::uint8_t pressure[16] = {};                  // by button bit, 0 when not pressed
};
Pad pad(int index);                                                 // host pad 0-3
// The host pad in a controller port (0, 1) and slot (0 without a multitap), -1 when that place is empty; and its state
// (not connected for -1). PS2_MULTITAP=1 puts host pads 0-3 in the four slots of port 0, as the emulated ports do.
int pad_index(int port, int slot);
Pad pad_at(int port, int slot);
void set_rumble(int index, bool small_motor, std::uint8_t large);   // what the window run sends to the controller

// ---- state a port keeps outside the machine (a native sound engine's voices, say) ----

// Save states and run-ahead ask every registered part. In a state file each part that has something to keep gets a section of its own
// right before the file's end mark; a file without the section loads too (the part is told so), and a part that keeps nothing writes
// nothing, so a run with every group off makes the same files as a build without native code.
struct StateHooks {
    const char *name;  // the section's name, up to 7 characters
    // Saving to a file: append what must be kept to `out`. Leaving it empty writes no section.
    void (*save)(std::vector<std::uint8_t> &out);
    // A file was loaded (the whole machine is in place): the section's bytes, or size 0 when the file has none.
    void (*load)(const std::uint8_t *data, std::size_t size);
    // Run-ahead: true = remember everything in memory (a prediction starts), false = put it back (the prediction is thrown away).
    void (*checkpoint)(bool save);
};
void add_state(const StateHooks &hooks);  // call once, before the game's program is loaded; `hooks` must stay valid
void state(ps2::state::Stream &s);        // machine_state() calls this (system.cpp)

// The game folder (--game-dir), "" when the run has none; and the folder of loose files the disc was given as
// (--disc <folder>), "" when the disc is an image.
std::string game_dir();
std::string disc_dir();

}

}
