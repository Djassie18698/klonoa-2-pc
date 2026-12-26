// PS-ADPCM: one 16-byte block (byte 0: filter << 4 | shift, byte 1: flags, 14 bytes = 28 samples) to 28 samples.
// The arithmetic is the sound chip's (and the runtime's spu2.cpp): the history s1/s2 carries over from block to block.
#pragma once

#include <algorithm>
#include <cstdint>

namespace sd2snd {

enum : std::uint8_t { kFlagEnd = 1, kFlagRepeat = 2, kFlagLoopStart = 4 };

inline void decode_block(const std::uint8_t *block, std::int16_t *out, std::int32_t &s1, std::int32_t &s2) {
    static constexpr int kFilter[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    const int shift = block[0] & 0xF, filter = std::min(block[0] >> 4, 4);
    const int f0 = kFilter[filter][0], f1 = kFilter[filter][1];
    for (int i = 0; i < 28; ++i) {
        const unsigned nibble = (block[2 + i / 2] >> ((i & 1) * 4)) & 0xFu;
        std::int32_t sample = static_cast<std::int16_t>(nibble << 12) >> shift;
        sample += (s1 * f0 + s2 * f1 + 32) >> 6;
        sample = std::clamp(sample, -32768, 32767);
        s2 = s1;
        s1 = sample;
        out[i] = static_cast<std::int16_t>(sample);
    }
}

}
