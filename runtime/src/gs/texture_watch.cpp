#include "ps2/texture_watch.hpp"

#include <algorithm>
#include <cstring>
#include <map>

namespace ps2::texwatch {

std::atomic<bool> g_on{false};

namespace {

constexpr std::uint32_t kHashed = 1024;  // bytes: uploads of this size are hashed (a palette of 256 colours, 32x32 texels of 8 bits)
constexpr std::uint64_t kSeed = 1469598103934665603ull, kPrime = 1099511628211ull;

struct Path {
    bool active = false;
    std::uint32_t flg = 0, nreg = 0;
    bool registers = false;  // PACKED data with A+D or TEX0 among its registers; vertices are skipped in one step
    std::uint64_t left = 0, regs = 0, index = 0;
} g_path[4];

std::map<std::uint32_t, std::uint64_t> g_small;  // first block of an upload -> hash of its bytes
std::uint64_t g_bitblt = 0, g_trxreg = 0, g_tex0[2] = {}, g_prmode = 0, g_prmodecont = 0;
bool g_cont_seen = false, g_attributes = false;  // PRMODECONT and PRMODE have been written since the start
std::uint64_t g_hash = 0;
std::uint32_t g_bytes = 0, g_have = 0;  // of the upload under way; g_bytes 0: none
std::atomic<bool> g_restart{true};

std::uint32_t bits_of(std::uint32_t psm) {
    switch (psm & 0xFu) {
    case 1: return 24;
    case 2: case 0xA: return 16;
    case 3: return 8;
    case 4: case 0xC: return 4;
    case 0xB: return 8;
    default: return 32;
    }
}

void begin() {
    const std::uint32_t w = static_cast<std::uint32_t>(g_trxreg) & 0xFFFu, h = static_cast<std::uint32_t>(g_trxreg >> 32) & 0xFFFu;
    const std::uint32_t to = static_cast<std::uint32_t>(g_bitblt >> 32) & 0x3FFFu, psm = static_cast<std::uint32_t>(g_bitblt >> 56) & 0x3Fu;
    g_bytes = static_cast<std::uint32_t>(std::uint64_t{w} * h * bits_of(psm) / 8);
    g_have = 0, g_hash = kSeed;
    // what lay in the blocks this upload writes is gone (its rectangle is taken as packed; a wide buffer writes further apart, but
    // an entry that is written over there gets its own upload before it is drawn with again)
    g_small.erase(g_small.lower_bound(to), g_small.lower_bound(to + std::max(1u, (g_bytes + 255) / 256)));
}

void data(const std::uint8_t *p, std::uint64_t size) {
    if (!g_bytes) return;
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::uint64_t>(size, g_bytes - g_have));
    if (g_bytes == kHashed)
        for (std::uint32_t i = 0; i < n; ++i) g_hash = (g_hash ^ p[i]) * kPrime;
    g_have += n;
    if (g_have < g_bytes) return;
    if (g_bytes == kHashed) g_small[static_cast<std::uint32_t>(g_bitblt >> 32) & 0x3FFFu] = g_hash;
    g_bytes = 0;
}

void write(std::uint32_t reg, std::uint64_t value) {
    if (reg == 0x06 || reg == 0x07) g_tex0[reg - 6] = value;
    else if (reg == 0x1A) g_prmodecont = value, g_cont_seen = true;
    else if (reg == 0x1B) g_prmode = value, g_attributes = true;
    else if (reg == 0x50) g_bitblt = value;
    else if (reg == 0x52) g_trxreg = value;
    else if (reg == 0x53) {
        g_bytes = 0;
        if (!(value & 3u)) begin();
    }
}

std::uint64_t at(std::uint32_t block) {
    const auto it = g_small.find(block);
    return it == g_small.end() ? 0 : it->second;
}

}

void turn(bool on) {
    if (on && !g_on.load(std::memory_order_relaxed)) g_restart.store(true, std::memory_order_relaxed);
    g_on.store(on, std::memory_order_release);
}

void packet(int path, const std::uint8_t *p, std::uint32_t qwc) {
    if (g_restart.load(std::memory_order_relaxed)) {  // just switched on: uploads and textures from before are stale
        g_restart.store(false, std::memory_order_relaxed);
        g_small.clear();
        g_bytes = 0;
        g_cont_seen = g_attributes = false;
        for (Path &q : g_path) q = {};
    }
    Path &s = g_path[path & 3];
    for (std::uint32_t i = 0; i < qwc;) {
        const std::uint8_t *at = p + static_cast<std::size_t>(i) * 16;
        if (!s.active) {
            std::uint64_t tag;
            std::memcpy(&tag, at, 8), std::memcpy(&s.regs, at + 8, 8);
            const std::uint32_t nloop = static_cast<std::uint32_t>(tag) & 0x7FFFu;
            s.flg = static_cast<std::uint32_t>(tag >> 58) & 3u;
            s.nreg = static_cast<std::uint32_t>(tag >> 60) & 0xFu;
            if (!s.nreg) s.nreg = 16;
            s.left = s.flg == 0 ? std::uint64_t{nloop} * s.nreg : s.flg == 1 ? (std::uint64_t{nloop} * s.nreg + 1) / 2 : nloop;
            s.index = 0;
            s.registers = false;
            if (s.flg == 0)
                for (std::uint32_t r = 0; r < s.nreg; ++r) {
                    const std::uint32_t reg = static_cast<std::uint32_t>(s.regs >> (r * 4)) & 0xFu;
                    s.registers = s.registers || reg == 0xE || reg == 6 || reg == 7;
                }
            s.active = s.left != 0;
            ++i;
            continue;
        }
        const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::uint64_t>(s.left, qwc - i));
        if (s.flg >= 2) {
            data(at, std::uint64_t{n} * 16);
        } else if (s.registers) {
            for (std::uint32_t k = 0; k < n; ++k) {
                const std::uint32_t reg = static_cast<std::uint32_t>(s.regs >> ((s.index + k) % s.nreg * 4)) & 0xFu;
                std::uint64_t value;
                std::memcpy(&value, at + std::size_t{k} * 16, 8);
                if (reg == 0xE) write(at[std::size_t{k} * 16 + 8] & 0x7Fu, value);
                else if (reg == 6 || reg == 7) write(reg, value);
            }
        }
        s.index += n, s.left -= n, i += n;
        if (!s.left) s.active = false;
    }
}

Bound bound(int context) {
    if (!on() || g_restart.load(std::memory_order_relaxed)) return {};
    const std::uint64_t t = g_tex0[context & 1];
    return {t, at(static_cast<std::uint32_t>(t) & 0x3FFFu), at(static_cast<std::uint32_t>(t >> 37) & 0x3FFFu)};
}

Attributes attributes() {
    if (!on() || g_restart.load(std::memory_order_relaxed) || !g_cont_seen || !g_attributes) return {};
    return {true, static_cast<std::uint32_t>(g_prmodecont) & 1u, static_cast<std::uint32_t>(g_prmode) & 0x7FFu};
}

}
