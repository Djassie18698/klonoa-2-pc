// Texture packs for the native renderer: the pictures a player puts in place of the game's textures, and the dump they are made from
// (docs/texture_packs.md). No Direct3D here: native_backend.cpp asks with a texture's texels and gets the replacement's.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::gs::native::pack {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

// A texture's name: the hash of what it looks like, whatever address it lies at and whatever file or palette slot it came from.
//   XXH3-64 over eight 32-bit words {'SDT1', width, height, GS pixel format, 0, 0, 0, 0} and then the texels of the largest level, row by row,
//   as red, green, blue, alpha bytes with the palette (and TEXA, for formats without alpha of their own) already applied; alpha as the GS has
//   it, 0x80 = opaque.
u64 name_of(const u32 *texels, u32 width, u32 height, u32 psm);

// A replacement file
struct File {
    std::string path;
    u64 hash = 0;
    u32 w = 0, h = 0;     // of the game's texture, from the file's name
    bool full = false;    // alpha goes 0 to 255 in the GS's own units
    enum State : int { idle, queued, ready, failed };
    std::atomic<int> state{idle};
    // when ready: the picture and its smaller levels (each half of the one before), RGBA with the GS's alpha
    u32 times = 1, levels = 1;  // how many times the size of the game's texture; the levels there are
    std::vector<u32> texels;
    File *large = nullptr;  // this is a smaller size of that texture, which the game uses far away (_levels.txt): that one's picture serves
    // the renderer's, on its thread
    u32 heap = 0, on_card = 0;  // where it lies on the card, and how many texels; 0: not there
    u64 used = 0;
};

// Reads PS2_TEXTURES (a folder; 0 or off: none) or takes the folder "textures" in the game's folder, lists its files and starts to read them
// beside the game. Again after a lost device: only forgets what was on the card.
void open();
void close();
bool any();                       // there are replacements
File *find(u64 hash);             // null: none for this texture
bool want(File &file);            // true: ready to be used. Else it is on its way (or broken).
void loaded_on_card(File &file);  // the renderer has a copy: the one in memory may go when memory is short
void for_all(void (*what)(File &));

// The dump (PS2_TEXTURES_DUMP=<folder>). A texture is written once the game drew with it in kDumpAfter different frames.
constexpr u32 kDumpAfter = 8, kDumpAfterIndexed = 2;  // (films and what is made anew all the time have no palette)
bool dumping();
void dump(u64 hash, u32 psm, u32 width, u32 height, std::vector<u32> &&texels);
void dump_left_out(u32 psm, u32 width, u32 height, u32 address, const char *why);  // for the list of what was not written

// (for open(), and tests) the levels below the largest, appended to it
u32 add_levels(std::vector<u32> &texels, u32 width, u32 height, u32 most);

}
