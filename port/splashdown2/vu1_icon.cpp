// Splashdown: Rides Gone Wild (SLUS-20686): the two 2D modules of the engine, Vu1Icon and Vu1IconNoST, as native code
// (ps2/vu1_native.hpp). They draw every menu and the HUD: screen-space triangles, and quads given by two corners.
//
// What the modules do (from their code, 114 and 102 instructions at 0x1580 of VU1's micro memory):
//   MSCAL 0x1580   header at TOP: the colour (one RGBAQ for the whole object) and a 4x4 matrix (rows as columns: out = m0*x + m1*y +
//                  m2*z + m3); the registers that hold constant z and w parts are set up.
//   first MSCNT    the GIF tag for the batches at TOP (its NLOOP is filled in per batch).
//   every MSCNT    a batch at TOP: quadword 0 = (count, list kind); kind 0: `count` corners, two per quad, each corner a position
//                  (12.4 fixed, as two 16-bit numbers) and with Vu1Icon a texture coordinate (4.12 fixed); else `count` triangle
//                  vertices of the same form. Output at TOP+215: the tag, then per vertex [STQ,] RGBAQ, XYZF2; six vertices per quad
//                  in the order (ax,by) a b a (bx,ay) b. XGKICK.
// The numbers are computed as the vector unit computes them (single precision, rounding toward zero, operands with an exponent of 255
// cut to the largest number), so the packet is the program's packet bit for bit; `PS2_VU1_NATIVE=icon=verify` checks that.
//
// Switch names: `icon` (Vu1Icon) and `iconnost` (Vu1IconNoST).
//
// Button prompts: with an Xbox pad (ps2/buttons.hpp) the game's PlayStation symbols are replaced here, where they are drawn. A symbol of
// the menus is a Flash shape, always the same few batches, known by the hash of their vertices (kShapes); the symbols of the stunt lessons
// (L1 L2 R1 R2) and of the memory card screens are 32x32 textures, known by the hash of their palette (kTextures). In the symbol's place
// goes a shape of our own (button_glyphs.hpp) under the game's own matrix, depth and fading. The module still computes its packet and
// leaves memory and registers as the program does; only what is sent to the GS differs, so states and the game's logic are the same.

#include "button_glyphs.hpp"

#include "ps2/buttons.hpp"
#include "ps2/texture_watch.hpp"
#include "ps2/video.hpp"
#include "ps2/vu1_native.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

namespace {

using ps2::Vu0Regs;
using ps2::vu1native::Call;
using ps2::vu1native::kQwords;
using ps2::vu1native::qword;

// MXCSR as a program's body has it: denormals are zero, rounding toward zero, flush to zero.
struct VuFloat {
    unsigned old;
    VuFloat() : old(_mm_getcsr()) { _mm_setcsr(old | 0x0040u | 0x6000u | 0x8000u); }
    ~VuFloat() { _mm_setcsr(old); }
};

// A register as an operand: an exponent of 255 is the largest number of that sign.
inline std::uint32_t operand(std::uint32_t x) { return (x & 0x7F800000u) == 0x7F800000u ? (x & 0x80000000u) | 0x7F7FFFFFu : x; }
inline __m128 operand(const ps2::Reg128 &r) {
    return _mm_castsi128_ps(_mm_setr_epi32(static_cast<int>(operand(r.w[0])), static_cast<int>(operand(r.w[1])), static_cast<int>(operand(r.w[2])), static_cast<int>(operand(r.w[3]))));
}
inline __m128 splat(std::uint32_t bits) { return _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(operand(bits)))); }
// The compiler must not fold or reorder the float operations (it would round to nearest): values pass through this.
inline __m128 opaque(__m128 x) {
    __asm__("" : "+x"(x));
    return x;
}
// ITOF4, ITOF12 of one lane
inline std::uint32_t itof(std::uint32_t integer, float scale) {
    const __m128 f = _mm_mul_ss(_mm_cvtsi32_ss(_mm_setzero_ps(), static_cast<std::int32_t>(integer)), _mm_set_ss(scale));
    return static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(opaque(f))));
}

struct Matrix {
    __m128 m0, m1, m2, m3, one;
};

