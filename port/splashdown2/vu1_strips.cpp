// Splashdown: Rides Gone Wild (SLUS-20686): the triangle-strip modules of the engine as native code (ps2/vu1_native.hpp).
//
// The engine has one module per way of shading, all built the same way. The prologue (resident, at 0x1080) makes the matrices of an
// object and starts the module at 0x1580, which sets up its constants, chooses one of up to eight loops by the object's flags
// (quadword 0x29: 2 fog, 4 clip; bones or none) and draws the first batch; every MSCNT draws one more batch with that loop.
// A batch at TOP: the GIF tag (its count is the number of vertices), then one array after the other of a quadword per vertex:
// positions (three integers, and a fourth that holds the "no triangle" bit and with bones the vertex' matrix), normals, texture
// coordinates (a second set if the pass has one), colours. Output, at TOP + 215 (99 with bones): the tag and STQ, RGBAQ, XYZF2 per
// vertex. Then triangles that face away get their "no triangle" bit (flag 0x20), and the packet is kicked.
//
// The loops that clip test each triangle against the guard band. One that is wholly outside is not drawn; one that has to be cut goes
// to the resident clipper. That is left to the program: the handler finds out first and refuses the whole batch.
//
// The numbers are the programs' bit for bit; `PS2_VU1_NATIVE=<name>=verify` checks that. What a loop leaves in registers that the next
// batch loads again is not written.
//
// Switch names: strip-prelit, strip-diffuse, strip-diffuse-transform, strip-specular, strip-dual, sky, wake, foam, kick.

#include "vu1_simd.hpp"

namespace {

using namespace sd2vu;

constexpr unsigned kMost = 96;  // vertices of a batch (the format allows 70), a multiple of 8
constexpr std::uint32_t kFlagClipCut = 1, kFlagFog = 2, kFlagClip = 4, kFlagCull = 0x20;
constexpr std::uint32_t kEye = 58, kClipMatrix = 59, kScale = 43, kOffset = 44, kQuant = 42, kFlags = 41, kPass = 39, kBones = 37, kHistory = 75, kBone = 147;
constexpr float kInteger = 8388608.0f;   // 2^23: added to a colour, its low mantissa bits are the integer
constexpr float kFog = 524288.0f;        // 2^19: the same with four bits of fraction, for the fog

inline std::uint8_t *at(Call &c, std::uint32_t q) { return c.mem + q * 16; }
inline std::uint32_t word(Call &c, std::uint32_t q, unsigned lane) { return load_u32(at(c, q) + lane * 4); }
inline F8 constant(Call &c, std::uint32_t q, unsigned lane) { return splat(word(c, q, lane)); }

struct Row {
    alignas(32) float v[kMost + 8];
    F8 &operator[](unsigned g) { return reinterpret_cast<F8 *>(v)[g]; }
};
struct IntRow {
    alignas(32) std::uint32_t v[kMost + 8];
    I8 &operator[](unsigned g) { return reinterpret_cast<I8 *>(v)[g]; }
};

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

enum class Colour { given, lit };                          // a colour per vertex, or the light on the normal
enum class Texture { given, transformed, sphere, none };   // coordinates per vertex, through a 2x2 matrix and an offset, or from the normal

struct Batch {
    std::uint32_t n = 0, groups = 0, flags = 0, first = 0, out = 0;  // first: the quadword of the first position
    Row clip[4], colour[4], st[2], normal[3];
    IntRow xyz[3], adc;
};

inline __m128 clean(__m128 v) { return _mm_castsi128_ps(_mm_min_epi32(_mm_min_epu32(_mm_castps_si128(v), _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu))), _mm_set1_epi32(0x7F7FFFFF))); }
inline __m128 quad(Call &c, std::uint32_t q) { return clean(_mm_loadu_ps(reinterpret_cast<const float *>(c.mem + (q & (kQwords - 1)) * 16))); }
// a vertex times three rows of its own matrix
inline __m128 turned(Call &c, std::uint32_t row, const Row *by, unsigned v) {
    __m128 a = _mm_mul_ps(quad(c, row), _mm_set1_ps(by[0].v[v]));
    a = _mm_add_ps(a, _mm_mul_ps(quad(c, row + 1), _mm_set1_ps(by[1].v[v])));
    return _mm_add_ps(a, _mm_mul_ps(quad(c, row + 2), _mm_set1_ps(by[2].v[v])));
}
// eight quadwords as the first `count` rows
inline void rows(const __m128 *q, unsigned g, Row *out, unsigned count) {
    I8 r[4];
    columns4(reinterpret_cast<const std::uint8_t *>(q), r[0], r[1], r[2], r[3]);
    for (unsigned k = 0; k < count; ++k) out[k][g] = _mm256_castsi256_ps(r[k]);
}

