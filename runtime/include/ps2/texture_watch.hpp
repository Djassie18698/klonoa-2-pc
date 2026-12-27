#pragma once

// Which texture is bound, for native code that draws on VU1's thread (port/splashdown2/vu1_icon.cpp).
//
// A game's own VU1 program does not know the texture it draws with: TEX0 is written by other packets between the batches.
// While the watch is on, those packets are read in drawing order, on the thread that runs VIF1 and VU1, for BITBLTBUF, TRXREG and TEX0,
// and the bytes of 1 KB uploads (a palette of 256 colours, 32x32 texels of 8 bits) are hashed. bound() then names the texture by the content of its last upload. Off (the default) it
// costs one test per packet. It only reads; nothing it sees is changed.

#include <atomic>
#include <cstdint>

namespace ps2::texwatch {

struct Bound {
    std::uint64_t tex0 = 0;
    std::uint64_t texels = 0;  // FNV-1a (64 bit) of the bytes last uploaded to TEX0's address; 0: not seen, or of another size
    std::uint64_t clut = 0;    // the same for the palette's address
};

extern std::atomic<bool> g_on;
inline bool on() { return g_on.load(std::memory_order_relaxed); }
void turn(bool on);  // any thread; what is bound is known from the next uploads on

// The thread that runs VU1 only.
void packet(int path, const std::uint8_t *data, std::uint32_t qwc);  // every GIF packet, in drawing order (gs/gif.cpp)
Bound bound(int context);

// PRMODECONT and PRMODE as they stand, for a packet that has to change them and put them back. `known` is false until the game has
// written both since the watch was switched on.
struct Attributes {
    bool known = false;
    std::uint32_t prmodecont = 0, prmode = 0;
};
Attributes attributes();

}