// MULAx, MADDAy, MADDAz, MADDw, then FTOI4.xyz: the XYZF2 quadword (w stays the float).
inline void position(const Matrix &m, std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint8_t *out) {
    __m128 acc = opaque(_mm_mul_ps(m.m0, splat(x)));
    acc = opaque(_mm_add_ps(acc, opaque(_mm_mul_ps(m.m1, splat(y)))));
    acc = opaque(_mm_add_ps(acc, opaque(_mm_mul_ps(m.m2, splat(z)))));
    const __m128 sum = opaque(_mm_add_ps(acc, opaque(_mm_mul_ps(m.m3, m.one))));
    std::uint32_t raw[4];
    _mm_storeu_ps(reinterpret_cast<float *>(raw), sum);
    const __m128 clean = _mm_castsi128_ps(_mm_setr_epi32(static_cast<int>(operand(raw[0])), static_cast<int>(operand(raw[1])), static_cast<int>(operand(raw[2])), 0));
    const __m128 f = _mm_mul_ps(clean, _mm_set1_ps(16.0f));
    const __m128i t = _mm_xor_si128(_mm_cvttps_epi32(f), _mm_castps_si128(_mm_cmpge_ps(f, _mm_set1_ps(2147483648.0f))));
    std::uint32_t fixed[4];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(fixed), t);
    fixed[3] = raw[3];
    std::memcpy(out, fixed, 16);
}

inline std::uint32_t word(Call &c, std::uint32_t q, unsigned lane) {
    std::uint32_t v;
    std::memcpy(&v, qword(c, q) + lane * 4, 4);
    return v;
}

// ---- button prompts ----

struct Colour {
    std::uint32_t r, g, b;
};
constexpr Colour kGreen{58, 134, 48}, kRed{186, 48, 42}, kBlue{40, 96, 178}, kYellow{205, 150, 12}, kLetter{235, 235, 235}, kCapGrey{82, 82, 82}, kCapYellow{184, 173, 22},
    kCapLetter{205, 205, 205};

enum class Look { Nothing, Disc, Cap, Letter };  // Nothing: a further part of a symbol whose first part is already replaced
struct Glyph {
    Look look = Look::Nothing;
    char first = 0, second = 0;
    float x = 0, y = 0, size = 0;  // centre and half height, in the object's units (one line of the picture under a plain matrix)
    Colour back{};
};

// The parts of the symbols: `lines` 1 is the outline the game draws over a filled part to smooth it. Hashes: FNV-1a over the
// batch's 12.4 numbers. The same shapes are in all the .fsh files (menus, pause, results, dialogs, memory card screens).
struct ShapePart {
    std::uint8_t lines, count;
    std::uint64_t hash;
    Glyph glyph;
};
constexpr Glyph kA{Look::Disc, 'A', 0, 0.05f, 0.05f, 9.4f, kGreen}, kB{Look::Disc, 'B', 0, 0.0f, 0.0f, 9.4f, kRed}, kX{Look::Disc, 'X', 0, 0.0f, 0.0f, 9.4f, kBlue},
    kY{Look::Disc, 'Y', 0, 0.0f, 0.0f, 9.4f, kYellow};
constexpr ShapePart kShapes[] = {
    // cross
    {0, 62, 0x9B39ABC2B59E3E00ull, kA}, {1, 33, 0xC83CF99B31C1FBAAull, {}},
    // circle
    {0, 88, 0x4A8E86318ED604FEull, kB}, {1, 25, 0x1C76469A25DAFA12ull, {}}, {1, 25, 0xE02B74BFD3DF9BADull, {}},
    // square
    {0, 35, 0x6EFEA05F53EBEEFAull, kX}, {1, 17, 0xCE8266578D074A94ull, {}}, {1, 5, 0xB28684304D599BA0ull, {}},
    // triangle, in two versions that differ in the last digits
    {0, 79, 0x8FFA6CCD87573FE4ull, kY}, {0, 79, 0x79FBA50BFD2A9617ull, kY}, {1, 22, 0x0E73699BDE2381DAull, {}}, {1, 20, 0x268D7E3CB0155ED4ull, {}},
    {1, 20, 0x3DD31085CBF1277Aull, {}},
    // R1: the cap, the R, its hole, the 1
    {0, 28, 0xD13747DFA8F9ADC3ull, {Look::Cap, 'R', 'B', 0.0f, 0.0f, 9.7f, kCapGrey}}, {1, 17, 0xB7CBCEF62ED64640ull, {}}, {0, 62, 0x948AF0307E76C6ECull, {}},
    {1, 21, 0x3118CB8D2EAFA18Full, {}}, {1, 10, 0xDD74E0CEEF3F22CBull, {}}, {0, 32, 0xD1DB576986471544ull, {}}, {1, 17, 0x3293FD6FD88B7670ull, {}},
    // the buttons on the picture of the controller (options): a letter in the drawing's own colour, no disc
    {0, 61, 0xAB65098DD7732FFFull, {Look::Letter, 'A', 0, 0.65f, 10.3f, 5.6f, {}}}, {1, 33, 0xFEAD7848FB730A58ull, {}},
    {0, 44, 0x68FA5DFE05CB87C0ull, {Look::Letter, 'B', 0, 25.4f, -14.4f, 5.6f, {}}}, {1, 25, 0xA65699A65C6DB01Dull, {}}, {0, 44, 0x580E06BE7FB8833Dull, {}},
    {1, 25, 0x753FDA502545EA7Eull, {}},
    {0, 28, 0x1C72938D2F8912EEull, {Look::Letter, 'X', 0, -24.1f, -14.4f, 5.6f, {}}}, {1, 17, 0xA9ABEE17E7CD2C5Cull, {}}, {0, 4, 0x59B4AD591DC6E5B3ull, {}},
    {1, 5, 0xD3A0672C51C21D2Bull, {}},
    {0, 35, 0x52E1A27859DF5DBAull, {Look::Letter, 'Y', 0, 0.65f, -39.2f, 5.6f, {}}}, {1, 20, 0x57C01CE6A0BC8B2Full, {}}, {0, 3, 0xDAA84E1666EA6F0Eull, {}},
    {1, 4, 0x67CE9CC8C5B56B75ull, {}},
};