// The codes of CLIP: +x -x +y -y +z -z.
inline I8 clip_codes(F8 x, F8 y, F8 z, F8 w) {
    const F8 most = _mm256_andnot_ps(splat(-0.0f), w), least = _mm256_or_ps(most, splat(-0.0f));
    I8 code = _mm256_setzero_si256();
    int bit = 1;
    for (const F8 v : {x, y, z}) {
        code = _mm256_or_si256(code, _mm256_and_si256(_mm256_castps_si256(_mm256_cmp_ps(v, most, _CMP_GT_OQ)), _mm256_set1_epi32(bit)));
        code = _mm256_or_si256(code, _mm256_and_si256(_mm256_castps_si256(_mm256_cmp_ps(v, least, _CMP_LT_OQ)), _mm256_set1_epi32(bit * 2)));
        bit *= 4;
    }
    return code;
}
inline std::uint32_t clip_code(const std::uint8_t *p) {
    F8 v[4];
    for (unsigned k = 0; k < 4; ++k) v[k] = splat(load_u32(p + k * 4));
    return static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(clip_codes(v[0], v[1], v[2], v[3]))));
}

// The test of the loops that clip. True: every triangle is drawn whole or not at all, and `adc` has the ones that are not drawn
// (`dropped`, a word per vertex). False: one has to be cut, the program's work. `scaled`: the sky looks at its positions times a factor
// first, and as they are only where that is outside.
bool clip_test(Call &c, Batch &b, const std::uint32_t *dropped, const F8 *scaled) {
    IntRow codes, first;
    I8 any = _mm256_setzero_si256();
    for (unsigned g = 0; g < b.groups; ++g) {
        codes[g] = clip_codes(b.clip[0][g], b.clip[1][g], b.clip[2][g], b.clip[3][g]);
        first[g] = scaled ? clip_codes(mul(b.clip[0][g], scaled[0]), mul(b.clip[1][g], scaled[1]), b.clip[2][g], b.clip[3][g]) : codes[g];
        any = _mm256_or_si256(any, _mm256_or_si256(first[g], codes[g]));
    }
    if (_mm256_testz_si256(any, any)) return true;
    // the two positions the last batch left, for a first triangle without its bit
    const std::uint32_t old[2] = {clip_code(at(c, kHistory - 1)), clip_code(at(c, kHistory + 1))};
    std::uint32_t history[3] = {0, 0, 0};
    for (unsigned i = 0; i < b.n; ++i) {
        history[0] = history[1], history[1] = history[2], history[2] = first.v[i];
        if (!(history[0] | history[1] | history[2]) || (b.adc.v[i] & 0x8000u)) continue;
        history[0] = i >= 2 ? codes.v[i - 2] : old[i], history[1] = i >= 1 ? codes.v[i - 1] : old[1], history[2] = codes.v[i];
        if (!(history[0] & history[1] & history[2] & 63u) && (b.flags & kFlagClipCut)) return false;
        if (dropped) b.adc.v[i] = dropped[i];
    }
    return true;
}
void clip_history(Call &c, const Batch &b) {
    store_u32(at(c, kHistory) + 12, 0), store_u32(at(c, kHistory + 2) + 12, 0);
    for (unsigned i = b.n > 2 ? b.n - 2 : 0; i < b.n; ++i)
        for (unsigned k = 0; k < 4; ++k) std::memcpy(at(c, i & 1u ? kHistory + 1 : kHistory - 1) + k * 4, &b.clip[k].v[i], 4);
}

// Triangles that face away: from the third vertex on, by the sign of the cross product of the last two edges, turned over for every
// other one.
void cull(Batch &b, std::uint32_t bit) {
    Row x, y;
    for (unsigned g = 0; g < b.groups; ++g) x[g] = mul(to_float(b.xyz[0][g]), splat(1.0f / 16.0f)), y[g] = mul(to_float(b.xyz[1][g]), splat(1.0f / 16.0f));
    const F8 zero = _mm256_setzero_ps();
    for (unsigned i = 2; i < b.n; i += 8) {
        const F8 x0 = _mm256_loadu_ps(x.v + i - 2), x1 = _mm256_loadu_ps(x.v + i - 1), x2 = _mm256_loadu_ps(x.v + i);
        const F8 y0 = _mm256_loadu_ps(y.v + i - 2), y1 = _mm256_loadu_ps(y.v + i - 1), y2 = _mm256_loadu_ps(y.v + i);
        const F8 ex = sub(x2, x1), ey = sub(y2, y1), px = sub(zero, sub(x1, x0)), py = sub(zero, sub(y1, y0));
        const F8 z = sub(mul(ex, py), mul(px, ey));
        // even vertices (lanes 0, 2, ...): away when negative
        const I8 away = _mm256_xor_si256(_mm256_srai_epi32(_mm256_castps_si256(z), 31), _mm256_setr_epi32(0, -1, 0, -1, 0, -1, 0, -1));
        I8 *const adc = reinterpret_cast<I8 *>(b.adc.v + i);
        _mm256_storeu_si256(adc, _mm256_or_si256(_mm256_loadu_si256(adc), _mm256_and_si256(away, _mm256_set1_epi32(static_cast<int>(bit)))));
    }
}

