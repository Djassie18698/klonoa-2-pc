#pragma once
// What the native VU1 modules of Splashdown: Rides Gone Wild share: the vector unit's arithmetic on eight vertices at once (AVX2).
//
// The unit has no infinities, NaNs or denormals and cuts every result toward zero. With MXCSR as VuFloat sets it the processor does the
// same, as long as no operand has an exponent of 255: numbers from memory go through clamp() first, results never have one.
// The float code must stand in a function of its own that is not inlined into the one that holds the VuFloat (the compiler does not
// know that the arithmetic depends on it and may move it out).

#include "ps2/vu1_native.hpp"
#include "ps2/vu_ops.hpp"

#include <cstdint>
#include <cstring>
#include <immintrin.h>

namespace sd2vu {

using ps2::Vu0Regs;
using ps2::vu1native::Call;
using ps2::vu1native::kQwords;
using ps2::vu1native::qword;

// denormals are zero, rounding toward zero, flush to zero
struct VuFloat {
    unsigned old;
    VuFloat() : old(_mm_getcsr()) { _mm_setcsr(old | 0x0040u | 0x6000u | 0x8000u); }
    ~VuFloat() { _mm_setcsr(old); }
    VuFloat(const VuFloat &) = delete;
    VuFloat &operator=(const VuFloat &) = delete;
};

using F8 = __m256;
using I8 = __m256i;

inline std::uint32_t load_u32(const std::uint8_t *p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
inline void store_u32(std::uint8_t *p, std::uint32_t v) { std::memcpy(p, &v, 4); }
inline float as_float(std::uint32_t v) { return __builtin_bit_cast(float, v); }
inline std::uint32_t as_bits(float v) { return __builtin_bit_cast(std::uint32_t, v); }

// A register or memory value as an operand: an exponent of 255 is the largest number of that sign.
inline I8 clamp(I8 x) { return _mm256_min_epi32(_mm256_min_epu32(x, _mm256_set1_epi32(static_cast<int>(0xFF7FFFFFu))), _mm256_set1_epi32(0x7F7FFFFF)); }
inline F8 clamp(F8 x) { return _mm256_castsi256_ps(clamp(_mm256_castps_si256(x))); }
inline F8 splat(std::uint32_t bits) { return clamp(_mm256_castsi256_ps(_mm256_set1_epi32(static_cast<int>(bits)))); }
inline F8 splat(float v) { return _mm256_set1_ps(v); }

inline F8 mul(F8 a, F8 b) { return _mm256_mul_ps(a, b); }
inline F8 add(F8 a, F8 b) { return _mm256_add_ps(a, b); }
inline F8 sub(F8 a, F8 b) { return _mm256_sub_ps(a, b); }
inline F8 to_float(I8 v) { return _mm256_cvtepi32_ps(v); }
// FTOI4, FTOI0: what does not fit becomes the largest or smallest integer
inline I8 to_int(F8 v, float scale) {
    const F8 f = mul(v, splat(scale));
    return _mm256_xor_si256(_mm256_cvttps_epi32(f), _mm256_castps_si256(_mm256_cmp_ps(f, splat(2147483648.0f), _CMP_GE_OQ)));
}

// Eight quadwords as four rows of eight.
inline void columns4(const std::uint8_t *p, I8 &x, I8 &y, I8 &z, I8 &w) {
    const auto pair = [&](unsigned i) { return _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i * 16))), _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + (i + 4) * 16)), 1); };
    const I8 a = pair(0), b = pair(1), c = pair(2), d = pair(3);
    const I8 ab = _mm256_unpacklo_epi32(a, b), cd = _mm256_unpacklo_epi32(c, d), ab2 = _mm256_unpackhi_epi32(a, b), cd2 = _mm256_unpackhi_epi32(c, d);
    x = _mm256_unpacklo_epi64(ab, cd), y = _mm256_unpackhi_epi64(ab, cd), z = _mm256_unpacklo_epi64(ab2, cd2), w = _mm256_unpackhi_epi64(ab2, cd2);
}

// 1 / x: the divider gives the largest number for a divisor of zero.
inline F8 reciprocal(F8 x) { return clamp(_mm256_div_ps(_mm256_set1_ps(1.0f), x)); }

