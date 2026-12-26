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

// 1 / x: the divider gives the largest number for a divisor of zero.
inline F8 reciprocal(F8 x) { return clamp(_mm256_div_ps(_mm256_set1_ps(1.0f), x)); }

// The last digit of the EFU's square root (ps2/vu_ops.hpp, efu_last_digit<true>) for eight numbers: all ones where it is not 0.
inline __attribute__((noinline)) I8 root_last_digit(I8 dividend) {
    const auto k = [](std::uint32_t v) { return _mm256_set1_epi32(static_cast<int>(v)); };
    const I8 k22 = k(~0u << 22), k23 = k(~0u << 23), k24 = k(~0u << 24), one1 = k(1u), below_up = k((1u << 23) - 1u), up1 = k(1u << 23), down1 = k(~0u << 24), zero = _mm256_setzero_si256();
    I8 x = _mm256_or_si256(dividend, one1), y = zero, twice = k(1u << 25), t = k(~(1u << 24)), before = zero;
    for (std::uint32_t bit = 1u << 23;; bit >>= 1) {
        const I8 x23 = _mm256_and_si256(x, k23), t23 = _mm256_and_si256(t, k23);
        const I8 up = _mm256_add_epi32(_mm256_add_epi32(_mm256_and_si256(x, k22), _mm256_and_si256(y, k23)), _mm256_and_si256(t, k22));
        const I8 down = _mm256_add_epi32(_mm256_add_epi32(x23, _mm256_and_si256(y, k24)), t23);
        const I8 none = _mm256_cmpeq_epi32(t, zero);
        const I8 high = _mm256_blendv_epi8(up, down, none), low = _mm256_blendv_epi8(down, _mm256_sub_epi32(before, up1), none);
        const I8 one = _mm256_cmpgt_epi32(high, below_up), minus = _mm256_cmpgt_epi32(down1, low);
        if (bit == 1) return _mm256_or_si256(one, minus);
        const I8 b = k(bit), two = k(2 * bit);
        const I8 sum = _mm256_xor_si256(x, _mm256_or_si256(t, one1));
        const I8 xt = _mm256_and_si256(x, t), carry = _mm256_add_epi32(y, _mm256_add_epi32(xt, xt));
        const I8 add = _mm256_sub_epi32(twice, b), subtract = _mm256_xor_si256(_mm256_or_si256(twice, b), _mm256_set1_epi32(-1));
        before = up;
        x = _mm256_or_si256(_mm256_slli_epi32(_mm256_xor_si256(sum, carry), 1), one1);
        y = _mm256_slli_epi32(_mm256_and_si256(sum, carry), 2);
        t = _mm256_blendv_epi8(_mm256_and_si256(minus, add), subtract, one);
        const I8 less = _mm256_sub_epi32(twice, two), more = _mm256_add_epi32(twice, two);
        twice = _mm256_blendv_epi8(_mm256_blendv_epi8(twice, less, minus), more, one);
    }
}