// the tag and STQ, RGBAQ, XYZF2 of every vertex
inline void write(Call &c, Batch &b, std::uint32_t out, Row *st, Row *colour, const F8 q_one, Row &q) {
    std::memcpy(at(c, out), at(c, b.first - 1), 16);
    std::uint8_t *p = at(c, out + 1);
    for (unsigned g = 0; g < b.groups; ++g) {
        __m128 a[8], k[8], v[8];
        quadwords(st[0][g], st[1][g], q[g], q_one, a);
        quadwords(colour[0][g], colour[1][g], colour[2][g], colour[3][g], k);
        quadwords(_mm256_castsi256_ps(b.xyz[0][g]), _mm256_castsi256_ps(b.xyz[1][g]), _mm256_castsi256_ps(b.xyz[2][g]), _mm256_castsi256_ps(b.adc[g]), v);
        const unsigned left = b.n - g * 8, here = left < 8 ? left : 8;
        for (unsigned i = 0; i < here; ++i, p += 48) {
            _mm_storeu_ps(reinterpret_cast<float *>(p), a[i]);
            _mm_storeu_ps(reinterpret_cast<float *>(p + 16), k[i]);
            _mm_storeu_ps(reinterpret_cast<float *>(p + 32), v[i]);
        }
    }
}

// True: the batch lies where the code below may read and write it in one piece.
bool open_batch(Call &c, Batch &b, std::uint32_t arrays, std::uint32_t to, std::uint32_t packets) {
    b.first = c.top + 1;
    if (c.top >= kQwords) return false;
    b.n = word(c, c.top, 0) & 0x7FFFu;
    if (b.n < 3 || b.n > kMost - 8) return false;
    b.groups = (b.n + 7) / 8;
    b.flags = word(c, kFlags, 0) & 0xFFFFu;
    b.out = c.top + to;
    if (1 + b.n * arrays > to || b.out + 1 + b.n * 3 + packets > kQwords || b.first + b.n * arrays + 8 > kQwords) return false;
    return true;
}

// Clip coordinates to the integers of XYZF2. `viewport`: the matrix did not hold the scale and offset of the screen yet.
inline __attribute__((always_inline)) void project(Call &c, Batch &b, Row &q, bool viewport, bool cuts_z) {
    F8 scale[3], offset[3];
    for (unsigned k = 0; k < 3; ++k) scale[k] = constant(c, kScale, k), offset[k] = constant(c, kOffset, k);
    for (unsigned g = 0; g < b.groups; ++g) {
        q[g] = reciprocal(b.clip[3][g]);
        for (unsigned k = 0; k < 3; ++k) {
            F8 v = b.clip[k][g];
            if (viewport) v = add(mul(v, scale[k]), mul(offset[k], b.clip[3][g]));
            v = mul(v, q[g]);
            if (cuts_z && k == 2) v = _mm256_max_ps(v, _mm256_setzero_ps());
            b.xyz[k][g] = to_int(v, 16.0f);
        }
    }
}
inline __attribute__((always_inline)) void transform(Call &c, Batch &b, Row *pos, bool clips) {
    F8 m[4][4];
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned k = 0; k < 4; ++k) m[i][k] = clips ? constant(c, kClipMatrix + i, k) : splat(c.r.vf[1 + i].w[k]);
    for (unsigned g = 0; g < b.groups; ++g)
        for (unsigned k = 0; k < 4; ++k)
            b.clip[k][g] = add(add(add(mul(m[0][k], pos[0][g]), mul(m[1][k], pos[1][g])), mul(m[2][k], pos[2][g])), m[3][k]);
}