// The last digit of the EFU's square root (ps2/vu_ops.hpp, efu_last_digit<true>) for sixteen numbers: a bit is set where it is not 0.
// Every step waits for the one before; two sets of eight side by side take the time of one.
inline __attribute__((noinline)) std::uint32_t root_last_digit(const std::uint32_t *dividends) {
    const auto k = [](std::uint32_t v) { return _mm256_set1_epi32(static_cast<int>(v)); };
    const I8 k22 = k(~0u << 22), k23 = k(~0u << 23), k24 = k(~0u << 24), one1 = k(1u), below_up = k((1u << 23) - 1u), up1 = k(1u << 23), zero = _mm256_setzero_si256();
    struct Set {
        I8 x, y, twice, t, before, digit;
    } sets[2];
    for (unsigned i = 0; i < 2; ++i) sets[i] = {_mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const I8 *>(dividends + i * 8)), one1), zero, k(1u << 25), k(~(1u << 24)), zero, zero};
    const auto step = [&](Set &s, std::uint32_t bit) __attribute__((always_inline)) {
        const I8 up = _mm256_add_epi32(_mm256_add_epi32(_mm256_and_si256(s.x, k22), _mm256_and_si256(s.y, k23)), _mm256_and_si256(s.t, k22));
        const I8 down = _mm256_add_epi32(_mm256_add_epi32(_mm256_and_si256(s.x, k23), _mm256_and_si256(s.y, k24)), _mm256_and_si256(s.t, k23));
        const I8 none = _mm256_cmpeq_epi32(s.t, zero);
        const I8 high = _mm256_blendv_epi8(up, down, none), low = _mm256_blendv_epi8(down, _mm256_sub_epi32(s.before, up1), none);
        const I8 one = _mm256_cmpgt_epi32(high, below_up), minus = _mm256_cmpgt_epi32(k24, low);
        s.digit = _mm256_or_si256(one, minus);
        const I8 b = k(bit), two = k(2 * bit);
        const I8 sum = _mm256_xor_si256(s.x, _mm256_or_si256(s.t, one1));
        const I8 xt = _mm256_and_si256(s.x, s.t), carry = _mm256_add_epi32(s.y, _mm256_add_epi32(xt, xt));
        const I8 add = _mm256_sub_epi32(s.twice, b), subtract = _mm256_xor_si256(_mm256_or_si256(s.twice, b), _mm256_set1_epi32(-1));
        s.before = up;
        s.x = _mm256_or_si256(_mm256_slli_epi32(_mm256_xor_si256(sum, carry), 1), one1);
        s.y = _mm256_slli_epi32(_mm256_and_si256(sum, carry), 2);
        s.t = _mm256_blendv_epi8(_mm256_and_si256(minus, add), subtract, one);
        // twice + 2 * bit for the digit 1, - 2 * bit for -1
        s.twice = _mm256_add_epi32(s.twice, _mm256_blendv_epi8(_mm256_and_si256(minus, _mm256_sub_epi32(zero, two)), two, one));
    };
    for (std::uint32_t bit = 1u << 23; bit; bit >>= 1) step(sets[0], bit), step(sets[1], bit);
    return static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(sets[0].digit))) | static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(sets[1].digit))) << 8;
}

// Bit 15 of the EFU's product of each significand with itself (ps2/vu_ops.hpp, efu_product_bit): all ones where it is set.
inline I8 square_bit(I8 a) {
    const I8 digits = _mm256_setr_epi32(0, 1, 1, 2, -2, -1, -1, 0), b2 = _mm256_slli_epi32(a, 1);
    I8 row[8], correction[8];
    const auto digit = [&]<unsigned i>() __attribute__((always_inline)) {
        const I8 d = _mm256_permutevar8x32_epi32(digits, _mm256_srli_epi32(b2, 2 * i)), negative = _mm256_srai_epi32(d, 31);  // the low three bits choose
        row[i] = _mm256_slli_epi32(_mm256_add_epi32(_mm256_mullo_epi32(a, d), negative), 2 * i);
        correction[i] = _mm256_slli_epi32(_mm256_srli_epi32(negative, 31), 2 * i);
    };
    digit.template operator()<0>(), digit.template operator()<1>(), digit.template operator()<2>(), digit.template operator()<3>();
    digit.template operator()<4>(), digit.template operator()<5>(), digit.template operator()<6>(), digit.template operator()<7>();
    struct Partial {
        I8 sum, carry;
        Partial add(I8 r) const {
            const I8 x = _mm256_xor_si256(sum, carry);
            return {_mm256_xor_si256(x, r), _mm256_slli_epi32(_mm256_or_si256(_mm256_and_si256(sum, carry), _mm256_and_si256(r, x)), 1)};
        }
    };
    const auto k = [](std::uint32_t v) { return _mm256_set1_epi32(static_cast<int>(v)); };
    const Partial low = Partial{row[1], row[2]}.add(row[3]).add(row[0]);
    Partial high = Partial{_mm256_and_si256(row[4], k(~0x7FFu)), _mm256_and_si256(row[5], k(~0xFFFu))}.add(row[6]);
    high.carry = _mm256_or_si256(high.carry, _mm256_or_si256(correction[6], _mm256_and_si256(row[5], k(0x800u))));
    const I8 last = _mm256_or_si256(row[7], _mm256_add_epi32(_mm256_and_si256(row[5], k(0x400u)), correction[5]));
    const Partial product = high.add(last).add(low.carry).add(low.sum);
    return _mm256_srai_epi32(_mm256_slli_epi32(_mm256_xor_si256(product.sum, _mm256_add_epi32(product.carry, correction[7])), 16), 31);
}

