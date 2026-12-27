// Splashdown: Rides Gone Wild (USA, SLUS-20686): button names in the game's texts, for an Xbox pad (ps2/buttons.hpp).
//
// The symbols are swapped where they are drawn (vu1_icon.cpp); the texts of the lessons and a few messages spell the buttons out
// ("PRESS X TO CONTINUE", "hold the L1 button"), and X is another button on an Xbox pad. The three text files (F_ENG.RES,
// appstart/loc/L_*_ENG.bin) lie in the game's memory as they are on the disc. Every change is one character of the same width in the
// text (L1 LB, L2 LT, R1 RB, R2 RT, X A), made in place at a known offset, so nothing moves, and it is undone the same way when a
// PlayStation pad takes over. With PlayStation prompts nothing is searched or written, except once after a state was loaded: it may
// have been saved with the other names.
//
// Not changed: START and SELECT (the names on Xbox pads differ from one to the next), and what the trainer says aloud.

#include "button_texts.hpp"

#include "ps2/buttons.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

using namespace ps2;

struct Change {
    std::uint16_t offset;
    char ps, xbox;
};
constexpr Change kInGame[] = {
    {0x04CD, 'X', 'A'}, {0x0598, 'X', 'A'}, {0x19B6, 'X', 'A'}, {0x19F8, 'X', 'A'}, {0x1A4E, 'X', 'A'}, {0x1D3A, 'X', 'A'}, {0x1E53, 'X', 'A'},
    {0x2BD6, '1', 'B'}, {0x2BDA, '1', 'B'}, {0x2BE0, '2', 'T'}, {0x2D31, '1', 'B'}, {0x2D35, '1', 'B'}, {0x2D3B, '2', 'T'}, {0x3D96, '1', 'B'},
    {0x3E99, '1', 'B'}, {0x401D, '1', 'B'}, {0x4281, '1', 'B'}, {0x430C, '1', 'B'}, {0x4420, '1', 'B'}, {0x44C9, '1', 'B'}, {0x48D9, '1', 'B'},
    {0x4A14, '1', 'B'}, {0x4B59, '1', 'B'}, {0x4CD7, '1', 'B'}, {0x4F7C, '2', 'T'}, {0x50E7, '2', 'T'}, {0x5303, '2', 'T'}, {0x5606, '2', 'T'},
    {0x5848, '2', 'T'}, {0x5862, '1', 'B'}, {0x5866, '1', 'B'}, {0x586C, '2', 'T'},
};
constexpr Change kMenus[] = {
    {0x42FD, '1', 'B'}, {0x4301, '1', 'B'}, {0x4308, '2', 'T'},
};
constexpr Change kSystem[] = {
    {0x0C0E, 'X', 'A'},
};

// A text file: the 16 bytes after its length word (they stand in for the file; the length word itself need not be kept by the game).
struct Text {
    const char *name;
    std::uint8_t start[16];
    const Change *changes;
    std::size_t count;
};
constexpr Text kTexts[] = {
    {"in-game", {0x73, 0x74, 0x00, 0x6E, 0x64, 0x00, 0x72, 0x64, 0x00, 0x74, 0x68, 0x00, 0x74, 0x68, 0x00, 0x74}, kInGame, std::size(kInGame)},
    {"menus", {0x59, 0x45, 0x53, 0x00, 0x4E, 0x4F, 0x00, 0x41, 0x52, 0x45, 0x20, 0x59, 0x4F, 0x55, 0x20, 0x53}, kMenus, std::size(kMenus)},
    {"system", {0x3C, 0x23, 0x3E, 0x33, 0x3C, 0x2F, 0x23, 0x3E, 0x44, 0x6F, 0x20, 0x79, 0x6F, 0x75, 0x20, 0x77}, kSystem, std::size(kSystem)},
};
constexpr std::size_t kCount = std::size(kTexts);

constexpr std::uint32_t kFrom = 0x00400000u, kStep = 0x00080000u;  // above the program; so much of memory is searched per frame

std::uint32_t g_at[kCount] = {};  // where a file's byte 0 lies, 0: not known
std::uint32_t g_search = kFrom;
int g_rounds_left = 0;  // PlayStation prompts: passes over the memory still to make
bool g_was_xbox = false;
std::uint64_t g_frame = ~0ull;

// The text lies there, and every place holds one of the two characters.
bool fits(const Text &t, std::uint32_t at) {
    if (at < kFrom || at + 0x10000u > kRamSize || std::memcmp(g_ram + at + 4, t.start, 16)) return false;
    return std::all_of(t.changes, t.changes + t.count, [&](const Change &c) { const char now = static_cast<char>(g_ram[at + c.offset]); return now == c.ps || now == c.xbox; });
}

void apply(const Text &t, std::uint32_t at, bool xbox) {
    for (std::size_t i = 0; i < t.count; ++i) {
        const char want = xbox ? t.changes[i].xbox : t.changes[i].ps;
        if (static_cast<char>(g_ram[at + t.changes[i].offset]) != want) st8(at + t.changes[i].offset, static_cast<std::uint8_t>(want));
    }
}

void search() {
    const std::uint32_t end = std::min<std::uint32_t>(g_search + kStep, kRamSize - 16);
    for (std::uint32_t a = g_search; a < end; a += 4)
        for (std::size_t i = 0; i < kCount; ++i)
            if (!g_at[i] && !std::memcmp(g_ram + a, kTexts[i].start, 4) && fits(kTexts[i], a - 4)) {
                g_at[i] = a - 4;
                std::fprintf(stderr, "[buttons] %s texts at %08X\n", kTexts[i].name, a - 4);
            }
    g_search = end;
    if (end >= kRamSize - 16) {
        g_search = kFrom;
        if (g_rounds_left) --g_rounds_left;
    }
}

void state_loaded(const std::uint8_t *, std::size_t) { g_rounds_left = 1, g_search = kFrom; }
const native::StateHooks kState = {"buttons", nullptr, state_loaded, nullptr};
const bool g_added = (native::add_state(kState), true);

}

namespace sd2 {

void button_texts() {
    if (frames_run() == g_frame) return;
    g_frame = frames_run();
    const bool xbox = xbox_prompts();
    if (g_was_xbox && !xbox) g_rounds_left = std::max(g_rounds_left, 1);
    g_was_xbox = xbox;
    if (!xbox && !g_rounds_left) return;
    bool all = true;
    for (std::size_t i = 0; i < kCount; ++i) {
        if (g_at[i] && !fits(kTexts[i], g_at[i])) g_at[i] = 0;
        if (g_at[i]) apply(kTexts[i], g_at[i], xbox);
        all = all && g_at[i];
    }
    if (!all) search();
    else if (g_rounds_left) --g_rounds_left;
}

}