// One batch of a loop. Everything is worked out before anything is written.
template <bool kSkinned, bool kClips, bool kFogged, Colour kColour, Texture kTexture>
__attribute__((noinline)) bool strip(Call &c, Batch &b) {
    Vu0Regs &r = c.r;
    const std::uint32_t n = b.n, first = b.first;
    const bool second_set = word(c, kPass, 0) & 1u;
    const std::uint32_t normals = first + n, coordinates = first + n * (second_set ? 4 : 2), colours = first + n * 3;
    const F8 one = splat(1.0f), zero = _mm256_setzero_ps();
    Row pos[3], q, length;
    for (unsigned g = 0; g < b.groups; ++g) {
        I8 x, y, z, w;
        columns4(at(c, first + g * 8), x, y, z, w);
        pos[0][g] = to_float(x), pos[1][g] = to_float(y), pos[2][g] = to_float(z), b.adc[g] = w;
    }
    if constexpr (kColour == Colour::lit)
        for (unsigned g = 0; g < b.groups; ++g) {
            I8 x, y, z;
            columns3(at(c, normals + g * 8), x, y, z);
            b.normal[0][g] = to_float(x), b.normal[1][g] = to_float(y), b.normal[2][g] = to_float(z);
        }
    Row light[3], sphere[2];
    if constexpr (kSkinned) {
        // each vertex has a matrix of its own
        for (unsigned i = 0; i < n; i += 8) {
            __m128 p[8], l[8], s[8];
            for (unsigned k = 0; k < 8; ++k) {
                const unsigned v = i + k < n ? i + k : n - 1;
                const std::uint32_t m = kBone + (b.adc.v[v] & 0x7FFFu);
                p[k] = _mm_add_ps(turned(c, m, pos, v), quad(c, m + 3));
                l[k] = turned(c, m + 8, b.normal, v);
                if constexpr (kTexture == Texture::sphere) s[k] = turned(c, m + 4, b.normal, v);
            }
            rows(p, i / 8, b.clip, 4), rows(l, i / 8, light, 3);
            if constexpr (kTexture == Texture::sphere) rows(s, i / 8, sphere, 2);
        }
    } else {
        transform(c, b, pos, kClips);
        F8 lm[3][3];
        if constexpr (kColour == Colour::lit) {
            for (unsigned i = 0; i < 3; ++i)
                for (unsigned k = 0; k < 3; ++k) lm[i][k] = splat(r.vf[5 + i].w[k]);
            for (unsigned g = 0; g < b.groups; ++g)
                for (unsigned k = 0; k < 3; ++k)
                    light[k][g] = add(add(mul(lm[0][k], b.normal[0][g]), mul(lm[1][k], b.normal[1][g])), mul(lm[2][k], b.normal[2][g]));
        }
    }

    // the word next to the position: the "no triangle" bit and the fog
    std::uint32_t bit = kSkinned && !kClips ? 0x8001u : 0x8000u;
    IntRow dropped;
    if constexpr (kFogged) {
        Row d[3];
        for (unsigned k = 0; k < 3; ++k) {
            const F8 eye = constant(c, kEye, k);
            for (unsigned g = 0; g < b.groups; ++g) d[k][g] = sub(eye, pos[k][g]);
        }
        for (unsigned k = 0; k < 3; ++k)
            for (unsigned i = n; i < b.groups * 8; ++i) d[k].v[i] = d[k].v[0];
        lengths(&d[0][0], &d[1][0], &d[2][0], &length[0], b.groups * 8);
        const F8 base = sub(splat(kFog), splat(r.vf[18].w[2])), scale = splat(r.vf[18].w[3]);
        for (unsigned g = 0; g < b.groups; ++g) {
            const F8 f = _mm256_min_ps(_mm256_max_ps(add(base, mul(scale, length[g])), splat(kFog)), splat(kFog + 255.0f));
            const I8 bits = _mm256_and_si256(_mm256_castps_si256(f), _mm256_set1_epi32(0xFFFF)), high = _mm256_set1_epi32(0x8000);
            b.adc[g] = _mm256_or_si256(_mm256_and_si256(b.adc[g], high), bits);
            dropped[g] = _mm256_and_si256(_mm256_add_epi32(high, bits), _mm256_set1_epi32(0xFFFF));
        }
    } else {
        for (unsigned g = 0; g < b.groups; ++g) {
            const I8 full = _mm256_set1_epi32(4080), w = _mm256_and_si256(b.adc[g], _mm256_set1_epi32(0xFFFF));
            if constexpr (kClips || kSkinned) b.adc[g] = _mm256_add_epi32(_mm256_and_si256(w, _mm256_set1_epi32(static_cast<int>(bit))), full);
            else b.adc[g] = _mm256_or_si256(w, full);
            if constexpr (kClips) dropped[g] = _mm256_set1_epi32(0x8000 + 4080);
        }
    }
    if constexpr (kClips)
        if (!clip_test(c, b, dropped.v, nullptr)) return false;

    const bool viewport = kClips || kSkinned;
    constexpr bool kCutsZ = kSkinned || (kFogged && !kClips);
    project(c, b, q, viewport, kCutsZ);

    if constexpr (kColour == Colour::given) {
        for (unsigned g = 0; g < b.groups; ++g) {
            I8 k[4];
            columns4(at(c, colours + g * 8), k[0], k[1], k[2], k[3]);
            for (unsigned i = 0; i < 4; ++i) b.colour[i][g] = _mm256_castsi256_ps(k[i]);
        }
    } else {
        for (unsigned k = 0; k < 4; ++k) {
            const F8 base = add(splat(r.vf[12].w[k]), splat(kInteger)), m0 = splat(r.vf[9].w[k]), m1 = splat(r.vf[10].w[k]), m2 = splat(r.vf[11].w[k]);
            for (unsigned g = 0; g < b.groups; ++g) {
                const F8 x = _mm256_max_ps(light[0][g], zero), y = _mm256_max_ps(light[1][g], zero), z = _mm256_max_ps(light[2][g], zero);
                F8 v = _mm256_min_ps(add(add(add(base, mul(m0, x)), mul(m1, y)), mul(m2, z)), splat(kInteger + 255.0f));
                if (kSkinned && kTexture != Texture::sphere) v = _mm256_max_ps(v, splat(kInteger));
                b.colour[k][g] = v;
            }
        }
    }

    if constexpr (kTexture == Texture::sphere) {
        const F8 half = splat(0.5f);
        for (unsigned k = 0; k < 2; ++k)
            for (unsigned g = 0; g < b.groups; ++g) b.st[k][g] = mul(add(mul(sphere[k][g], half), half), q[g]);
    } else {
        const F8 size = constant(c, kQuant, 2);
        F8 m[3][2];
        if constexpr (kTexture == Texture::transformed)
            for (unsigned k = 0; k < 2; ++k) m[0][k] = splat(r.vf[23].w[k]), m[1][k] = splat(r.vf[24].w[k]), m[2][k] = splat(r.vf[30].w[k]);
        for (unsigned g = 0; g < b.groups; ++g) {
            I8 u, v, unused;
            columns3(at(c, coordinates + g * 8), u, v, unused);
            const F8 s = mul(to_float(u), size), t = mul(to_float(v), size);
            if constexpr (kTexture == Texture::transformed) {
                for (unsigned k = 0; k < 2; ++k) b.st[k][g] = mul(add(add(mul(m[0][k], s), mul(m[1][k], t)), m[2][k]), q[g]);
            } else {
                b.st[0][g] = mul(s, q[g]), b.st[1][g] = mul(t, q[g]);
            }
        }
    }
    if (b.flags & kFlagCull) cull(b, bit);
    if constexpr (kClips) clip_history(c, b);
    write(c, b, b.out, b.st, b.colour, one, q);
    if constexpr (kColour == Colour::given && !kFogged && !kClips) {  // this loop writes half a vertex more than there are
        const std::uint32_t end = b.out + 1 + n * 3;
        const std::uint32_t w = (word(c, first + n, 3) & 0xFFFFu) | 4080u;
        std::memcpy(at(c, end + 1), at(c, colours + n), 16);
        store_u32(at(c, end + 2) + 12, w);
    }
    if constexpr (kTexture == Texture::sphere && kSkinned && !kClips)  // this loop is one vertex ahead with the word next to the position
        store_u32(at(c, b.out + 3 + n * 3) + 12, (word(c, first + n, 3) & bit) + 4080);
    return true;
}