// ELENG: sqrt(x*x + y*y + z*z) as the EFU makes it, for `count` vectors (a multiple of 8; up to 112). It is what efu_squares_long and
// efu_root do, in double precision: a double holds a product whole, and its sum of two cut numbers is right down to the cut. Where a
// product may have lost a carry (efu_mul) the bit is worked out and taken off. The roots whose last digit is not settled by the
// remainder are gathered and worked out sixteen at a time. Sums near the ends of the range go through the functions themselves.
inline void lengths(const F8 *x, const F8 *y, const F8 *z, F8 *out, unsigned count) {
    alignas(32) std::uint32_t open[112 + 16];
    alignas(32) std::uint8_t open_at[112 + 16];
    unsigned opened = 0;
    float *const o = reinterpret_cast<float *>(out);
    const __m256d cut_mask = _mm256_castsi256_pd(_mm256_set1_epi64x(static_cast<long long>(~0ull << 29)));
    for (unsigned at = 0; at < count; at += 8) {
        struct Two {
            __m256d half[2];
        };
        const auto square = [&](F8 v) __attribute__((always_inline)) {
            Two s;
            const __m256d d[2] = {_mm256_cvtps_pd(_mm256_castps256_ps128(v)), _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1))};
            for (unsigned i = 0; i < 2; ++i) s.half[i] = _mm256_mul_pd(d[i], d[i]);
            const I8 a = _mm256_or_si256(_mm256_and_si256(_mm256_castps_si256(v), _mm256_set1_epi32(0x7FFFFF)), _mm256_set1_epi32(0x800000)), zero = _mm256_setzero_si256();
            const I8 near = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_mullo_epi32(a, a), _mm256_set1_epi32(0x7F8000)), zero);
            const I8 may = _mm256_andnot_si256(_mm256_cmpeq_epi32(_mm256_and_si256(a, _mm256_set1_epi32(0xFFFF)), zero), near);
            if (!_mm256_testz_si256(may, may)) {
                const I8 lost = _mm256_and_si256(may, square_bit(a));
                const __m256d power = _mm256_castsi256_pd(_mm256_set1_epi64x(0x7FF0000000000000ll)), unit = _mm256_set1_pd(0x1p-31);  // bit 15 of the product
                const __m256i wide[2] = {_mm256_cvtepi32_epi64(_mm256_castsi256_si128(lost)), _mm256_cvtepi32_epi64(_mm256_extracti128_si256(lost, 1))};
                for (unsigned i = 0; i < 2; ++i) {
                    const __m256d p = _mm256_and_pd(d[i], power);
                    s.half[i] = _mm256_sub_pd(s.half[i], _mm256_and_pd(_mm256_castsi256_pd(wide[i]), _mm256_mul_pd(_mm256_mul_pd(p, p), unit)));
                }
            }
            for (unsigned i = 0; i < 2; ++i) s.half[i] = _mm256_and_pd(s.half[i], cut_mask);
            return s;
        };
        const Two sx = square(x[at / 8]), sy = square(y[at / 8]), sz = square(z[at / 8]);
        for (unsigned h = 0; h < 2; ++h) {
            const unsigned base = at + h * 4;
            const __m256d sum = _mm256_and_pd(_mm256_add_pd(_mm256_and_pd(_mm256_add_pd(sx.half[h], sy.half[h]), cut_mask), sz.half[h]), cut_mask);
            const __m256i bits = _mm256_castpd_si256(sum), e = _mm256_srli_epi64(bits, 52);
            const __m256i in_range = _mm256_and_si256(_mm256_cmpgt_epi64(e, _mm256_set1_epi64x(1023 - 90 - 1)), _mm256_cmpgt_epi64(_mm256_set1_epi64x(1023 + 127), e));
            const int slow = _mm256_movemask_pd(_mm256_castsi256_pd(in_range)) ^ 15;
            // e as a float's exponent is e - 896: the same parity. n = mantissa << (2 - odd): the root of n << 22 has 24 digits.
            const __m256i even = _mm256_andnot_si256(e, _mm256_set1_epi64x(1));
            const __m256i exponent = _mm256_slli_epi64(_mm256_add_epi64(_mm256_set1_epi64x(1023 + 46), even), 52);
            const __m256d n = _mm256_castsi256_pd(_mm256_or_si256(_mm256_and_si256(bits, _mm256_set1_epi64x(0xFFFFFFFFFFFFFll)), exponent));
            const __m256d exact = _mm256_round_pd(_mm256_sqrt_pd(n), _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
            const __m256d next = _mm256_add_pd(exact, _mm256_set1_pd(1.0));
            const int unsettled = _mm256_movemask_pd(_mm256_cmp_pd(_mm256_sub_pd(_mm256_mul_pd(next, next), n), _mm256_set1_pd(8388608.0), _CMP_LE_OQ)) & ~slow;
            // exponent (e - 896 + 127) >> 1, with the root's 24th bit added into it
            const __m256i re = _mm256_sub_epi64(_mm256_srli_epi64(_mm256_sub_epi64(e, _mm256_set1_epi64x(896 - 127)), 1), _mm256_set1_epi64x(1));
            const __m256i narrow = _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7);
            const __m128i re32 = _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(re, narrow));
            _mm_storeu_ps(o + base, _mm_castsi128_ps(_mm_add_epi32(_mm256_cvttpd_epi32(exact), _mm_slli_epi32(re32, 23))));
            // the numbers n of the open ones: written for all four, counted for those that are open
            const __m128i mantissa = _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(_mm256_or_si256(_mm256_and_si256(_mm256_srli_epi64(bits, 29), _mm256_set1_epi64x(0x7FFFFF)), _mm256_set1_epi64x(0x800000)), narrow));
            const __m128i shift = _mm_add_epi32(_mm256_castsi256_si128(_mm256_permutevar8x32_epi32(even, narrow)), _mm_set1_epi32(1));
            alignas(16) std::uint32_t all[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(all), _mm_sllv_epi32(mantissa, shift));
            for (unsigned i = 0; i < 4; ++i) {
                open[opened] = all[i], open_at[opened] = static_cast<std::uint8_t>(base + i);
                opened += static_cast<unsigned>(unsettled) >> i & 1u;
            }
            for (int m = slow; m; m &= m - 1) {
                const unsigned i = base + static_cast<unsigned>(__builtin_ctz(static_cast<unsigned>(m)));
                ps2::Reg128 v{};
                std::memcpy(&v.w[0], reinterpret_cast<const float *>(x) + i, 4);
                std::memcpy(&v.w[1], reinterpret_cast<const float *>(y) + i, 4);
                std::memcpy(&v.w[2], reinterpret_cast<const float *>(z) + i, 4);
                const std::uint32_t r = ps2::vuops::efu_root(ps2::vuops::efu_squares(v));
                std::memcpy(o + i, &r, 4);
            }
        }
    }
    for (unsigned at = 0; at < opened; at += 16) {
        for (unsigned i = opened; i < at + 16; ++i) open[i] = 0x2000000u;
        const std::uint32_t not_zero = root_last_digit(open + at);
        for (unsigned i = at; i < opened && i < at + 16; ++i) {
            std::uint32_t r;
            std::memcpy(&r, o + open_at[i], 4);
            r += ~not_zero >> (i - at) & 1u;
            std::memcpy(o + open_at[i], &r, 4);
        }
    }
    // a length is an operand from here on
    for (unsigned at = 0; at < count / 8; ++at) out[at] = clamp(out[at]);
}