// The symbols that are textures. The two shades of a memory card symbol (chosen, not chosen) keep their difference.
struct TexturePart {
    std::uint64_t palette;
    char first, second;
    Colour back;
};
constexpr Colour dim(Colour c) { return {c.r * 5 / 8, c.g * 5 / 8, c.b * 5 / 8}; }
constexpr TexturePart kTextures[] = {
    {0x710AA0125E18FA8Full, 'L', 'B', kCapGrey},   {0x421E7E6A6CE59B75ull, 'L', 'B', kCapYellow}, {0x070B8C37519039C7ull, 'L', 'T', kCapGrey},
    {0x6E7C767E1371851Dull, 'L', 'T', kCapYellow}, {0x223D732FEF90725Bull, 'R', 'B', kCapGrey},   {0x488987FA79AB6E21ull, 'R', 'B', kCapYellow},
    {0x4D784EA5517080B8ull, 'R', 'T', kCapGrey},   {0x7F3EBC2EC4762C8Bull, 'R', 'T', kCapYellow}, {0x0F9AA05F74A69F13ull, 'B', 0, kRed},
    {0xA570B18E8D21750Dull, 'B', 0, dim(kRed)},    {0x10B03234752F5F12ull, 'Y', 0, kYellow},      {0x2FEA67AEF2582D0Aull, 'Y', 0, dim(kYellow)},
    {0xFF422F0626E185B0ull, 'A', 0, kGreen},       {0x41447EC8D55572E2ull, 'A', 0, dim(kGreen)},
};

// Which glyph stands for the batch at TOP; false: the batch is not part of a button symbol.
bool find_glyph(Call &c, bool textured, std::uint32_t count, std::uint32_t kind, Glyph &glyph) {
    if (textured) {
        if (kind || count != 2) return false;
        const std::int32_t ax = static_cast<std::int32_t>(word(c, c.top + 1, 0)), ay = static_cast<std::int32_t>(word(c, c.top + 1, 1));
        const std::int32_t bx = static_cast<std::int32_t>(word(c, c.top + 3, 0)), by = static_cast<std::int32_t>(word(c, c.top + 3, 1));
        const std::uint64_t palette = ps2::texwatch::bound(static_cast<int>(ps2::texwatch::attributes().prmode >> 9 & 1u)).clut;
        for (const TexturePart &t : kTextures) {
            if (t.palette != palette) continue;
            const float half = static_cast<float>(by > ay ? by - ay : ay - by) / 32.0f;
            glyph = {t.second ? Look::Cap : Look::Disc, t.first, t.second, static_cast<float>(ax + bx) / 32.0f, static_cast<float>(ay + by) / 32.0f, half * 0.69f, t.back};
            return true;
        }
        return false;
    }
    if (kind != 3 && kind != 4) return false;
    std::uint64_t hash = 0;
    for (const ShapePart &p : kShapes) {
        if (p.count != count || p.lines != kind - 3) continue;
        if (!hash) {
            hash = 1469598103934665603ull;
            for (std::uint32_t i = 0; i < count; ++i)
                for (unsigned l = 0; l < 2; ++l) {
                    const std::uint32_t v = word(c, c.top + 1 + i, l);
                    for (unsigned b = 0; b < 32; b += 8) hash = (hash ^ (v >> b & 0xFFu)) * 1099511628211ull;
                }
        }
        if (p.hash == hash) {
            glyph = p.glyph;
            return true;
        }
    }
    return false;
}