using Loop = bool (*)(Call &, Batch &);
struct Path {
    std::uint32_t resume;  // where the program waits for the next batch (0: this module has no native code for the loop)
    Loop loop;
};
struct Family {
    Path path[2][2][2];  // [skinned][fog][clip]
    std::uint32_t arrays;
};

bool draw(Call &c, const Family &f, const Path &p, bool skinned) {
    Batch b;
    const std::uint32_t to = skinned ? 99 : 215;
    if (!p.resume || !open_batch(c, b, (word(c, kPass, 0) & 1u) ? f.arrays + 1 : f.arrays, to, 0)) return false;
    {
        const VuFloat mode;
        if (!p.loop(c, b)) return false;
    }
    c.r.tpc = p.resume;
    ps2::vu1native::kick(c, b.out);
    return true;
}
const Path &chosen(Call &c, const Family &f, bool &skinned) {
    const std::uint32_t flags = word(c, kFlags, 0);
    skinned = static_cast<std::int16_t>(word(c, kBones, 3)) > 0;
    return f.path[skinned][flags & kFlagFog ? 1 : 0][flags & kFlagClip ? 1 : 0];
}

// The first batch of an object goes through the start of the module (0x1530, 0x1580), which sets registers up: that one the program draws.
bool run_family(Call &c, const Family &f) {
    for (unsigned s = 0; s < 2; ++s)
        for (unsigned k = 0; k < 4; ++k) {
            const Path &p = f.path[s][k >> 1][k & 1];
            if (!p.resume || p.resume != c.pc) continue;
            if (!s) return draw(c, f, p, false);
            bool skinned;  // these loops choose again every time
            const Path &now = chosen(c, f, skinned);
            return draw(c, f, now, skinned);
        }
    return false;
}

template <bool kSkinned, bool kClips, bool kFogged, Colour kColour, Texture kTexture = Texture::given>
constexpr Loop loop = strip<kSkinned, kClips, kFogged, kColour, kTexture>;

// ---- Vu1StripPrelit
constexpr Family kPrelit{{{{{0x28D0, loop<false, false, false, Colour::given>}, {0x25E0, loop<false, true, false, Colour::given>}},
                          {{0x1C20, loop<false, false, true, Colour::given>}, {0x1848, loop<false, true, true, Colour::given>}}},
                         {}},
                        4};
bool run_prelit(Call &c) { return run_family(c, kPrelit); }

// ---- Vu1StripDiffuse
constexpr Family kDiffuse{{{{{0x2BF8, loop<false, false, false, Colour::lit>}, {0x2798, loop<false, true, false, Colour::lit>}},
                           {{0x1D18, loop<false, false, true, Colour::lit>}, {0x1888, loop<false, true, true, Colour::lit>}}},
                          {{{0x31B8, loop<true, false, false, Colour::lit>}, {0x2EC8, loop<true, true, false, Colour::lit>}}, {}}},
                         3};
bool run_diffuse(Call &c) { return run_family(c, kDiffuse); }

// ---- Vu1StripDiffuseScaledTexTransform
constexpr Family kTransform{{{{{}, {}}, {{}, {0x18D0, loop<false, true, true, Colour::lit, Texture::transformed>}}}, {}}, 3};
bool run_transform(Call &c) { return run_family(c, kTransform); }