// Eight quadwords as three rows of eight (x, y, z).
inline void columns3(const std::uint8_t *p, I8 &x, I8 &y, I8 &z) {
    const auto pair = [&](unsigned i) { return _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i * 16))), _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + (i + 4) * 16)), 1); };
    const I8 a = pair(0), b = pair(1), c = pair(2), d = pair(3);
    const I8 ab = _mm256_unpacklo_epi32(a, b), cd = _mm256_unpacklo_epi32(c, d), ab2 = _mm256_unpackhi_epi32(a, b), cd2 = _mm256_unpackhi_epi32(c, d);
    x = _mm256_unpacklo_epi64(ab, cd), y = _mm256_unpackhi_epi64(ab, cd), z = _mm256_unpacklo_epi64(ab2, cd2);
}
// And back: four rows of eight as eight quadwords.
inline void quadwords(F8 x, F8 y, F8 z, F8 w, __m128 (&out)[8]) {
    const F8 a = _mm256_unpacklo_ps(x, y), b = _mm256_unpackhi_ps(x, y), c = _mm256_unpacklo_ps(z, w), d = _mm256_unpackhi_ps(z, w);
    const F8 q[4] = {_mm256_shuffle_ps(a, c, 0x44), _mm256_shuffle_ps(a, c, 0xEE), _mm256_shuffle_ps(b, d, 0x44), _mm256_shuffle_ps(b, d, 0xEE)};
    for (unsigned i = 0; i < 4; ++i) out[i] = _mm256_castps256_ps128(q[i]), out[i + 4] = _mm256_extractf128_ps(q[i], 1);
}
// SQ.xyz: the fourth lane in memory stays
inline void store_xyz(std::uint8_t *p, __m128 v) {
    float *const f = reinterpret_cast<float *>(p);
    _mm_storeu_ps(f, _mm_blend_ps(v, _mm_loadu_ps(f), 8));
}