// A packet with the glyph, placed by the object's matrix: PRMODECONT on (the engine keeps the drawing attributes in PRMODE, with the
// texture on for Vu1Icon), triangles and smoothed lines without a texture, PRMODECONT as it was.
void send_glyph(Call &c, const Matrix &m, const Glyph &g, bool textured, const ps2::texwatch::Attributes &was) {
    const Vu0Regs &r = c.r;
    alignas(16) static thread_local std::uint8_t packet[1200 * 16];
    std::uint32_t used = 0;
    const auto put = [&](std::uint64_t low, std::uint64_t high) {
        std::memcpy(packet + used * 16, &low, 8), std::memcpy(packet + used * 16 + 8, &high, 8);
        ++used;
    };
    const auto prmodecont = [&](std::uint32_t value, bool last) { put(1u | (last ? 0x8000u : 0u) | std::uint64_t{1} << 60, 0xEu), put(value, 0x1Au); };
    const auto run = [&](std::uint32_t prim, const std::vector<sd2::glyphs::Point> &points, float x, float y, float sx, float sy, Colour colour) {
        // the blending equation's switch, the drawing context and FIX as the material has them
        const std::uint64_t mode = prim | 0x40u | (was.prmode & 0x600u);
        put(points.size() | std::uint64_t{1} << 46 | mode << 47 | std::uint64_t{2} << 60, 0x51u);
        // a textured object's colour multiplies the texture: 128 is the texture as it is
        const auto lane = [&](std::uint32_t v, std::uint32_t by) { return textured ? std::min(255u, v * std::min(by, 255u) / 128u) : v; };
        std::uint32_t rgba[4] = {lane(colour.r, r.vf[2].w[0]), lane(colour.g, r.vf[2].w[1]), lane(colour.b, r.vf[2].w[2]), r.vf[2].w[3]};
        for (const sd2::glyphs::Point &p : points) {
            const float at[2] = {x + p.x * sx, y + p.y * sy};
            std::uint32_t bits[2];
            std::memcpy(bits, at, 8);
            std::memcpy(packet + used * 16, rgba, 16);
            position(m, bits[0], bits[1], r.vf[3].w[2], packet + used * 16 + 16);
            used += 2;
        }
    };
    prmodecont(1, false);
    float size = g.size;
    Colour ink = textured || g.look == Look::Cap ? kCapLetter : kLetter;
    if (g.look == Look::Letter) ink = {r.vf[2].w[0], r.vf[2].w[1], r.vf[2].w[2]};
    if (g.look == Look::Disc || g.look == Look::Cap) {
        const std::vector<sd2::glyphs::Point> outline = g.look == Look::Disc ? sd2::glyphs::disc(size) : sd2::glyphs::cap(size * 1.45f, size, size * 0.25f);
        sd2::glyphs::Triangles area;
        for (std::size_t i = 1; i < outline.size(); ++i) area.push_back({0, 0}), area.push_back(outline[i - 1]), area.push_back(outline[i]);
        run(3, area, g.x, g.y, 1, 1, g.back);
        // smoothed edges, as the game does it; at a higher internal resolution the shape's own edge is the finer one
        if (ps2::video_scale() <= 1) run(2 | 0x80u, outline, g.x, g.y, 1, 1, g.back);
    }
    if (g.second) {
        run(3, sd2::glyphs::letter(g.first), g.x - size * 0.59f, g.y, size * 0.54f, size * 0.56f, ink);
        run(3, sd2::glyphs::letter(g.second), g.x + size * 0.59f, g.y, size * 0.54f, size * 0.56f, ink);
    } else {
        const float half = g.look == Look::Letter ? size : size * 0.60f;
        run(3, sd2::glyphs::letter(g.first), g.x, g.y, half * 0.90f, half, ink);
    }
    prmodecont(was.prmodecont, true);
    ps2::vu1native::send(c, packet, used);
}