// ---- Vu1StripSpecularMap
constexpr Family kSpecular{{{}, {{{0x3010, loop<true, false, false, Colour::lit, Texture::sphere>}, {0x2CF8, loop<true, true, false, Colour::lit, Texture::sphere>}}, {}}}, 3};
bool run_specular(Call &c) { return run_family(c, kSpecular); }

// ---- Vu1SkyUntextured: x and y of a flat grid, a colour per vertex; the place of the texture coordinates in the packet stays as it is.
template <bool kClips>
__attribute__((noinline)) bool sky(Call &c, Batch &b) {
    Row pos[3], q;
    for (unsigned g = 0; g < b.groups; ++g) {
        I8 x, y, unused;
        columns3(at(c, b.first + g * 8), x, y, unused);
        pos[0][g] = to_float(x), pos[1][g] = to_float(y), pos[2][g] = _mm256_setzero_ps();
        b.adc[g] = _mm256_setzero_si256();
    }
    transform(c, b, pos, kClips);
    if constexpr (kClips) {
        const F8 scaled[2] = {constant(c, kScale, 3), constant(c, kOffset, 3)};
        if (!clip_test(c, b, nullptr, scaled)) return false;  // (what lies outside is drawn all the same: the program loses that bit)
    }
    project(c, b, q, kClips, false);
    for (unsigned g = 0; g < b.groups; ++g) b.adc[g] = _mm256_set1_epi32(255 * 16);
    if constexpr (kClips) clip_history(c, b);
    std::memcpy(at(c, b.out), at(c, b.first - 1), 16);
    std::uint8_t *p = at(c, b.out + 1);
    for (unsigned i = 0; i < b.n; ++i, p += 48) {
        const std::uint32_t v[4] = {b.xyz[0].v[i], b.xyz[1].v[i], b.xyz[2].v[i], b.adc.v[i]};
        std::memcpy(p + 16, at(c, b.first + b.n * 3 + i), 16);
        std::memcpy(p + 32, v, 16);
    }
    return true;
}
constexpr Family kSky{{{{{0x1A00, sky<false>}, {0x1760, sky<true>}}, {}}, {}}, 4};
bool run_sky(Call &c) { return run_family(c, kSky); }

// ---- Vu1WakeFroth, Vu1WaterFoam: particles that fly by themselves: a place, a speed and a time of birth per vertex.
template <bool kFoam>
__attribute__((noinline)) bool froth(Call &c, Batch &b) {
    const Vu0Regs &r = c.r;
    const std::uint32_t n = b.n, first = b.first;
    const std::uint32_t ages = first + n * 4, coordinates = first + n * (word(c, kPass, 0) & 1u ? 4 : 2), colours = first + n * 3;
    const F8 zero = _mm256_setzero_ps(), one = splat(1.0f);
    const F8 now = splat(r.vf[5].w[0]), brake = splat(r.vf[6].w[1]), fall = splat(r.vf[7].w[2]), life = splat(r.vf[8].w[3]);
    const F8 size = splat(r.vf[kFoam ? 8 : 9].w[3]);
    Row pos[3], q;
    IntRow dropped;
    for (unsigned g = 0; g < b.groups; ++g) {
        I8 p[4], v[4], k[4], age, unused;
        columns4(at(c, first + g * 8), p[0], p[1], p[2], p[3]);
        columns4(at(c, first + n + g * 8), v[0], v[1], v[2], v[3]);
        columns4(at(c, colours + g * 8), k[0], k[1], k[2], k[3]);
        columns3(at(c, ages + g * 8), age, unused, unused);
        const F8 t = sub(now, clamp(_mm256_castsi256_ps(age)));
        for (unsigned i = 0; i < 3; ++i) {
            const F8 v1 = mul(clamp(_mm256_castsi256_ps(v[i])), t), v2 = mul(v1, t), v3 = mul(v2, t);
            F8 to = add(sub(add(clamp(_mm256_castsi256_ps(p[i])), v1), mul(v2, brake)), mul(v3, fall));
            if constexpr (!kFoam) to = sub(to, mul(mul(v3, t), splat(0x3C54FDF4u)));
            pos[i][g] = to;
            b.colour[i][g] = _mm256_castsi256_ps(k[i]);
        }
        F8 alpha = to_float(k[3]);
        F8 gone = t;  // the sign: not born yet, or (the wake) older than it gets
        if constexpr (kFoam) {
            const F8 in = _mm256_min_ps(mul(t, splat(8.0f)), one), out = _mm256_max_ps(mul(sub(t, splat(0x3E4CCCCDu)), splat(3.0f)), zero);
            alpha = mul(alpha, sub(in, out));
        } else {
            alpha = sub(alpha, mul(clamp(_mm256_castsi256_ps(v[3])), t));
            gone = _mm256_or_ps(gone, add(sub(zero, t), life));
        }
        b.colour[3][g] = _mm256_castsi256_ps(to_int(_mm256_max_ps(alpha, zero), 1.0f));
        const I8 hidden = _mm256_and_si256(_mm256_srai_epi32(_mm256_castps_si256(gone), 31), _mm256_set1_epi32(256));
        b.adc[g] = _mm256_add_epi32(_mm256_and_si256(_mm256_sub_epi32(p[3], hidden), _mm256_set1_epi32(0x8000)), _mm256_set1_epi32(4080));
        dropped[g] = _mm256_set1_epi32(0x8000 + 4080);
    }
    transform(c, b, pos, true);
    if (!clip_test(c, b, dropped.v, nullptr)) return false;
    project(c, b, q, true, false);
    for (unsigned g = 0; g < b.groups; ++g) {
        I8 u, v, unused;
        columns3(at(c, coordinates + g * 8), u, v, unused);
        b.st[0][g] = mul(mul(to_float(u), size), q[g]), b.st[1][g] = mul(mul(to_float(v), size), q[g]);
    }
    if (b.flags & kFlagCull) cull(b, 0x8000u);
    clip_history(c, b);
    write(c, b, b.out, b.st, b.colour, one, q);
    return true;
}
// (their other loop, without the test against the guard band, has not been seen in the game)
constexpr Family kWake{{{{{}, {0x1908, froth<false>}}, {}}, {}}, 5};
constexpr Family kFoam{{{{{}, {0x1910, froth<true>}}, {}}, {}}, 5};
bool run_wake(Call &c) { return run_family(c, kWake); }
bool run_foam(Call &c) { return run_family(c, kFoam); }