// ELENG: sqrt(x*x + y*y + z*z) as the EFU makes it, for `count` vectors (a multiple of 8; up to 64). The vector part does what
// efu_squares and efu_root do in double precision; the roots whose last digit is not settled by the remainder are gathered and worked
// out eight at a time, and the few numbers those functions send a longer way go through them.
inline void lengths(const F8 *x, const F8 *y, const F8 *z, F8 *out, unsigned count) {
    alignas(32) std::uint32_t open[72];
    alignas(32) std::uint8_t open_at[72];
    unsigned opened = 0;
    float *const o = reinterpret_cast<float *>(out);
    const __m256d cut_mask = _mm256_castsi256_pd(_mm256_set1_epi64x(static_cast<long long>(~0ull << 29)));
    const __m256i near_mask = _mm256_set1_epi64x(0x0FE00000), low16 = _mm256_set1_epi64x(0xFFFF), zero = _mm256_setzero_si256();
    for (unsigned at = 0; at < count; at += 4) {
        const auto part = [&](const F8 *v) { return _mm_loadu_ps(reinterpret_cast<const float *>(v) + at); };
        const __m128 px = part(x), py = part(y), pz = part(z);
        __m256i odd = zero;  // lanes whose product may lose a carry
        const auto square = [&](__m128 v) {
            const __m256d d = _mm256_cvtps_pd(v), s = _mm256_mul_pd(d, d);
            const __m256i near = _mm256_cmpeq_epi64(_mm256_and_si256(_mm256_castpd_si256(s), near_mask), zero);
            const __m256i whole = _mm256_cmpeq_epi64(_mm256_and_si256(_mm256_cvtepu32_epi64(_mm_castps_si128(v)), low16), zero);
            odd = _mm256_or_si256(odd, _mm256_andnot_si256(whole, near));
            return _mm256_and_pd(s, cut_mask);
        };
        const __m256d sx = square(px), sy = square(py), sz = square(pz);
        const __m256d sum = _mm256_and_pd(_mm256_add_pd(_mm256_and_pd(_mm256_add_pd(sx, sy), cut_mask), sz), cut_mask);
        const __m256i bits = _mm256_castpd_si256(sum), e = _mm256_srli_epi64(bits, 52);
        const __m256i in_range = _mm256_and_si256(_mm256_cmpgt_epi64(e, _mm256_set1_epi64x(1023 - 90 - 1)), _mm256_cmpgt_epi64(_mm256_set1_epi64x(1023 + 127), e));
        const int slow = _mm256_movemask_pd(_mm256_castsi256_pd(_mm256_or_si256(odd, _mm256_xor_si256(in_range, _mm256_set1_epi64x(-1)))));
        // e as a float's exponent is e - 896: the same parity. n = mantissa << (2 - odd): the root of n << 22 has 24 digits.
        const __m256i even = _mm256_andnot_si256(e, _mm256_set1_epi64x(1));
        const __m256i exponent = _mm256_slli_epi64(_mm256_add_epi64(_mm256_set1_epi64x(1023 + 46), even), 52);
        const __m256d n = _mm256_castsi256_pd(_mm256_or_si256(_mm256_and_si256(bits, _mm256_set1_epi64x(0xFFFFFFFFFFFFFll)), exponent));
        const __m256d exact = _mm256_round_pd(_mm256_sqrt_pd(n), _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
        const __m256d next = _mm256_add_pd(exact, _mm256_set1_pd(1.0));
        const int unsettled = _mm256_movemask_pd(_mm256_cmp_pd(_mm256_sub_pd(_mm256_mul_pd(next, next), n), _mm256_set1_pd(8388608.0), _CMP_LE_OQ));
        // exponent (e - 896 + 127) >> 1, with the root's 24th bit added into it
        const __m256i re = _mm256_sub_epi64(_mm256_srli_epi64(_mm256_sub_epi64(e, _mm256_set1_epi64x(896 - 127)), 1), _mm256_set1_epi64x(1));
        const __m128i root = _mm256_cvttpd_epi32(exact);
        const __m256i re32 = _mm256_permutevar8x32_epi32(re, _mm256_setr_epi32(0, 2, 4, 6, 0, 0, 0, 0));
        const __m128i result = _mm_add_epi32(root, _mm_slli_epi32(_mm256_castsi256_si128(re32), 23));
        _mm_storeu_ps(o + at, _mm_castsi128_ps(result));
        if (unsettled) {
            alignas(32) std::uint64_t all[4];
            _mm256_store_si256(reinterpret_cast<__m256i *>(all), bits);
            for (int m = unsettled & ~slow; m; m &= m - 1) {
                const unsigned i = static_cast<unsigned>(__builtin_ctz(static_cast<unsigned>(m)));
                const std::uint32_t mantissa = (static_cast<std::uint32_t>(all[i] >> 29) & 0x7FFFFFu) | 0x800000u;
                open[opened] = mantissa << (2 - (static_cast<std::uint32_t>(all[i] >> 52) & 1u));
                open_at[opened++] = static_cast<std::uint8_t>(at + i);
            }
        }
        for (int m = slow; m; m &= m - 1) {
            const unsigned i = at + static_cast<unsigned>(__builtin_ctz(static_cast<unsigned>(m)));
            ps2::Reg128 v{};
            std::memcpy(&v.w[0], reinterpret_cast<const float *>(x) + i, 4);
            std::memcpy(&v.w[1], reinterpret_cast<const float *>(y) + i, 4);
            std::memcpy(&v.w[2], reinterpret_cast<const float *>(z) + i, 4);
            const std::uint32_t r = ps2::vuops::efu_root(ps2::vuops::efu_squares(v));
            std::memcpy(o + i, &r, 4);
        }
    }
    for (unsigned at = 0; at < opened; at += 8) {
        for (unsigned i = opened; i < at + 8; ++i) open[i] = 0x2000000u;
        const int not_zero = _mm256_movemask_ps(_mm256_castsi256_ps(root_last_digit(_mm256_load_si256(reinterpret_cast<const __m256i *>(open + at)))));
        for (unsigned i = at; i < opened && i < at + 8; ++i) {
            if (not_zero >> (i - at) & 1) continue;
            std::uint32_t r;
            std::memcpy(&r, o + open_at[i], 4);
            ++r;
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

}
