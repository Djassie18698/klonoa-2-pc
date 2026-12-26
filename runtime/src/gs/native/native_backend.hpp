#pragma once

#include "../backend.hpp"

#include <cstdint>

// Splashdown: Rides Gone Wild's own renderer (PS2_GS=native): Direct3D 11, one times the console's resolution.
// It reads the GIF packets itself, keeps every frame and depth buffer the game draws into as a texture on the card, and keeps the
// 4 MB of graphics memory (gs::memory()) as the truth for everything else: a buffer's rows are written back to it when something
// reads them another way (a download, a texture in another pixel format, another buffer over the same bytes), and read from it when
// a buffer is drawn into without being cleared. What is exact and what is not: port/graphics/stage1.md.
namespace ps2::gs::native {

const Backend &backend();

// For the replay tool: the number of the record being replayed (printed with PS2_NATIVE_LOG lines), and the counters so far.
extern std::uint64_t g_record;
struct Counters {
    std::uint64_t batches, draws, prims, readbacks, readback_pixels, loads, load_pixels, decodes, decode_pixels, tex_hits, direct, feedback, downloads, uploads, upload_pixels,
        sw_batches, sw_inexact, two_pass, dead_rows, clears, unsupported, over_batches, shuffles, moved_rows, converted_pages, gone_pages, partial_rows, over3, rov_batches, rov_depth, rov_not;
};
Counters counters();

}