// ---- The two-pass module of the riders and craft: a lit texture, then a reflection whose coordinates come from the eye and the
// normal, as two packets (at TOP + 99 and 49 further) with a packet of the object's own before each and after both.
constexpr std::uint32_t kDualResume = 0x2E30, kSecond = 49, kStateOne = 50, kStateTwo = 54;
__attribute__((noinline)) void dual(Call &c, Batch &b) {
    const Vu0Regs &r = c.r;
    const std::uint32_t n = b.n, first = b.first;
    const F8 one = splat(1.0f), zero = _mm256_setzero_ps(), least = splat(r.vf[8].w[2]), most = splat(r.vf[18].w[2]);
    Row pos[3], q, light[3], eye[3], x_row[3], st[2], colour[4];
    for (unsigned g = 0; g < b.groups; ++g) {
        I8 x, y, z;
        columns4(at(c, first + g * 8), x, y, z, b.adc[g]);
        pos[0][g] = to_float(x), pos[1][g] = to_float(y), pos[2][g] = to_float(z);
        columns3(at(c, first + n + g * 8), x, y, z);
        b.normal[0][g] = to_float(x), b.normal[1][g] = to_float(y), b.normal[2][g] = to_float(z);
    }
    for (unsigned i = 0; i < n; i += 8) {
        __m128 p[8], l[8], e[8], xs[8];
        for (unsigned k = 0; k < 8; ++k) {
            const unsigned v = i + k < n ? i + k : n - 1;
            const std::uint32_t m = kBone + (b.adc.v[v] & 0x7FFFu);
            p[k] = _mm_add_ps(turned(c, m, pos, v), quad(c, m + 3));
            l[k] = turned(c, m + 8, b.normal, v);
            const __m128 to_eye = _mm_sub_ps(quad(c, m + 11), _mm_setr_ps(pos[0].v[v], pos[1].v[v], pos[2].v[v], 0.0f));
            ps2::Reg128 bits;
            std::memcpy(&bits, &to_eye, 16);
            const std::uint32_t inverse = i + k < n ? ps2::vuops::efu_known<ps2::vuops::efu_inverse_root>(ps2::vuops::efu_squares(bits)) : 0u;
            e[k] = _mm_mul_ps(to_eye, clean(_mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(inverse)))));
            xs[k] = _mm_add_ps(_mm_setzero_ps(), clean(_mm_setr_ps(as_float(word(c, (m + 8) & (kQwords - 1), 0)), as_float(word(c, (m + 9) & (kQwords - 1), 0)), as_float(word(c, (m + 10) & (kQwords - 1), 0)), 0.0f)));
        }
        rows(p, i / 8, b.clip, 4), rows(l, i / 8, light, 3), rows(e, i / 8, eye, 3), rows(xs, i / 8, x_row, 3);
    }
    project(c, b, q, true, true);
    for (unsigned g = 0; g < b.groups; ++g) b.adc[g] = _mm256_add_epi32(_mm256_and_si256(b.adc[g], _mm256_set1_epi32(0x8001)), _mm256_set1_epi32(4080));

    for (unsigned k = 0; k < 4; ++k) {
        const F8 base = add(splat(r.vf[12].w[k]), least), m0 = splat(r.vf[9].w[k]), m1 = splat(r.vf[10].w[k]), m2 = splat(r.vf[11].w[k]), second = constant(c, 63, k);
        for (unsigned g = 0; g < b.groups; ++g) {
            const F8 x = _mm256_max_ps(light[0][g], zero), y = _mm256_max_ps(light[1][g], zero), z = _mm256_max_ps(light[2][g], zero);
            const F8 v = add(add(add(base, mul(m0, x)), mul(m1, y)), mul(m2, z));
            b.colour[k][g] = _mm256_max_ps(_mm256_min_ps(v, most), least);
            colour[k][g] = _mm256_max_ps(_mm256_min_ps(mul(v, second), most), least);
        }
    }
    const F8 size = constant(c, kQuant, 2), unit = constant(c, kQuant, 1), per_unit = splat(r.vf[5].w[3]), one_x = splat(r.vf[20].w[0]), one_y = splat(r.vf[20].w[1]);
    const std::uint32_t coordinates = first + n * (word(c, kPass, 0) & 1u ? 4 : 2);
    for (unsigned g = 0; g < b.groups; ++g) {
        I8 u, v, unused;
        columns3(at(c, coordinates + g * 8), u, v, unused);
        b.st[0][g] = mul(mul(to_float(u), size), q[g]), b.st[1][g] = mul(mul(to_float(v), size), q[g]);
        const F8 twice = add(light[0][g], light[0][g]);
        F8 a[3], d[3];
        for (unsigned k = 0; k < 3; ++k) {
            const F8 normal = mul(b.normal[k][g], unit);
            a[k] = mul(normal, eye[k][g]);
            d[k] = mul(sub(mul(normal, twice), mul(x_row[k][g], per_unit)), eye[k][g]);
        }
        st[0][g] = mul(add(add(a[0], a[1]), mul(one_x, a[2])), q[g]);
        st[1][g] = mul(add(add(d[0], d[1]), mul(one_y, d[2])), q[g]);
    }
    if (b.flags & kFlagCull) cull(b, 0x8001u);
    write(c, b, b.out, b.st, b.colour, one, q);
    write(c, b, b.out + kSecond, st, colour, splat(r.vf[19].w[3]), q);
}
bool run_dual(Call &c) {
    Batch b;
    if (c.pc != kDualResume || !open_batch(c, b, word(c, kPass, 0) & 1u ? 5 : 3, 99, kSecond) || 1 + b.n * 3 > kSecond || (b.flags & kFlagClip)) return false;
    {
        const VuFloat mode;
        dual(c, b);
    }
    c.r.tpc = kDualResume;
    for (const std::uint32_t packet : {kStateOne, b.out, kStateTwo, b.out + kSecond, kStateOne}) ps2::vu1native::kick(c, packet);
    return true;
}