// One module: `st` with texture coordinates (Vu1Icon), without (Vu1IconNoST). `m`: the first of the four matrix registers.
// The resume addresses, in the order: tag, batch, after an empty batch, after a quad batch, after a triangle batch.
struct Shape {
    bool st;
    unsigned m;
    std::uint32_t tag, batch, empty, quads, triangles;
};
constexpr Shape kIcon{true, 13, 0x1600, 0x1620, 0x16A0, 0x1860, 0x1900};
constexpr Shape kIconNoST{false, 9, 0x15E0, 0x1600, 0x1680, 0x1808, 0x18A0};

bool run(Call &c, const Shape &s) {
    Vu0Regs &r = c.r;
    if (c.pc == 0x1580) {
        if (c.top + 5 > kQwords) return false;
        std::memcpy(&r.vf[2], qword(c, c.top), 16);
        for (unsigned i = 0; i < 4; ++i) std::memcpy(&r.vf[s.m + i], qword(c, c.top + 1 + i), 16);
        for (unsigned i = 3; i <= 6; ++i) r.vf[i].w[2] = r.vf[0].w[2], r.vf[i].w[3] = r.vf[0].w[3];
        if (s.st) {
            const VuFloat mode;
            const __m128 z = opaque(_mm_add_ss(_mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(operand(r.vf[0].w[2])))), _mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(operand(r.vf[0].w[3]))))));
            r.vf[7].w[2] = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(z)));
            r.vf[7].w[3] = r.vi[0];
            for (unsigned i = 8; i <= 10; ++i) r.vf[i].w[2] = r.vf[7].w[2], r.vf[i].w[3] = r.vf[7].w[3];
        }
        r.vi[1] = static_cast<std::uint16_t>(c.top + 5);
        r.tpc = s.tag;
        return true;
    }
    if (c.pc == s.tag) {
        std::memcpy(&r.vf[1], qword(c, c.top), 16);
        r.vi[1] = static_cast<std::uint16_t>(c.top + 1);
        r.tpc = s.batch;
        return true;
    }
    if (c.pc != s.batch && c.pc != s.empty && c.pc != s.quads && c.pc != s.triangles) return false;
    const std::uint32_t count = word(c, c.top, 0) & 0xFFFFu, kind = word(c, c.top, 1) & 0xFFFFu;
    if (!count) {
        r.tpc = s.empty;
        return true;
    }
    const std::uint32_t per_in = s.st ? 2 : 1, per_out = s.st ? 3 : 2;
    const std::uint32_t out = c.top + 215;
    const std::uint32_t vertices = kind ? count : (count * 3u) & 0xFFFFu;
    // a count the program's loop would not end on, or a batch that does not lie in memory in one piece: the program itself
    if (!kind && (count & 1u || count * 3u > 0xFFFFu)) return false;
    if (c.top + 1 + count * per_in > kQwords || out + 1 + vertices * per_out > kQwords) return false;
    // output over the input (never the case with the game's TOP values)
    if (out < c.top + 1 + count * per_in) return false;

    {
    const VuFloat mode;  // only while the numbers are made: the kick below may draw on this thread, with the caller's rounding
    const Matrix m{operand(r.vf[s.m]), operand(r.vf[s.m + 1]), operand(r.vf[s.m + 2]), operand(r.vf[s.m + 3]), splat(r.vf[0].w[3])};
    std::uint8_t *o = qword(c, out);
    const std::uint32_t tag0 = (r.vf[1].w[0] | vertices) & 0xFFFFu;
    std::memcpy(o, &tag0, 4), std::memcpy(o + 4, &r.vf[1].w[1], 12);
    o += 16;
    const std::uint8_t *in = qword(c, c.top + 1);
    auto vertex = [&](std::uint32_t u, std::uint32_t v, unsigned st_reg, std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        if (s.st) {
            const std::uint32_t stq[4] = {u, v, r.vf[st_reg].w[2], r.vf[st_reg].w[3]};
            std::memcpy(o, stq, 16);
            o += 16;
        }
        std::memcpy(o, &r.vf[2], 16);
        position(m, x, y, z, o + 16);
        o += 32;
    };
    auto lane = [&](std::uint32_t index, unsigned l) {
        std::uint32_t v;
        std::memcpy(&v, in + index * 16 + l * 4, 4);
        return v;
    };
    if (kind) {
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t x = itof(lane(i * per_in, 0), 1.0f / 16.0f), y = itof(lane(i * per_in, 1), 1.0f / 16.0f);
            std::uint32_t u = 0, v = 0;
            if (s.st) u = itof(lane(i * per_in + 1, 0), 1.0f / 4096.0f), v = itof(lane(i * per_in + 1, 1), 1.0f / 4096.0f);
            vertex(u, v, 7, x, y, r.vf[3].w[2]);
        }
        r.tpc = s.triangles;
    } else {
        for (std::uint32_t i = 0; i < count / 2; ++i) {
            const std::uint32_t base = i * 2 * per_in;
            const std::uint32_t ax = itof(lane(base, 0), 1.0f / 16.0f), ay = itof(lane(base, 1), 1.0f / 16.0f);
            const std::uint32_t bx = itof(lane(base + per_in, 0), 1.0f / 16.0f), by = itof(lane(base + per_in, 1), 1.0f / 16.0f);
            std::uint32_t au = 0, av = 0, bu = 0, bv = 0;
            if (s.st) {
                au = itof(lane(base + 1, 0), 1.0f / 4096.0f), av = itof(lane(base + 1, 1), 1.0f / 4096.0f);
                bu = itof(lane(base + 3, 0), 1.0f / 4096.0f), bv = itof(lane(base + 3, 1), 1.0f / 4096.0f);
            }
            // the registers the program keeps the four corners in: vf3 (ax,by) vf4 a vf5 b vf6 (bx,ay); texture: vf7 vf8 vf9 vf10
            const std::uint8_t *first = o + (s.st ? 16 : 0) + 16, *second, *third;
            vertex(au, bv, 7, ax, by, r.vf[3].w[2]);
            second = o + (s.st ? 16 : 0) + 16;
            vertex(au, av, 8, ax, ay, r.vf[4].w[2]);
            third = o + (s.st ? 16 : 0) + 16;
            vertex(bu, bv, 9, bx, by, r.vf[5].w[2]);
            (void)first;
            // a again, (bx,ay), b again: the positions are the ones computed above
            if (s.st) {
                const std::uint32_t stq[4] = {au, av, r.vf[8].w[2], r.vf[8].w[3]};
                std::memcpy(o, stq, 16);
                o += 16;
            }
            std::memcpy(o, &r.vf[2], 16), std::memcpy(o + 16, second, 16);
            o += 32;
            vertex(bu, av, 10, bx, ay, r.vf[6].w[2]);
            if (s.st) {
                const std::uint32_t stq[4] = {bu, bv, r.vf[9].w[2], r.vf[9].w[3]};
                std::memcpy(o, stq, 16);
                o += 16;
            }
            std::memcpy(o, &r.vf[2], 16), std::memcpy(o + 16, third, 16);
            o += 32;
        }
        r.tpc = s.quads;
    }
    }
    const bool xbox = ps2::xbox_prompts() && !ps2::vu1native::comparing();
    if (xbox != ps2::texwatch::on()) ps2::texwatch::turn(xbox);
    if (xbox) [[unlikely]] {
        // until the watch has seen the drawing attributes (the first draws after a switch) the game's symbols stay
        Glyph glyph;
        const ps2::texwatch::Attributes was = ps2::texwatch::attributes();
        if (was.known && find_glyph(c, s.st, count, kind, glyph)) {
            if (glyph.look != Look::Nothing) {
                send_glyph(c, Matrix{operand(r.vf[s.m]), operand(r.vf[s.m + 1]), operand(r.vf[s.m + 2]), operand(r.vf[s.m + 3]), splat(r.vf[0].w[3])}, glyph, s.st, was);
            }
            return true;
        }
    }
    ps2::vu1native::kick(c, out);
    return true;
}

bool run_icon(Call &c) { return run(c, kIcon); }
bool run_icon_nost(Call &c) { return run(c, kIconNoST); }

const ps2::vu1native::Register g_icon({"icon", "SLUS-20686", 0x1580, 114 * 8, 0xBBD037AA2AE01962ull, run_icon, true, (1u << 1) | (1u << 2) | (0xFu << 13),
                                      "vf3.zw vf4.zw vf5.zw vf6.zw vf7.zw vf8.zw vf9.zw vf10.zw"});
const ps2::vu1native::Register g_icon_nost({"iconnost", "SLUS-20686", 0x1580, 102 * 8, 0xB7652C58A9B631B9ull, run_icon_nost, true, (1u << 1) | (1u << 2) | (0xFu << 9),
                                           "vf3.zw vf4.zw vf5.zw vf6.zw"});

}