// The clipper (vu1_clipper.cpp) for a strip module that has a triangle to cut: it reads qwords 74 to 79 as the program's own caller
// leaves them and the triangle's three packet entries, and kicks what is left. VuFloat must hold. Where the program's caller keeps its registers during the
// call (kSaveArea up to kSaveEnd) nothing is written: only the clipper itself reads them back.
void clip_triangle(Call &c);
constexpr std::uint32_t kSaveArea = 80, kSaveEnd = 99;

// One quadword at a time.
using V = __m128;

inline V clamp4(__m128i x) { return _mm_castsi128_ps(_mm_min_epi32(_mm_min_epu32(x, _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu))), _mm_set1_epi32(0x7F7FFFFF))); }
inline __m128i raw(const std::uint8_t *p) { return _mm_loadu_si128(reinterpret_cast<const __m128i *>(p)); }
inline void put(std::uint8_t *p, __m128i v) { _mm_storeu_si128(reinterpret_cast<__m128i *>(p), v); }
inline void put(std::uint8_t *p, V v) { put(p, _mm_castps_si128(v)); }
inline V www(V v) { return _mm_shuffle_ps(v, v, 0xFF); }

// FTOI: what does not fit becomes the largest integer of that sign (the processor gives 0x80000000 for both).
inline __m128i to_int(V v) { return _mm_xor_si128(_mm_cvttps_epi32(v), _mm_castps_si128(_mm_cmpge_ps(v, _mm_set1_ps(2147483648.0f)))); }

inline float divide(float a, float b) {
    if ((as_bits(b) & 0x7F800000u) == 0) return as_float(((as_bits(a) ^ as_bits(b)) & 0x80000000u) | 0x7F7FFFFFu);
    const float q = a / b;
    return (as_bits(q) & 0x7F800000u) == 0x7F800000u ? as_float((as_bits(q) & 0x80000000u) | 0x7F7FFFFFu) : q;
}

// CLIPw: six more bits in the flag, +x -x +y -y +z -z from bit 0.
inline std::uint32_t outside(V v) {
    const V w = _mm_andnot_ps(_mm_set1_ps(-0.0f), www(v));
    const unsigned more = static_cast<unsigned>(_mm_movemask_ps(_mm_cmpgt_ps(v, w))), less = static_cast<unsigned>(_mm_movemask_ps(_mm_cmplt_ps(v, _mm_sub_ps(_mm_setzero_ps(), w))));
    const auto spread = [](unsigned m) { return (m & 1u) | (m & 2u) << 1 | (m & 4u) << 2; };
    return spread(more) | spread(less) << 1;
}

}