// ---- The two instructions at address 0 that send the packet at quadword 800.
bool run_kick(Call &c) {
    if (c.pc) return false;
    c.r.vi[14] = 800;
    c.r.tpc = 0x20;
    ps2::vu1native::kick(c, 800);
    return true;
}

const ps2::vu1native::Register g_prelit({"strip-prelit", "SLUS-20686", 0x1580, 818 * 8, 0x72F8F6A2E48AC565ull, run_prelit, false, 0,
                                         "@28D0 vf1 vf2 vf3 vf4 @25E0 @1C20 vf1 vf2 vf3 vf4 vf5.w vf6.w vf18.zw @1848 vf5.w vf6.w vf18.zw"});
const ps2::vu1native::Register g_diffuse({"strip-diffuse", "SLUS-20686", 0x1580, 939 * 8, 0xD7C621EB3029EC99ull, run_diffuse, false, 0xFu << 9,
                                          "vf8.z vf19.z @2BF8 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2798 vf5.xyz vf6.xyz vf7.xyz "
                                          "@1D18 vf1 vf2 vf3 vf4 vf5 vf6 vf7.xyz vf18.zw @1888 vf5 vf6 vf7.xyz vf18.zw"});
const ps2::vu1native::Register g_transform({"strip-diffuse-transform", "SLUS-20686", 0x1580, 933 * 8, 0xCA73643C56A08035ull, run_transform, false, 0xFu << 9,
                                            "vf5 vf6 vf7.xyz vf8.z vf18.zw vf19.z vf23.xy vf24.xy vf30.xy"});
const ps2::vu1native::Register g_specular({"strip-specular", "SLUS-20686", 0x1580, 886 * 8, 0x786F489DC2DD6372ull, run_specular, false, 0xFu << 9, "vf8.z vf22.z"});

const ps2::vu1native::Register g_sky({"sky", "SLUS-20686", 0x1580, 152 * 8, 0x0763F6EBB29BB407ull, run_sky, false, 0, "@1A00 vf1 vf2 vf3 vf4"});
const ps2::vu1native::Register g_wake({"wake", "SLUS-20686", 0x1580, 287 * 8, 0xC02866BF4290F133ull, run_wake, false, 0, "vf5.x vf6.y vf7.z vf8.w vf9.w"});
const ps2::vu1native::Register g_foam({"foam", "SLUS-20686", 0x1580, 295 * 8, 0x91182915DB7BAB67ull, run_foam, false, 0, "vf5.x vf6.y vf7.z vf8.w"});
const ps2::vu1native::Register g_dual({"strip-dual", "SLUS-20686", 0x1580, 832 * 8, 0x31C39D59CBE838AEull, run_dual, false, 0xFu << 9, "vf5.w vf8.z vf18.z vf19.w vf20.xy"});
const ps2::vu1native::Register g_kick({"kick", "SLUS-20686", 0, 0x20, 0x5D4A58BA32AD3A7Cull, run_kick, false, 0});

}
