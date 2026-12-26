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

#include "ps2/vu1_native.hpp"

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
    ps2::vu1native::kick(c, out);
    return true;
}

bool run_icon(Call &c) { return run(c, kIcon); }
bool run_icon_nost(Call &c) { return run(c, kIconNoST); }

const ps2::vu1native::Register g_icon({"icon", "SLUS-20686", 0x1580, 114 * 8, 0xBBD037AA2AE01962ull, run_icon, false, (1u << 1) | (1u << 2) | (0xFu << 13),
                                      "vf3.zw vf4.zw vf5.zw vf6.zw vf7.zw vf8.zw vf9.zw vf10.zw"});
const ps2::vu1native::Register g_icon_nost({"iconnost", "SLUS-20686", 0x1580, 102 * 8, 0xB7652C58A9B631B9ull, run_icon_nost, false, (1u << 1) | (1u << 2) | (0xFu << 9),
                                           "vf3.zw vf4.zw vf5.zw vf6.zw"});

}
