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
// to the resident clipper (vu1_clipper.cpp), which sends the pieces as packets of their own.
//
// Every loop of the strip modules is here, and so is the module's start with an object's first batch: from 0x1530, where the prologue
// stops, a stub jumps to it. Some modules are on the disc but no scene of the game uses them; those were compared with made-up batches
// only. The modules of two passes send each batch twice, with two textures (see `Pair`).
//
// The numbers are the programs' bit for bit; `PS2_VU1_NATIVE=<name>=strict` checks that. What a loop leaves in registers that the next
// batch loads again is not written.
//
// Switch names: strip-... for each module (at the end of this file), strip-dual, sky, wake, foam, rain, kick.

#include "vu1_simd.hpp"

namespace {

using namespace sd2vu;

constexpr unsigned kMost = 96;  // vertices of a batch (the format allows 70), a multiple of 8
constexpr std::uint32_t kFlagClipCut = 1, kFlagFog = 2, kFlagClip = 4, kFlagCull = 0x20;
constexpr std::uint32_t kEye = 58, kClipMatrix = 59, kScale = 43, kOffset = 44, kQuant = 42, kFlags = 41, kPass = 39, kBones = 37, kHistory = 75, kBone = 147, kTint = 69;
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

// How a module makes the colour of a vertex.
enum class Colour {
    given,             // the packet's
    scaled,            // the packet's times a register
    constant,          // a register
    lit,               // the lights on the normal
    specular,          // lit, and the highlights in alpha
    specular_given,    // the packet's times the light, and the highlights in alpha
    chameleon,         // lit, between two colours by the angle to the eye, and the highlights in alpha
    chameleon_given,
};
// And its texture coordinates.
enum class Texture {
    given,        // the packet's
    transformed,  // the packet's through a 2x2 matrix and an offset
    sphere,       // from the normal
    projected,    // from the position, through a matrix
    reflect_xy,   // from the eye's reflection
    reflect_xz,
    reflect_up,   // the same with y turned over
    reflect_down,
    reflect_in,   // the same as they are
    shade_light,  // a table's coordinates: the light and the highlight
    shade_eye,    // the angle to the eye and the highlight
    refract,      // the screen, moved by the refraction
};

// What the loops of one module have in common. A loop that runs on one vertex too far writes parts of it behind the packet (nobody
// reads them): `behind`, a digit per loop in the order of Family::path, 1 STQ, 2 RGBAQ, 4 the word next to the position.
struct Shape {
    Colour colour;
    Texture texture = Texture::given;
    bool floats = false;         // positions, normals and coordinates are floats, not integers
    bool least = false;          // the skinned loops cut a colour below zero too
    bool ahead = false;          // the loops that do not clip take a length out of the EFU one vertex late: the fog of a vertex is the
                                 // next one's, and the second vertex sees the eye as the first does
    bool one_set = false;        // it does not know a packet with a second set of coordinates
    bool late = false;           // the fogged loop that clips divides the coordinates by the length instead of the depth, one vertex late
    unsigned colour_at = 7;      // the register of Colour::constant and ::scaled
    std::uint32_t behind = 0;
    unsigned unit_at = 7;        // the register whose w is 1 / the scale of the normals, or the strength of the refraction
    bool sphere_stored = false;  // the matrix of Texture::sphere is in data memory (67 on)
    std::uint32_t tinted = 0;    // a bit per loop (Family::path): the lit colour times the object's (63), cut at both ends
    bool no_fog = false;         // the loops for fog make none
    bool all_ahead = false;      // with `ahead`: the fogged loop without bones that clips is like that too
    bool divided = false;        // the refraction's coordinates are divided by the depth like any other, and half of its strength is added
    std::uint32_t full_word = 0; // a bit per loop: a triangle that stays has 0x7FFF next to its position, not the fog's 0xFF0
};
constexpr bool lights(Colour c) { return c != Colour::given && c != Colour::scaled && c != Colour::constant; }
constexpr bool highlights(Colour c) { return lights(c) && c != Colour::lit; }
constexpr bool has_colours(Colour c) { return c == Colour::given || c == Colour::scaled || c == Colour::specular_given || c == Colour::chameleon_given; }
constexpr bool shades(Texture t) { return t == Texture::shade_light || t == Texture::shade_eye; }
constexpr bool sees(const Shape &s) { return highlights(s.colour) || s.texture >= Texture::reflect_xy; }
constexpr bool has_normals(const Shape &s) { return lights(s.colour) || s.texture == Texture::sphere || s.texture >= Texture::reflect_xy; }

struct Batch {
    std::uint32_t n = 0, groups = 0, flags = 0, first = 0, out = 0;  // first: the quadword of the first position; groups: for n + 1
    std::uint32_t cuts = 0;  // the vertices whose triangle the clipper has to cut
    std::uint8_t cut[kMost];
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

// The test of the loops that clip: `adc` gets the triangles that are not drawn by the strip (`dropped`, a word per vertex), and
// `cut` those of them that the clipper draws.
void clip_test(Call &c, Batch &b, const std::uint32_t *dropped) {
    IntRow codes;
    I8 any = _mm256_setzero_si256();
    for (unsigned g = 0; g < b.groups; ++g) {
        codes[g] = clip_codes(b.clip[0][g], b.clip[1][g], b.clip[2][g], b.clip[3][g]);
        any = _mm256_or_si256(any, codes[g]);
    }
    if (_mm256_testz_si256(any, any)) return;
    // the two positions the last batch left, for a first triangle without its bit
    const std::uint32_t old[2] = {clip_code(at(c, kHistory - 1)), clip_code(at(c, kHistory + 1))};
    std::uint32_t history[3] = {0, 0, 0};
    for (unsigned i = 0; i < b.n; ++i) {
        history[0] = history[1], history[1] = history[2], history[2] = codes.v[i];
        if (!(history[0] | history[1] | history[2])) continue;
        if (b.adc.v[i] & 0x8000u) {
            b.adc.v[i] = dropped[i];
            continue;
        }
        history[0] = i >= 2 ? codes.v[i - 2] : old[i], history[1] = i >= 1 ? codes.v[i - 1] : old[1], history[2] = codes.v[i];
        if (!(history[0] & history[1] & history[2] & 63u) && (b.flags & kFlagClipCut)) b.cut[b.cuts++] = static_cast<std::uint8_t>(i);
        b.adc.v[i] = dropped[i];
    }
}
// After the packet is written: the triangles to cut, each with its corners where the clipper looks for them, and what the loop leaves
// of the last two positions. `stale`: the words next to the positions as they were before the packet, for a loop that writes that of a
// vertex only after its triangle was cut.
void clip_history(Call &c, const Batch &b, const std::uint32_t *stale = nullptr) {
    store_u32(at(c, kHistory) + 12, 0), store_u32(at(c, kHistory + 2) + 12, 0);
    const auto put_corner = [&](std::uint32_t q, unsigned i) {
        for (unsigned k = 0; k < 4; ++k) std::memcpy(at(c, q) + k * 4, &b.clip[k].v[i], 4);
    };
    for (unsigned j = 0; j < b.cuts; ++j) {
        const unsigned i = b.cut[j];
        if (i >= 1) put_corner(i & 1u ? kHistory - 1 : kHistory + 1, i - 1);
        if (i >= 2) put_corner(i & 1u ? kHistory + 1 : kHistory - 1, i - 2);
        put_corner(kHistory + 3, i);
        store_u32(at(c, kHistory + 4), b.out + 4 + i * 3), store_u32(at(c, kHistory + 4) + 4, i & 1u ? 1u : 0xFFFFu);
        std::uint8_t *const word_of_it = at(c, b.out + 3 + i * 3) + 12;
        const std::uint32_t written = load_u32(word_of_it);
        if (stale) store_u32(word_of_it, stale[i]);
        clip_triangle(c);
        if (stale) store_u32(word_of_it, written);
    }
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
inline void write(Call &c, Batch &b, std::uint32_t out, Row *st, Row *colour, const F8 q_one, Row &q, std::uint32_t behind = 0) {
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
        if (behind && left < 8) [[unlikely]] {
            if (behind & 1u) _mm_storeu_ps(reinterpret_cast<float *>(p), a[left]);
            if (behind & 2u) _mm_storeu_ps(reinterpret_cast<float *>(p + 16), k[left]);
            if (behind & 4u) store_u32(p + 44, b.adc.v[b.n]);
        }
    }
}

// True: the batch lies where the code below may read and write it in one piece.
bool open_batch(Call &c, Batch &b, std::uint32_t arrays, std::uint32_t to, std::uint32_t packets) {
    b.first = c.top + 1;
    if (c.top >= kQwords) return false;
    b.n = word(c, c.top, 0) & 0x7FFFu;
    if (b.n < 3 || b.n > kMost - 8) return false;
    b.groups = b.n / 8 + 1;
    b.flags = word(c, kFlags, 0) & 0xFFFFu;
    b.out = c.top + to;
    if (2 + b.n * arrays > to || b.out + 1 + b.n * 3 + packets > kQwords || b.first + b.n * arrays + 8 > kQwords) return false;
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

// 1 / sqrt(x*x + y*y + z*z) as the EFU makes it (ERLENG)
inline void inverse_lengths(const Row *v, Row &out, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        ps2::Reg128 r{};
        for (unsigned k = 0; k < 3; ++k) r.w[k] = as_bits(v[k].v[i]);
        out.v[i] = as_float(ps2::vuops::efu_known<ps2::vuops::efu_inverse_root>(ps2::vuops::efu_squares(r)));
    }
    for (unsigned i = count; i & 7u; ++i) out.v[i] = 0.0f;
    for (unsigned g = 0; g * 8 < count; ++g) out[g] = clamp(out[g]);
}

// One batch of a loop. Everything is worked out before anything is written.
template <Shape S, bool kSkinned, bool kClips, bool kFogLoop>
inline __attribute__((always_inline)) void shade(Call &c, Batch &b, Row &q) {
    constexpr bool kFogged = kFogLoop && !S.no_fog;
    constexpr std::uint32_t kPath = kSkinned * 4 + kFogLoop * 2 + kClips;
    constexpr bool kTinted = S.tinted >> kPath & 1u, kFullWord = S.full_word >> kPath & 1u;
    constexpr bool kLight = lights(S.colour) || shades(S.texture), kEyes = sees(S), kNormals = has_normals(S);
    constexpr bool kAhead = S.ahead && kFogged && (!kClips || (S.all_ahead && !kSkinned));
    constexpr bool kColumns = kSkinned && (highlights(S.colour) || shades(S.texture));
    Vu0Regs &r = c.r;
    const std::uint32_t n = b.n, first = b.first;
    const bool second_set = !S.one_set && (word(c, kPass, 0) & 1u);
    const std::uint32_t normals = first + n, coordinates = first + n * (second_set ? 4 : 2), colours = first + n * 3;
    const F8 one = splat(1.0f), zero = _mm256_setzero_ps(), half = splat(0.5f);
    const auto number = [](I8 v) { return S.floats ? clamp(_mm256_castsi256_ps(v)) : to_float(v); };
    Row pos[3], length;
    for (unsigned g = 0; g < b.groups; ++g) {
        I8 x, y, z, w;
        columns4(at(c, first + g * 8), x, y, z, w);
        pos[0][g] = number(x), pos[1][g] = number(y), pos[2][g] = number(z), b.adc[g] = w;
    }
    if constexpr (kNormals)
        for (unsigned g = 0; g < b.groups; ++g) {
            I8 x, y, z;
            columns3(at(c, normals + g * 8), x, y, z);
            b.normal[0][g] = number(x), b.normal[1][g] = number(y), b.normal[2][g] = number(z);
        }
    Row light[3], sphere[2], to_eye[3], column[3][3];  // column[j][k]: row j of the light matrix, lane k
    if constexpr (kSkinned) {
        // each vertex has a matrix of its own (these fogged loops take the eye from that of the vertex two before)
        const auto eye_of = [&](unsigned v) { return kBone + (b.adc.v[!kFogged || (!kClips && !S.ahead) ? v : v < 2 ? 0 : v - 2] & 0x7FFFu); };
        for (unsigned i = 0; i <= n; i += 8) {
            __m128 p[8], l[8], s[8], e[8], w[3][8];
            for (unsigned k = 0; k < 8; ++k) {
                const unsigned v = i + k <= n ? i + k : n;
                const std::uint32_t m = kBone + (b.adc.v[v] & 0x7FFFu);
                p[k] = _mm_add_ps(turned(c, m, pos, v), quad(c, m + 3));
                if constexpr (kLight) l[k] = turned(c, m + 8, b.normal, v);
                if constexpr (S.texture == Texture::sphere) s[k] = turned(c, m + 4, b.normal, v);
                if constexpr (kEyes || kFogged) e[k] = _mm_sub_ps(quad(c, eye_of(v) + 11), _mm_setr_ps(pos[0].v[v], pos[1].v[v], pos[2].v[v], 0.0f));
                if constexpr (kColumns)
                    for (unsigned j = 0; j < 3; ++j) w[j][k] = quad(c, m + 8 + j);
            }
            rows(p, i / 8, b.clip, 4);
            if constexpr (kLight) rows(l, i / 8, light, 3);
            if constexpr (S.texture == Texture::sphere) rows(s, i / 8, sphere, 2);
            if constexpr (kEyes || kFogged) rows(e, i / 8, to_eye, 3);
            if constexpr (kColumns)
                for (unsigned j = 0; j < 3; ++j) rows(w[j], i / 8, column[j], 3);
        }
    } else {
        transform(c, b, pos, kClips);
        if constexpr (kLight)
            for (unsigned k = 0; k < 3; ++k) {
                const F8 m0 = splat(r.vf[5].w[k]), m1 = splat(r.vf[6].w[k]), m2 = splat(r.vf[7].w[k]);
                for (unsigned g = 0; g < b.groups; ++g) light[k][g] = add(add(mul(m0, b.normal[0][g]), mul(m1, b.normal[1][g])), mul(m2, b.normal[2][g]));
            }
        if constexpr (S.texture == Texture::sphere)
            for (unsigned k = 0; k < 2; ++k) {
                const F8 m0 = S.sphere_stored ? constant(c, 67, k) : splat(r.vf[19].w[k]), m1 = S.sphere_stored ? constant(c, 68, k) : splat(r.vf[20].w[k]), m2 = S.sphere_stored ? constant(c, 69, k) : splat(r.vf[21].w[k]);
                for (unsigned g = 0; g < b.groups; ++g) sphere[k][g] = add(add(mul(m0, b.normal[0][g]), mul(m1, b.normal[1][g])), mul(m2, b.normal[2][g]));
            }
        if constexpr (kEyes || kFogged)
            for (unsigned k = 0; k < 3; ++k) {
                const F8 eye = constant(c, kEye, k);
                for (unsigned g = 0; g < b.groups; ++g) to_eye[k][g] = sub(eye, pos[k][g]);
            }
    }

    // the word next to the position: the "no triangle" bit and the fog
    std::uint32_t bit = kSkinned && !kClips && !kFogLoop ? 0x8001u : 0x8000u;
    IntRow dropped;
    if constexpr (kFogged) {
        for (unsigned k = 0; k < 3; ++k)
            for (unsigned i = n + 1; i < b.groups * 8; ++i) to_eye[k].v[i] = to_eye[k].v[0];
        lengths(&to_eye[0][0], &to_eye[1][0], &to_eye[2][0], &length[0], b.groups * 8);
        const F8 base = sub(splat(kFog), splat(r.vf[18].w[2])), scale = splat(r.vf[18].w[3]);
        for (unsigned g = 0; g < b.groups; ++g) {
            F8 far = kAhead ? _mm256_loadu_ps(length.v + g * 8 + 1) : length[g];
            if (kAhead && !g) far = _mm256_blend_ps(far, length[0], 1);
            const F8 f = _mm256_min_ps(_mm256_max_ps(add(base, mul(scale, far)), splat(kFog)), splat(kFog + 255.0f));
            const I8 bits = _mm256_and_si256(_mm256_castps_si256(f), _mm256_set1_epi32(0xFFFF)), high = _mm256_set1_epi32(0x8000);
            b.adc[g] = kSkinned ? _mm256_add_epi32(_mm256_and_si256(b.adc[g], high), bits) : _mm256_or_si256(_mm256_and_si256(b.adc[g], high), bits);
            dropped[g] = _mm256_and_si256(_mm256_add_epi32(high, bits), _mm256_set1_epi32(0xFFFF));
        }
    } else {
        for (unsigned g = 0; g < b.groups; ++g) {
            const I8 full = _mm256_set1_epi32(4080), w = _mm256_and_si256(b.adc[g], _mm256_set1_epi32(0xFFFF));
            if constexpr (kClips || kSkinned || kFogLoop) b.adc[g] = _mm256_add_epi32(_mm256_and_si256(w, _mm256_set1_epi32(static_cast<int>(bit))), full);
            else b.adc[g] = _mm256_or_si256(w, full);
            if constexpr (kFullWord) b.adc[g] = _mm256_or_si256(_mm256_and_si256(w, _mm256_set1_epi32(0x8000)), _mm256_set1_epi32(0x7FFF));
            if constexpr (kClips) dropped[g] = _mm256_set1_epi32(0x8000 + 4080);
        }
    }
    if constexpr (kClips)
        clip_test(c, b, dropped.v);

    project(c, b, q, kClips || kSkinned, kSkinned ? !(kFogLoop && kClips) : kFogLoop && !kClips);

    const F8 unit = constant(c, kQuant, 1), per_unit = splat(r.vf[S.unit_at].w[3]);
    Row eye[3], normal[3];  // unit vectors
    if constexpr (kEyes) {
        Row inverse;
        if constexpr (kFogged) for (unsigned g = 0; g < b.groups; ++g) inverse[g] = reciprocal(length[g]);
        else inverse_lengths(to_eye, inverse, n + 1);
        if constexpr (kAhead) {
            inverse.v[1] = inverse.v[0];
            for (unsigned k = 0; k < 3; ++k) to_eye[k].v[1] = to_eye[k].v[0];
        }
        for (unsigned k = 0; k < 3; ++k)
            for (unsigned g = 0; g < b.groups; ++g) eye[k][g] = mul(to_eye[k][g], inverse[g]), normal[k][g] = mul(b.normal[k][g], unit);
    }
    // the light's reflection on the way to the eye, for lane k of the light matrix
    const auto shine = [&](unsigned k, unsigned g) {
        const F8 twice = add(light[k][g], light[k][g]);
        F8 sum = zero;
        for (unsigned j = 0; j < 3; ++j) {
            const F8 row = kColumns ? column[j][k][g] : splat(r.vf[5 + j].w[k]);
            const F8 part = mul(sub(mul(normal[j][g], twice), mul(row, per_unit)), eye[j][g]);
            sum = j ? add(sum, part) : part;
        }
        return sum;
    };
    const auto facing = [&](unsigned g) { return add(add(mul(normal[0][g], eye[0][g]), mul(normal[1][g], eye[1][g])), mul(normal[2][g], eye[2][g])); };

    Row given[4];
    if constexpr (has_colours(S.colour))
        for (unsigned g = 0; g < b.groups; ++g) {
            I8 k[4];
            columns4(at(c, colours + g * 8), k[0], k[1], k[2], k[3]);
            for (unsigned i = 0; i < 4; ++i) (S.colour == Colour::given ? b.colour : given)[i][g] = S.colour == Colour::given ? _mm256_castsi256_ps(k[i]) : to_float(k[i]);
        }
    if constexpr (S.colour == Colour::scaled) {
        for (unsigned k = 0; k < 4; ++k) {
            const F8 by = splat(r.vf[S.colour_at].w[k]);
            for (unsigned g = 0; g < b.groups; ++g) b.colour[k][g] = _mm256_castsi256_ps(to_int(mul(given[k][g], by), 1.0f));
        }
    } else if constexpr (S.colour == Colour::constant) {
        for (unsigned k = 0; k < 4; ++k)
            for (unsigned g = 0; g < b.groups; ++g) b.colour[k][g] = _mm256_castsi256_ps(_mm256_set1_epi32(static_cast<int>(r.vf[S.colour_at].w[k])));
    } else if constexpr (lights(S.colour)) {
        constexpr bool kGiven = S.colour == Colour::specular_given || S.colour == Colour::chameleon_given;
        constexpr bool kChameleon = S.colour == Colour::chameleon || S.colour == Colour::chameleon_given;
        constexpr bool kLate = kGiven || kChameleon;  // the integer's 2^23 comes in at the end
        const F8 most = splat(kInteger + 255.0f), least = splat(kInteger);
        Row between;
        if constexpr (kChameleon)
            for (unsigned g = 0; g < b.groups; ++g) between[g] = _mm256_max_ps(facing(g), zero);
        const auto tint = [&](unsigned k, unsigned g) {
            return add(add(constant(c, kTint + 1, k), zero), mul(constant(c, kTint, k), between[g]));
        };
        for (unsigned k = 0; k < (highlights(S.colour) ? 3 : 4); ++k) {
            const F8 base = add(splat(r.vf[12].w[k]), kLate ? zero : least), m0 = splat(r.vf[9].w[k]), m1 = splat(r.vf[10].w[k]), m2 = splat(r.vf[11].w[k]);
            for (unsigned g = 0; g < b.groups; ++g) {
                const F8 x = _mm256_max_ps(light[0][g], zero), y = _mm256_max_ps(light[1][g], zero), z = _mm256_max_ps(light[2][g], zero);
                F8 v = add(add(add(base, mul(m0, x)), mul(m1, y)), mul(m2, z));
                if constexpr (kGiven) v = mul(v, given[k][g]);
                if constexpr (kChameleon) v = mul(v, tint(k, g));
                if constexpr (kLate) v = add(least, v);
                if constexpr (kTinted) v = mul(v, constant(c, 63, k));
                v = _mm256_min_ps(v, most);
                if ((kSkinned && S.least) || kTinted) v = _mm256_max_ps(v, least);
                b.colour[k][g] = v;
            }
        }
        if constexpr (highlights(S.colour))
            for (unsigned g = 0; g < b.groups; ++g) {
                F8 v = least;
                for (unsigned k = 0; k < 3; ++k) {
                    const F8 s = _mm256_max_ps(shine(k, g), zero), s2 = mul(s, s), s4 = mul(s2, s2), part = mul(splat(r.vf[9 + k].w[3]), mul(s4, s4));
                    v = kLate && !k ? part : add(v, part);
                }
                if constexpr (kGiven) v = mul(v, given[3][g]);
                if constexpr (kChameleon) v = mul(v, tint(3, g));
                if constexpr (kLate) v = add(splat(kInteger + 1.0f), v);
                b.colour[3][g] = _mm256_min_ps(v, most);
            }
    }

    if constexpr (S.late && kFogged && kClips && !kSkinned)
        for (unsigned g = 0; g < b.groups; ++g) q[g] = reciprocal(_mm256_loadu_ps(length.v + g * 8 + 1));
    if constexpr (S.texture == Texture::sphere) {
        for (unsigned k = 0; k < 2; ++k)
            for (unsigned g = 0; g < b.groups; ++g) b.st[k][g] = mul(add(mul(sphere[k][g], half), half), q[g]);
    } else if constexpr (S.texture == Texture::projected) {
        for (unsigned k = 0; k < 2; ++k) {
            const F8 m0 = splat(r.vf[23].w[k]), m1 = splat(r.vf[24].w[k]), m2 = splat(r.vf[30].w[k]), m3 = splat(r.vf[31].w[k]);
            for (unsigned g = 0; g < b.groups; ++g) b.st[k][g] = mul(add(add(add(mul(m0, pos[0][g]), mul(m1, pos[1][g])), mul(m2, pos[2][g])), m3), q[g]);
        }
    } else if constexpr (S.texture == Texture::given || S.texture == Texture::transformed) {
        const F8 size = constant(c, kQuant, 2);
        F8 m[3][2];
        if constexpr (S.texture == Texture::transformed)
            for (unsigned k = 0; k < 2; ++k) m[0][k] = splat(r.vf[23].w[k]), m[1][k] = splat(r.vf[24].w[k]), m[2][k] = splat(r.vf[30].w[k]);
        for (unsigned g = 0; g < b.groups; ++g) {
            I8 u, v, unused;
            columns3(at(c, coordinates + g * 8), u, v, unused);
            F8 s = number(u), t = number(v);
            if constexpr (!S.floats) s = mul(s, size), t = mul(t, size);
            if constexpr (S.texture == Texture::transformed) {
                for (unsigned k = 0; k < 2; ++k) b.st[k][g] = mul(add(add(mul(m[0][k], s), mul(m[1][k], t)), m[2][k]), q[g]);
            } else {
                b.st[0][g] = mul(s, q[g]), b.st[1][g] = mul(t, q[g]);
            }
        }
    } else if constexpr (shades(S.texture)) {
        for (unsigned g = 0; g < b.groups; ++g) {
            b.st[0][g] = mul(S.texture == Texture::shade_eye ? facing(g) : light[0][g], q[g]);
            b.st[1][g] = mul(shine(0, g), q[g]);
        }
    } else if constexpr (S.texture == Texture::refract) {
        // where the vertex is on the screen, before the scale of the viewport
        const F8 strength = per_unit;
        for (unsigned k = 0; k < 2; ++k)
            for (unsigned g = 0; g < b.groups; ++g) {
                F8 at_screen = b.clip[k][g];
                if constexpr (!kSkinned && !kClips)
                    at_screen = add(add(add(mul(constant(c, kClipMatrix, k), pos[0][g]), mul(constant(c, kClipMatrix + 1, k), pos[1][g])), mul(constant(c, kClipMatrix + 2, k), pos[2][g])), constant(c, kClipMatrix + 3, k));
                at_screen = mul(at_screen, q[g]);
                if (k) at_screen = sub(zero, at_screen);
                F8 v = mul(sub(zero, eye[k][g]), half);
                for (unsigned j = 0; j < 3; ++j) v = sub(v, mul(normal[k][g], mul(sub(zero, eye[j][g]), normal[j][g])));
                if constexpr (S.divided) v = add(v, half);
                b.st[k][g] = add(mul(v, strength), add(half, mul(at_screen, half)));
                if constexpr (S.divided) b.st[k][g] = mul(b.st[k][g], q[g]);
            }
        if constexpr (!S.divided)
            for (unsigned g = 0; g < b.groups; ++g) q[g] = one;
    } else {
        for (unsigned k = 0; k < 2; ++k)
            for (unsigned g = 0; g < b.groups; ++g) {
                const unsigned lane = k && S.texture == Texture::reflect_xz ? 2 : k;
                const F8 e = eye[lane][g], m = normal[lane][g];
                F8 v;
                if constexpr (S.texture == Texture::reflect_down || S.texture == Texture::reflect_in) {
                    const bool over = k && S.texture == Texture::reflect_down;
                    const F8 to = over ? sub(zero, e) : e, by = over ? sub(zero, m) : m;
                    v = add(half, mul(to, half));
                    for (unsigned j = 0; j < 3; ++j) v = sub(v, mul(by, mul(normal[j][g], eye[j][g])));
                } else {
                    v = sub(half, mul(e, half));
                    for (unsigned j = 0; j < 3; ++j) v = add(v, mul(m, mul(normal[j][g], eye[j][g])));
                    if (k && S.texture == Texture::reflect_up) v = sub(one, v);
                }
                b.st[k][g] = mul(v, q[g]);
            }
    }
}
template <Shape S, bool kSkinned, bool kClips, bool kFogged>
__attribute__((noinline)) bool strip(Call &c, Batch &b) {
    constexpr std::uint32_t kBehind = S.behind >> ((kSkinned * 4 + kFogged * 2 + kClips) * 4) & 7u;
    Row q;
    shade<S, kSkinned, kClips, kFogged>(c, b, q);
    if (b.flags & kFlagCull) {
        const std::uint32_t behind = b.adc.v[b.n];
        cull(b, kSkinned && !kClips && !kFogged ? 0x8001u : 0x8000u);
        b.adc.v[b.n] = behind;
    }
    write(c, b, b.out, b.st, b.colour, splat(1.0f), q, kBehind);
    if constexpr (kClips) clip_history(c, b);
    else if constexpr (kSkinned) store_u32(at(c, kHistory) + 12, 0), store_u32(at(c, kHistory + 2) + 12, 0);
    return true;
}

// ---- The modules of two passes: the same vertices with two textures, as two packets (the second kSecond quadwords behind the first),
// with a packet of the object's own before each and after both.
constexpr std::uint32_t kSecond = 49, kStateOne = 50, kStateTwo = 54;
void kick_pair(Call &c, const Batch &b) {
    for (const std::uint32_t packet : {kStateOne, b.out, kStateTwo, b.out + kSecond, kStateOne}) ps2::vu1native::kick(c, packet);
}

// How a loop that clips goes about the triangles to cut. All but one send the two packets first and go over the vertices once more; what
// they then write next to a position that is not to be drawn comes too late for the packets, but stays in data memory.
enum class After : std::uint32_t {
    before,    // as in the modules of one pass: before the packets are sent
    nothing,
    word,      // 0x8FF0
    last_fog,  // the bit and the fog of the batch's last vertex
};
struct Pair {
    Shape first, second;
    bool culls_second = true;  // triangles that face away are left out of the second packet too
};

// `goes_on`: the second time over the vertices starts with the codes of the batch's last two.
void cut_pair(Call &c, Batch &b, After after, bool goes_on, unsigned from, unsigned to) {
    store_u32(at(c, kHistory) + 12, 0), store_u32(at(c, kHistory + 2) + 12, 0);
    const std::uint32_t n = b.n;
    IntRow codes;
    I8 any = _mm256_setzero_si256();
    for (unsigned g = 0; g < b.groups; ++g) {
        codes[g] = clip_codes(b.clip[0][g], b.clip[1][g], b.clip[2][g], b.clip[3][g]);
        any = _mm256_or_si256(any, codes[g]);
    }
    const auto put_corner = [&](std::uint32_t q, unsigned i) {
        for (unsigned k = 0; k < 4; ++k) std::memcpy(at(c, q) + k * 4, &b.clip[k].v[i], 4);
    };
    if (!_mm256_testz_si256(any, any)) {
        const std::uint32_t old[2] = {clip_code(at(c, kHistory - 1)), clip_code(at(c, kHistory + 1))};
        const std::uint32_t late = after == After::word ? 0x8FF0u : 0x8000u + (b.adc.v[n - 1] & 0x7FFFu);
        std::uint32_t one = goes_on ? codes.v[n - 2] : 0, two = goes_on ? codes.v[n - 1] : 0;
        if (from) one = from > 1 ? codes.v[from - 2] : 0, two = codes.v[from - 1];
        for (unsigned i = from; i < to; ++i) {
            const std::uint32_t seen = one | two | codes.v[i];
            one = two, two = codes.v[i];
            if (!seen || (word(c, b.first + i, 3) & 0x8000u)) continue;
            // (after this test the flags are those of the triangle's own corners)
            const std::uint32_t a = i >= 2 ? codes.v[i - 2] : old[i], z = i >= 1 ? codes.v[i - 1] : old[1];
            one = z;
            if (!(a & z & codes.v[i] & 63u) && (b.flags & kFlagClipCut)) {
                if (i >= 1) put_corner(i & 1u ? kHistory - 1 : kHistory + 1, i - 1);
                if (i >= 2) put_corner(i & 1u ? kHistory + 1 : kHistory - 1, i - 2);
                put_corner(kHistory + 3, i);
                store_u32(at(c, kHistory + 4) + 4, i & 1u ? 1u : 0xFFFFu);
                store_u32(at(c, kHistory + 4), b.out + 4 + i * 3);
                clip_triangle(c);
                ps2::vu1native::kick(c, kStateTwo);
                store_u32(at(c, kHistory + 4), b.out + kSecond + 4 + i * 3);
                clip_triangle(c);
                ps2::vu1native::kick(c, kStateOne);
            }
            if (after == After::word || after == After::last_fog)
                for (const std::uint32_t out : {b.out, b.out + kSecond}) store_u32(at(c, out + 3 + i * 3) + 12, late);
        }
    }
    for (unsigned i = to - (to < 2 ? to : 2); i < to; ++i) put_corner(i & 1u ? kHistory + 1 : kHistory - 1, i);
}

template <const Pair &P, bool kSkinned, bool kClips, bool kFogged>
__attribute__((noinline)) bool strip_pair(Call &c, Batch &b) {
    constexpr After kAfter = kSkinned ? kFogged ? After::before : After::word : kFogged ? After::last_fog : After::nothing;
    constexpr std::uint32_t kBit = kSkinned && !kClips && !kFogged ? 0x8001u : 0x8000u;
    Batch other;
    other.n = b.n, other.groups = b.groups, other.flags = b.flags, other.first = b.first, other.out = b.out + kSecond;
    Row q, q2;
    shade<P.first, kSkinned, kClips, kFogged>(c, b, q);
    shade<P.second, kSkinned, kClips, kFogged>(c, other, q2);
    const F8 one = splat(1.0f);
    const std::uint32_t last = b.adc.v[b.n - 1];
    if (b.flags & kFlagCull) {
        cull(b, kBit);
        if (P.culls_second) cull(other, kBit);
    }
    const auto send = [&] {
        write(c, b, b.out, b.st, b.colour, one, q);
        write(c, other, other.out, other.st, other.colour, one, q2);
    };
    unsigned done = 0;
    if constexpr (kClips && kAfter == After::before) {
        // The first two vertices always have the "no triangle" bit. If one had not, the clipper would read what lies before the packet:
        // for the second packet that is the first one, as far as it is written by then.
        const std::uint32_t n = b.n, groups = b.groups;
        for (; done < 2 && !(word(c, b.first, 3) & word(c, b.first + 1, 3) & 0x8000u); ++done) {
            b.n = other.n = done + 1, b.groups = other.groups = 1;
            send();
            b.n = other.n = n, b.groups = other.groups = groups;
            cut_pair(c, b, kAfter, false, done, done + 1);
        }
    }
    send();
    b.adc.v[b.n - 1] = last;
    if constexpr (kClips && kAfter == After::before) cut_pair(c, b, kAfter, false, done, b.n);
    else if constexpr (kSkinned && !kClips) store_u32(at(c, kHistory) + 12, 0), store_u32(at(c, kHistory + 2) + 12, 0);
    kick_pair(c, b);
    if constexpr (kClips && kAfter != After::before) cut_pair(c, b, kAfter, !kFogged, 0, b.n);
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
    void (*start)(Call &) = nullptr;  // what the start of the module puts into registers
    bool two = false;                 // two packets, which the loops send themselves
    bool any_flag_is_fog = false;     // the start tests the flags one instruction too early: any of them chooses the fog
    std::uint32_t bare[2] = {};       // a module without code for bones: where an object with bones waits, without and with fog. Its
                                      // batches draw nothing; each only sends the packet the clipper sends too
};

// The start of a module (0x1580, reached through the stub at 0x1530 with an object's first batch): from the registers the prologue
// left to those the loops read.
enum Start : unsigned {
    kFogAt5 = 1, kFogAt6 = 2,                          // the fog's limits in w of two registers, from this one on
    kLitTo19 = 4, kLitTo22 = 8,                        // the limits of a lit colour: vf8.z, and vf19.z or vf22.z
    kLightScaled = 0x10, kLightTinted = 0x20,          // the light's colours times the object's (and the shader's)
    kLightSmall = 0x40,                                // the light's colours over 128
    kHighlights = 0x80,                                // and their alpha times the highlight's strength
    kColourAt7 = 0x100, kColourAt8 = 0x200,            // a constant colour
    kAmbientAt7 = 0x400, kTintAt7 = 0x800,
    kSphere = 0x1000, kScaledMatrix = 0x2000,          // the texture's matrix times the scale of what goes through it
    kProjected = 0x40000,
    kUnit = 0x4000, kUnitOnes = 0x8000,                // 1 / the scale of the normals
    kRefract = 0x10000, kTwoColours = 0x20000,         // chameleon: one colour and the way to the other, kept in data memory
};
template <unsigned kWhat>
__attribute__((noinline)) void start(Call &c) {
    using ps2::Reg128;
    auto &vf = c.r.vf;
    const auto get = [](const Reg128 &v) { return clean(_mm_loadu_ps(reinterpret_cast<const float *>(&v))); };
    const auto put = [](Reg128 &to, __m128 v) { _mm_storeu_ps(reinterpret_cast<float *>(&to), v); };
    const auto lane = [](__m128 v, unsigned k) { alignas(16) float f[4]; _mm_store_ps(f, v); return as_bits(f[k]); };
    const __m128 integer = _mm_set1_ps(kInteger);
    if (kWhat & (kFogAt5 | kFogAt6)) {
        const unsigned at5 = kWhat & kFogAt5 ? 5 : 6;
        vf[at5].w[3] = as_bits(kFog), vf[at5 + 1].w[3] = as_bits(kFog + 255.0f);
    }
    if (kWhat & (kLitTo19 | kLitTo22)) vf[8].w[2] = as_bits(kInteger), vf[kWhat & kLitTo19 ? 19 : 22].w[2] = as_bits(kInteger + 255.0f);
    if (kWhat & (kLightScaled | kLightTinted | kLightSmall)) {
        __m128 by = kWhat & kLightSmall ? _mm_set1_ps(0.0078125f) : quad(c, 65);
        if (kWhat & kLightScaled) by = _mm_mul_ps(by, quad(c, 63));
        if (kWhat & kLightScaled && kWhat & kLightSmall) by = _mm_mul_ps(_mm_mul_ps(quad(c, 65), quad(c, 63)), _mm_set1_ps(0.0078125f));
        const float strength = as_float(lane(quad(c, 66), 3));
        for (unsigned i = 9; i <= 12; ++i) {
            const __m128 v = _mm_mul_ps(get(vf[i]), by);
            const __m128 all = kWhat & kTwoColours && kWhat & kLightScaled ? _mm_mul_ps(get(vf[i]), _mm_mul_ps(by, _mm_set1_ps(strength))) : _mm_mul_ps(v, _mm_set1_ps(strength));
            const std::uint32_t w = lane(all, 3), old = vf[i].w[3];
            put(vf[i], v);
            if (kWhat & kHighlights) vf[i].w[3] = i < 12 ? w : old;
        }
    }
    if (kWhat & kColourAt7) put(vf[7], _mm_add_ps(quad(c, 67), integer));
    if (kWhat & kColourAt8) put(vf[8], _mm_add_ps(quad(c, 67), integer));
    if (kWhat & kAmbientAt7) put(vf[7], _mm_add_ps(get(vf[12]), integer));
    if (kWhat & kTintAt7) put(vf[7], _mm_mul_ps(quad(c, 65), quad(c, 63)));
    if (kWhat & kTwoColours) {
        const __m128 by = _mm_castsi128_ps(_mm_set1_epi32(0x3B808083)), one = clean(_mm_mul_ps(quad(c, 68), by)), other = clean(_mm_mul_ps(quad(c, 67), by));
        _mm_storeu_ps(reinterpret_cast<float *>(at(c, kTint + 1)), one);
        _mm_storeu_ps(reinterpret_cast<float *>(at(c, kTint)), _mm_sub_ps(other, one));
    }
    if (kWhat & kProjected && word(c, kFlags, 0) & 0x2000u) {
        // the texture's matrix is for the world: with the object's own matrix (0 to 3) before it
        const __m128 rows[4] = {get(vf[23]), get(vf[24]), get(vf[30]), get(vf[31])};
        for (unsigned i = 0; i < 4; ++i) {
            const __m128 m = quad(c, i);
            __m128 v = _mm_mul_ps(rows[0], _mm_shuffle_ps(m, m, 0x00));
            v = _mm_add_ps(v, _mm_mul_ps(rows[1], _mm_shuffle_ps(m, m, 0x55)));
            v = _mm_add_ps(v, _mm_mul_ps(rows[2], _mm_shuffle_ps(m, m, 0xAA)));
            v = _mm_add_ps(v, _mm_mul_ps(rows[3], _mm_shuffle_ps(m, m, 0xFF)));
            Reg128 &to = vf[i == 0 ? 23 : i == 1 ? 24 : i == 2 ? 30 : 31];
            to.w[0] = lane(v, 0), to.w[1] = lane(v, 1);
        }
    }
    if (kWhat & (kSphere | kScaledMatrix)) {
        const __m128 by = _mm_set1_ps(as_float(lane(quad(c, kQuant), kWhat & kSphere ? 1 : 0)));
        for (const unsigned i : {kWhat & kSphere ? 19u : 23u, kWhat & kSphere ? 20u : 24u, kWhat & kSphere ? 21u : 30u}) {
            const __m128 v = _mm_mul_ps(get(vf[i]), by);
            vf[i].w[0] = lane(v, 0), vf[i].w[1] = lane(v, 1);
        }
    }
    if (kWhat & kUnit) vf[7].w[3] = lane(clean(_mm_div_ps(_mm_set1_ps(1.0f), quad(c, kQuant))), 1);
    if (kWhat & kUnitOnes) vf[18].w[0] = vf[18].w[1] = as_bits(1.0f);
    if (kWhat & kRefract) {
        vf[7].w[3] = lane(_mm_mul_ps(_mm_sub_ps(_mm_setzero_ps(), quad(c, 66)), _mm_set1_ps(0.5f)), 0);
        for (unsigned k = 0; k < 4; ++k) vf[8].w[k] = as_bits(kInteger + (k == 3 ? 129.0f : 128.0f));
    }
}

constexpr std::uint32_t kStub = 0x1530;  // where the prologue stops: the first batch goes from here to the module's start

bool draw(Call &c, const Family &f, const Path &p, bool skinned) {
    Batch b;
    const std::uint32_t to = skinned ? 99 : 215;
    if (!p.resume || !open_batch(c, b, (word(c, kPass, 0) & 1u) ? f.arrays + 1 : f.arrays, to, f.two ? kSecond : 0)) return false;
    if (f.two && 1 + b.n * 3 > kSecond) return false;
    {
        const VuFloat mode;
        if (c.pc == kStub && f.start) {
            const Vu0Regs before = c.r;
            f.start(c);
            if (!p.loop(c, b)) {
                c.r = before;
                return false;
            }
        } else if (!p.loop(c, b)) {
            return false;
        }
    }
    c.r.tpc = p.resume;
    if (!f.two) ps2::vu1native::kick(c, b.out);
    return true;
}
bool fogged(Call &c, const Family &f) { return (word(c, kFlags, 0) & (f.any_flag_is_fog ? 0xFFFFu : kFlagFog)) != 0; }
const Path &chosen(Call &c, const Family &f, bool &skinned) {
    skinned = static_cast<std::int16_t>(word(c, kBones, 3)) > 0;
    return f.path[skinned][fogged(c, f)][word(c, kFlags, 0) & kFlagClip ? 1 : 0];
}

bool bare(Call &c, std::uint32_t resume) {
    c.r.tpc = resume;
    ps2::vu1native::kick(c, 35);
    return true;
}

bool run_family(Call &c, const Family &f) {
    bool skinned;
    if (c.pc == kStub) {
        if (!f.start) return false;
        const Path &now = chosen(c, f, skinned);
        if (skinned && f.bare[0]) {
            const VuFloat mode;
            f.start(c);
            return bare(c, f.bare[fogged(c, f)]);
        }
        return draw(c, f, now, skinned);
    }
    if (c.pc == f.bare[0] || c.pc == f.bare[1]) return bare(c, c.pc);
    for (unsigned s = 0; s < 2; ++s)
        for (unsigned k = 0; k < 4; ++k) {
            const Path &p = f.path[s][k >> 1][k & 1];
            if (!p.resume || p.resume != c.pc) continue;
            if (!s) return draw(c, f, p, false);
            const Path &now = chosen(c, f, skinned);  // these loops choose again every time
            return draw(c, f, now, skinned);
        }
    return false;
}

// The loops of a module, with the places where they wait for the next batch in the order of Family::path.
template <Shape S, bool kBonesToo = true>
constexpr Family family(const std::uint32_t (&at)[8], std::uint32_t arrays, void (*start_of_it)(Call &), bool any_flag_is_fog = false) {
    Family f{{{{{at[0], strip<S, false, false, false>}, {at[1], strip<S, false, true, false>}}, {{at[2], strip<S, false, false, true>}, {at[3], strip<S, false, true, true>}}}, {}}, arrays, start_of_it, false, any_flag_is_fog};
    if constexpr (kBonesToo) {
        f.path[1][0][0] = {at[4], strip<S, true, false, false>}, f.path[1][0][1] = {at[5], strip<S, true, true, false>};
        f.path[1][1][0] = {at[6], strip<S, true, false, true>}, f.path[1][1][1] = {at[7], strip<S, true, true, true>};
    }
    return f;
}

constexpr Family without_bones(Family f, std::uint32_t bare, std::uint32_t bare_fog) {
    f.bare[0] = bare, f.bare[1] = bare_fog;
    return f;
}

template <const Pair &P, bool kFog = true, bool kBonesToo = true>
constexpr Family pair_family(const std::uint32_t (&at)[8], std::uint32_t arrays, void (*start_of_it)(Call &)) {
    Family f{{{{{at[0], strip_pair<P, false, false, false>}, {at[1], strip_pair<P, false, true, false>}}, {{at[2], strip_pair<P, false, false, kFog>}, {at[3], strip_pair<P, false, true, kFog>}}}, {}}, arrays, start_of_it, true};
    if constexpr (kBonesToo) {
        f.path[1][0][0] = {at[4], strip_pair<P, true, false, false>}, f.path[1][0][1] = {at[5], strip_pair<P, true, true, false>};
        f.path[1][1][0] = {at[6], strip_pair<P, true, false, kFog>}, f.path[1][1][1] = {at[7], strip_pair<P, true, true, kFog>};
    }
    return f;
}

// ---- The modules, by the engine's names for them (Vu1Strip...).
constexpr Family kPrelit = family<Shape{.colour = Colour::given, .behind = 0x60006}>({0x28D0, 0x25E0, 0x1C20, 0x1848, 0x2DF0, 0x2B68, 0x2388, 0x1EE8}, 4, start<kFogAt5>);
constexpr Family kPrelitUncompressed = without_bones(family<Shape{.colour = Colour::given, .floats = true}, false>({0x21E0, 0x1EE8, 0x1C70, 0x1838, 0x0000, 0x0000, 0x0000, 0x0000}, 4, start<kFogAt5>), 0x2210, 0x1CA0);
constexpr Family kPrelitScaled = without_bones(family<Shape{.colour = Colour::scaled, .behind = 0x4}, false>({0x21F8, 0x1F00, 0x1C68, 0x1878, 0x0000, 0x0000, 0x0000, 0x0000}, 4, start<kFogAt5 | kTintAt7>), 0x2228, 0x1C98);
constexpr Family kPrelitTexTransform = family<Shape{Colour::given, Texture::transformed}>({0x29D8, 0x2698, 0x1CF8, 0x1860, 0x2F28, 0x2C80, 0x2448, 0x1FC8}, 4, start<kFogAt5>);
constexpr Family kPrelitScaledTexTransform = family<Shape{.colour = Colour::scaled, .texture = Texture::transformed, .behind = 0x3000000}>({0x2B20, 0x27A0, 0x1D50, 0x1880, 0x3070, 0x2DD0, 0x2548, 0x2028}, 4, start<kFogAt5 | kTintAt7>);
constexpr Family kPrelitReflXYEnvmap = without_bones(family<Shape{.colour = Colour::given, .texture = Texture::reflect_xy, .ahead = true}, false>({0x22A0, 0x1F08, 0x1C50, 0x1850, 0x0000, 0x0000, 0x0000, 0x0000}, 4, start<kFogAt5>), 0x22D0, 0x1C80);
constexpr Family kPrelitReflXZEnvmap = without_bones(family<Shape{.colour = Colour::given, .texture = Texture::reflect_xz, .ahead = true}, false>({0x22A0, 0x1F20, 0x1C50, 0x1848, 0x0000, 0x0000, 0x0000, 0x0000}, 4, start<kFogAt5>), 0x22D0, 0x1C80);
constexpr Family kAmbient = family<Shape{.colour = Colour::constant, .behind = 0x60000}>({0x2900, 0x2580, 0x1C20, 0x1858, 0x2E00, 0x2B88, 0x2340, 0x1EC8}, 3, start<kFogAt5 | kAmbientAt7>);
constexpr Family kAmbientReflEnvmap = family<Shape{.colour = Colour::constant, .texture = Texture::reflect_up, .ahead = true}>({0x28E0, 0x24E0, 0x1C68, 0x1858, 0x2F20, 0x2B90, 0x2278, 0x1F30}, 2, start<kFogAt5 | kAmbientAt7>);
constexpr Family kConstantColor = family<Shape{Colour::constant}>({0x26C8, 0x2400, 0x1BA0, 0x1860, 0x2B98, 0x2950, 0x21C0, 0x1E48}, 3, start<kFogAt5 | kColourAt7>);
constexpr Family kConstantColorTexTransform = family<Shape{.colour = Colour::constant, .texture = Texture::transformed, .behind = 0x60000}>({0x2A28, 0x2690, 0x1D00, 0x1870, 0x2F38, 0x2CC0, 0x2440, 0x1FC0}, 3, start<kFogAt5 | kColourAt7>);
constexpr Family kConstantColorTexTransformUncompressed = without_bones(family<Shape{.colour = Colour::constant, .texture = Texture::transformed, .floats = true, .behind = 0x6}, false>({0x2200, 0x1EE8, 0x1C78, 0x1850, 0x0000, 0x0000, 0x0000, 0x0000}, 3, start<kFogAt5 | kColourAt7>), 0x2230, 0x1CA8);
constexpr Family kConstantColorProjtex = without_bones(family<Shape{.colour = Colour::constant, .texture = Texture::projected, .colour_at = 8}, false>({0x2248, 0x1F08, 0x1CE0, 0x18D8, 0x0000, 0x0000, 0x0000, 0x0000}, 1, start<kFogAt6 | kColourAt8 | kProjected | kScaledMatrix>), 0x2278, 0x1D10);
constexpr Family kConstantColorProjtexUncompressed = without_bones(family<Shape{.colour = Colour::constant, .texture = Texture::projected, .floats = true, .colour_at = 8, .behind = 0x6}, false>({0x21B8, 0x1EE0, 0x1CB8, 0x18C0, 0x0000, 0x0000, 0x0000, 0x0000}, 1, start<kFogAt6 | kColourAt8 | kProjected>, true), 0x21E8, 0x1CE8);
constexpr Family kConstantColorReflEnvmap = family<Shape{.colour = Colour::constant, .texture = Texture::reflect_up, .ahead = true}>({0x28E8, 0x24E8, 0x1C70, 0x1860, 0x2F28, 0x2B98, 0x2280, 0x1F38}, 2, start<kFogAt5 | kColourAt7>);
constexpr Family kConstantColorReflEnvmapUncompressed = family<Shape{.colour = Colour::constant, .texture = Texture::reflect_down, .ahead = true}>({0x2808, 0x24D0, 0x1B68, 0x1860, 0x2E20, 0x2AB0, 0x2258, 0x1E30}, 2, start<kFogAt5 | kColourAt7>);
constexpr Family kDiffuse = family<Shape{.colour = Colour::lit, .least = true}>({0x2BF8, 0x2798, 0x1D18, 0x1888, 0x31B8, 0x2EC8, 0x2518, 0x2020}, 3, start<kFogAt5 | kLitTo19>);
constexpr Family kDiffuseUncompressed = family<Shape{.colour = Colour::lit, .floats = true, .least = true}>({0x2B60, 0x2790, 0x1D68, 0x1880, 0x3108, 0x2E28, 0x2530, 0x2058}, 3, start<kFogAt5 | kLitTo19>);
constexpr Family kDiffuseTexTransform = family<Shape{.colour = Colour::lit, .texture = Texture::transformed, .least = true}>({0x2A90, 0x2690, 0x1C90, 0x18B0, 0x3090, 0x2D70, 0x23F0, 0x1FB8}, 3, start<kFogAt5 | kLitTo19>);
constexpr Family kDiffuseScaled = family<Shape{Colour::lit}>({0x2C00, 0x27A0, 0x1D38, 0x18A8, 0x31B8, 0x2ED0, 0x2520, 0x2040}, 3, start<kFogAt5 | kLitTo19 | kLightScaled>);
constexpr Family kDiffuseScaledTexTransform = family<Shape{Colour::lit, Texture::transformed}>({0x2BA0, 0x27A0, 0x1CB0, 0x18D0, 0x3188, 0x2E80, 0x2500, 0x1FD8}, 3, start<kFogAt5 | kLitTo19 | kLightScaled>);
constexpr Family kSpecularMap = family<Shape{.colour = Colour::lit, .texture = Texture::sphere, .behind = 0x40000}>({0x2A48, 0x2688, 0x1C38, 0x18A0, 0x3010, 0x2CF8, 0x2448, 0x1F30}, 2, start<kFogAt5 | kLitTo22 | kLightScaled | kSphere>);
constexpr Family kBrdfShadingNL = family<Shape{.colour = Colour::lit, .texture = Texture::shade_light, .ahead = true}>({0x2C70, 0x2838, 0x1D60, 0x18F8, 0x3380, 0x2FA0, 0x2570, 0x20B8}, 2, start<kFogAt5 | kLitTo19 | kLightScaled | kUnit | kUnitOnes>);
constexpr Family kBrdfShadingNE = family<Shape{.colour = Colour::lit, .texture = Texture::shade_eye, .ahead = true}>({0x2D88, 0x2888, 0x1D70, 0x1910, 0x34E8, 0x30E0, 0x25A8, 0x20E0}, 2, start<kFogAt5 | kLitTo19 | kLightScaled | kUnit | kUnitOnes>);
constexpr Family kRefraction = family<Shape{.colour = Colour::constant, .texture = Texture::refract, .ahead = true, .colour_at = 8}>({0x2BD8, 0x26B8, 0x1CC8, 0x18A8, 0x3230, 0x2EB0, 0x2420, 0x1FD0}, 2, start<kFogAt5 | kRefract>);
constexpr Family kSpecular = family<Shape{.colour = Colour::specular, .ahead = true}>({0x30D8, 0x2B00, 0x1EA8, 0x19A0, 0x3898, 0x3450, 0x2798, 0x2248}, 3, start<kFogAt5 | kLitTo19 | kLightScaled | kHighlights | kUnit>);
constexpr Family kSpecularAndPrelitScaled = family<Shape{.colour = Colour::specular_given, .ahead = true, .late = true}>({0x3298, 0x2D50, 0x2088, 0x19B8, 0x3AA8, 0x3620, 0x29E0, 0x2440}, 4, start<kFogAt5 | kLitTo19 | kLightScaled | kLightSmall | kHighlights | kUnit>);
constexpr Family kChameleon = family<Shape{.colour = Colour::chameleon, .ahead = true, .behind = 0x5}>({0x3260, 0x2C68, 0x1F48, 0x19E8, 0x3AC8, 0x3628, 0x28F0, 0x2330}, 3, start<kFogAt5 | kLitTo19 | kLightScaled | kHighlights | kUnit | kTwoColours>);
constexpr Family kChameleonPrelit = family<Shape{.colour = Colour::chameleon_given, .ahead = true, .one_set = true}>({0x3298, 0x2C28, 0x1F20, 0x19B8, 0x3B28, 0x3658, 0x28C8, 0x2308}, 4, start<kFogAt5 | kLitTo19 | kLightSmall | kHighlights | kUnit | kTwoColours>);

// A debugging aid of the engine: every object in the colour of the loop that draws it. The fog has loops of its own here too, but no fog.
constexpr Family kColourCoded = family<Shape{.colour = Colour::constant, .behind = 0x60600, .no_fog = true}>({0x2788, 0x2408, 0x1BC8, 0x1880, 0x2C88, 0x2A10, 0x21C8, 0x1E38}, 3, [](Call &c) {
    const std::uint32_t flags = word(c, kFlags, 0);
    const bool clips = flags & kFlagClip;
    const float dark = flags & kFlagFog ? 0.5f : 1.0f, colour[4] = {(clips ? 128.0f : 64.0f) * dark, (clips ? 64.0f : 128.0f) * dark, 64.0f, 128.0f};
    for (unsigned k = 0; k < 4; ++k) c.r.vf[7].w[k] = as_bits(colour[k] + kInteger);
});

template <const Family &kFamily>
bool run(Call &c) {
    return run_family(c, kFamily);
}

// ---- Vu1SkyUntextured: x and y of a flat grid, a colour per vertex; the place of the texture coordinates in the packet stays as it is.
// The loop that clips writes the word of a triangle not to be drawn too early: the position goes over it, so the strip draws it too.
template <bool kClips>
__attribute__((noinline)) bool sky(Call &c, Batch &b) {
    Row pos[3], q;
    IntRow dropped;
    for (unsigned g = 0; g < b.groups; ++g) {
        I8 x, y, unused;
        columns3(at(c, b.first + g * 8), x, y, unused);
        pos[0][g] = to_float(x), pos[1][g] = to_float(y), pos[2][g] = _mm256_setzero_ps();
        b.adc[g] = dropped[g] = _mm256_set1_epi32(255 * 16);
    }
    transform(c, b, pos, kClips);
    if constexpr (kClips) clip_test(c, b, dropped.v);
    project(c, b, q, kClips, false);
    std::memcpy(at(c, b.out), at(c, b.first - 1), 16);
    std::uint8_t *p = at(c, b.out + 1);
    std::uint32_t stale[kMost];
    if constexpr (kClips)
        for (unsigned j = 0; j < b.cuts; ++j) stale[b.cut[j]] = word(c, b.out + 3 + b.cut[j] * 3, 3);
    for (unsigned i = 0; i < b.n; ++i, p += 48) {
        const std::uint32_t v[4] = {b.xyz[0].v[i], b.xyz[1].v[i], b.xyz[2].v[i], b.adc.v[i]};
        std::memcpy(p + 16, at(c, b.first + b.n * 3 + i), 16);
        std::memcpy(p + 32, v, 16);
    }
    if constexpr (kClips) clip_history(c, b, stale);
    return true;
}
// (the fog's flag means nothing to the sky and to the modules below)
constexpr Family no_fog_family(const Path &whole, const Path &clips, std::uint32_t arrays, void (*start_of_it)(Call &), std::uint32_t bare) {
    return without_bones(Family{{{{whole, clips}, {whole, clips}}, {}}, arrays, start_of_it}, bare, bare);
}
constexpr Family kSky = no_fog_family({0x1A00, sky<false>}, {0x1760, sky<true>}, 4, [](Call &) {}, 0x1A30);
bool run_sky(Call &c) { return run_family(c, kSky); }

// ---- Vu1WakeFroth, Vu1WaterFoam, Vu1RainSimulation: triangles that fly by themselves: a place, a speed and a time of birth per vertex.
enum class Drops { wake, foam, rain };
template <Drops kWhat, bool kClips>
__attribute__((noinline)) bool froth(Call &c, Batch &b) {
    constexpr bool kFoam = kWhat == Drops::foam, kWake = kWhat == Drops::wake;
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
            if constexpr (kWake) to = sub(to, mul(mul(v3, t), splat(0x3C54FDF4u)));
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
            const F8 left = add(sub(zero, t), life);
            gone = kWake ? _mm256_or_ps(gone, left) : left;
            if constexpr (!kWake) alpha = _mm256_min_ps(alpha, mul(left, splat(200.0f)));
        }
        b.colour[3][g] = _mm256_castsi256_ps(to_int(_mm256_max_ps(alpha, zero), 1.0f));
        const I8 hidden = _mm256_and_si256(_mm256_srai_epi32(_mm256_castps_si256(gone), 31), _mm256_set1_epi32(256));
        const I8 word = _mm256_sub_epi32(p[3], hidden), full = _mm256_set1_epi32(4080);
        b.adc[g] = kClips ? _mm256_add_epi32(_mm256_and_si256(word, _mm256_set1_epi32(0x8000)), full) : _mm256_and_si256(_mm256_or_si256(word, full), _mm256_set1_epi32(0xFFFF));
        dropped[g] = _mm256_set1_epi32(0x8000 + 4080);
    }
    transform(c, b, pos, kClips);
    if constexpr (kClips) clip_test(c, b, dropped.v);
    project(c, b, q, kClips, false);
    for (unsigned g = 0; g < b.groups; ++g) {
        I8 u, v, unused;
        columns3(at(c, coordinates + g * 8), u, v, unused);
        b.st[0][g] = mul(mul(to_float(u), size), q[g]), b.st[1][g] = mul(mul(to_float(v), size), q[g]);
    }
    if (b.flags & kFlagCull) cull(b, 0x8000u);
    write(c, b, b.out, b.st, b.colour, one, q);
    if constexpr (kClips) clip_history(c, b);
    return true;
}
// What the module's start reads: the time, the forces and how long one lives, and the size of the texture.
template <Drops kWhat>
void froth_start(Call &c) {
    auto &vf = c.r.vf;
    vf[5].w[0] = word(c, 66, 0), vf[6].w[1] = word(c, 66, 1), vf[7].w[2] = word(c, 66, 2);
    if (kWhat != Drops::foam) vf[8].w[3] = word(c, 66, 3);
    vf[kWhat == Drops::foam ? 8 : 9].w[3] = word(c, kQuant, 3);
}
template <Drops kWhat>
constexpr Family froth_family(std::uint32_t whole, std::uint32_t clips, std::uint32_t bare) {
    return no_fog_family({whole, froth<kWhat, false>}, {clips, froth<kWhat, true>}, 5, froth_start<kWhat>, bare);
}
constexpr Family kWake = froth_family<Drops::wake>(0x1CF8, 0x1908, 0x1D28);
constexpr Family kFoam = froth_family<Drops::foam>(0x1D38, 0x1910, 0x1D68);
constexpr Family kRain = froth_family<Drops::rain>(0x1CD8, 0x18D0, 0x1D08);
bool run_wake(Call &c) { return run_family(c, kWake); }
bool run_foam(Call &c) { return run_family(c, kFoam); }
bool run_rain(Call &c) { return run_family(c, kRain); }

// ---- The two-pass module of the riders and craft: a lit texture, then a reflection whose coordinates come from the eye and the
// normal, as two packets (at TOP + 99 and 49 further) with a packet of the object's own before each and after both.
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
void dual_start(Call &c) {
    auto &vf = c.r.vf;
    vf[8].w[2] = as_bits(kInteger), vf[18].w[2] = as_bits(kInteger + 255.0f);
    vf[19].w[3] = vf[20].w[0] = vf[20].w[1] = as_bits(1.0f);
    for (unsigned i = 9; i <= 12; ++i) {
        const __m128 v = _mm_mul_ps(clean(_mm_loadu_ps(reinterpret_cast<const float *>(&vf[i]))), quad(c, 65));
        std::memcpy(&vf[i], &v, 16);
    }
    vf[5].w[3] = as_bits(divide(1.0f, _mm256_cvtss_f32(constant(c, kQuant, 1))));
}
// The loop without clipping for riders is the one above; the other three are like those of the modules below.
constexpr Pair kDualPasses{{.colour = Colour::lit, .least = true, .full_word = 0x20}, {.colour = Colour::lit, .texture = Texture::shade_eye, .least = true, .unit_at = 5, .tinted = 0x30, .full_word = 0x20}};
__attribute__((noinline)) bool dual_loop(Call &c, Batch &b) {
    dual(c, b);
    kick_pair(c, b);
    return true;
}
constexpr Family kDual = [] {
    Family f = pair_family<kDualPasses, false>({0x22C0, 0x1C70, 0x22C0, 0x1C70, 0x2E30, 0x2908, 0x2E30, 0x2908}, 3, dual_start);
    f.path[1][0][0].loop = f.path[1][1][0].loop = dual_loop;
    return f;
}();

// ---- The other modules of two passes.
constexpr Pair kGlossyPasses{{.colour = Colour::lit, .least = true, .full_word = 0x20}, {.colour = Colour::lit, .texture = Texture::sphere, .least = true, .tinted = 0xF0, .full_word = 0x20}, false};
constexpr Pair kPrelitReflectPasses{{.colour = Colour::given, .texture = Texture::transformed, .ahead = true, .all_ahead = true, .full_word = 0x20}, {.colour = Colour::given, .texture = Texture::reflect_in, .ahead = true, .all_ahead = true, .full_word = 0x20}};
constexpr Pair kPrelitRefractPasses{{.colour = Colour::given, .ahead = true, .all_ahead = true, .full_word = 0x20}, {.colour = Colour::constant, .texture = Texture::refract, .ahead = true, .colour_at = 9, .unit_at = 8, .all_ahead = true, .divided = true, .full_word = 0x20}};
constexpr Pair kRefractSpecularPasses{{.colour = Colour::constant, .texture = Texture::refract, .ahead = true, .colour_at = 24, .all_ahead = true}, {.colour = Colour::lit, .texture = Texture::sphere, .ahead = true, .sphere_stored = true, .all_ahead = true}};
void glossy_start(Call &c) {
    start<kFogAt5 | kLitTo22 | kLightTinted | kSphere>(c);
    c.r.vf[23].w[3] = as_bits(1.0f);
}
void prelit_reflect_start(Call &c) {
    start<kFogAt5>(c);
    c.r.vf[7].w[3] = as_bits(1.0f);
}
// The refraction's colour is one half, with the object's alpha.
void half_colour(Call &c, unsigned to) {
    auto &vf = c.r.vf;
    for (unsigned k = 0; k < 3; ++k) vf[to].w[k] = as_bits(kInteger + 128.0f);
    vf[to].w[3] = as_bits(_mm_cvtss_f32(_mm_add_ss(clean(_mm_set_ss(as_float(vf[12].w[3]))), _mm_set_ss(kInteger))));
}
std::uint32_t refraction_strength(Call &c) { return as_bits(_mm_cvtss_f32(_mm_mul_ss(_mm_sub_ss(_mm_setzero_ps(), quad(c, 66)), _mm_set_ss(0.5f)))); }
void prelit_refract_start(Call &c) {
    start<kFogAt5>(c);
    c.r.vf[7].w[3] = as_bits(1.0f), c.r.vf[8].w[3] = refraction_strength(c);
    half_colour(c, 9);
}
void refract_specular_start(Call &c) {
    auto &vf = c.r.vf;
    start<kFogAt5 | kLitTo22>(c);
    const __m128 by = _mm_set1_ps(_mm256_cvtss_f32(constant(c, kQuant, 1)));
    for (unsigned i = 0; i < 3; ++i) store_xyz(at(c, 67 + i), _mm_mul_ps(clean(_mm_loadu_ps(reinterpret_cast<const float *>(&vf[19 + i]))), by));
    vf[7].w[3] = refraction_strength(c), vf[23].w[3] = as_bits(1.0f);
    half_colour(c, 24);
}
constexpr Family kGlossy = pair_family<kGlossyPasses>({0x3340, 0x2E68, 0x20C8, 0x1C20, 0x3C20, 0x37E0, 0x2A08, 0x2488}, 3, glossy_start);
constexpr Family kPrelitReflect = pair_family<kPrelitReflectPasses>({0x3218, 0x2DB0, 0x1FA0, 0x1AD0, 0x3BD8, 0x37C0, 0x2898, 0x2348}, 4, prelit_reflect_start);
constexpr Family kPrelitRefract = pair_family<kPrelitRefractPasses>({0x3280, 0x2D88, 0x1FA8, 0x1B58, 0x3CE0, 0x3880, 0x2818, 0x2378}, 4, prelit_refract_start);
constexpr Family kRefractSpecular = without_bones(pair_family<kRefractSpecularPasses, true, false>({0x2D70, 0x2850, 0x2150, 0x1BC8, 0, 0, 0, 0}, 2, refract_specular_start), 0x2DA0, 0x2180);
// This one has no loops for bones: it sends a packet of the object's and nothing else.
// ---- The two instructions at address 0 that send the packet at quadword 800.
bool run_kick(Call &c) {
    if (c.pc) return false;
    c.r.vi[14] = 800;
    c.r.tpc = 0x20;
    ps2::vu1native::kick(c, 800);
    return true;
}

using ps2::vu1native::Register;
// What the prologue leaves for a module: all of this may be read by its start.
#define kDualLeaves "vf9 vf10 vf11 vf12 vf5.w vf8.z vf18.z vf19.w vf20.xy"
#define kFromPrologue " @1530 vf1 vf2 vf3 vf4 vf5 vf6 vf7 vf9 vf10 vf11 vf12 vf17.xyz vf18.zw vf19 vf20 vf21 vf23 vf24 vf30 vf31 "
const Register g_prelit({"strip-prelit", "SLUS-20686", 0x1580, 818 * 8, 0x72F8F6A2E48AC565ull, run<kPrelit>, true, 0,
    kFromPrologue
    "@28D0 vf1 vf2 vf3 vf4 @1C20 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1848 vf18.zw vf5.w vf6.w @2388 vf18.zw vf5.w vf6.w @1EE8 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_prelit_uncompressed({"strip-prelit-float", "SLUS-20686", 0x1580, 438 * 8, 0x93D097E01630CECAull, run<kPrelitUncompressed>, true, 0,
    kFromPrologue
    "@21E0 vf1 vf2 vf3 vf4 @1C70 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1838 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_prelit_scaled({"strip-prelit-scaled", "SLUS-20686", 0x1580, 441 * 8, 0x7D4BE047ED3F35B9ull, run<kPrelitScaled>, true, 0,
    "vf7" kFromPrologue
    "@21F8 vf1 vf2 vf3 vf4 @1C68 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1878 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_prelit_tex_transform({"strip-prelit-transform", "SLUS-20686", 0x1580, 857 * 8, 0xE8AAF0B415F70643ull, run<kPrelitTexTransform>, true, 0,
    "vf23.xy vf24.xy vf30.xy" kFromPrologue
    "@29D8 vf1 vf2 vf3 vf4 @1CF8 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1860 vf18.zw vf5.w vf6.w @2448 vf18.zw vf5.w vf6.w @1FC8 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_prelit_scaled_tex_transform({"strip-prelit-scaled-transform", "SLUS-20686", 0x1580, 898 * 8, 0x6E54D4831B81DE1Dull, run<kPrelitScaledTexTransform>, true, 0,
    "vf7 vf23.xy vf24.xy vf30.xy" kFromPrologue
    "@2B20 vf1 vf2 vf3 vf4 @1D50 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1880 vf18.zw vf5.w vf6.w @2548 vf18.zw vf5.w vf6.w @2028 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_prelit_refl_xyenvmap({"strip-prelit-reflect-xy", "SLUS-20686", 0x1580, 462 * 8, 0x4F069122920A1C5Bull, run<kPrelitReflXYEnvmap>, true, 0,
    kFromPrologue
    "@22A0 vf17.xyz vf1 vf2 vf3 vf4 @1C50 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1850 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_prelit_refl_xzenvmap({"strip-prelit-reflect-xz", "SLUS-20686", 0x1580, 462 * 8, 0x4F6A58FB45A21B90ull, run<kPrelitReflXZEnvmap>, true, 0,
    kFromPrologue
    "@22A0 vf17.xyz vf1 vf2 vf3 vf4 @1C50 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1848 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_ambient({"strip-ambient", "SLUS-20686", 0x1580, 820 * 8, 0x64FA295FBCD5AB12ull, run<kAmbient>, true, 0,
    "vf7" kFromPrologue
    "@2900 vf1 vf2 vf3 vf4 @1C20 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1858 vf18.zw vf5.w vf6.w @2340 vf18.zw vf5.w vf6.w @1EC8 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_ambient_refl_envmap({"strip-ambient-reflect", "SLUS-20686", 0x1580, 856 * 8, 0xBA96A2AC8ABC7A1Eull, run<kAmbientReflEnvmap>, true, 0,
    "vf7" kFromPrologue
    "@28E0 vf17.xyz vf1 vf2 vf3 vf4 @1C68 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1858 vf18.zw vf5.w vf6.w @2278 vf18.zw vf5.w vf6.w @1F30 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_constant_color({"strip-constant", "SLUS-20686", 0x1580, 749 * 8, 0x571D7544FFB2DE40ull, run<kConstantColor>, true, 0,
    "vf7" kFromPrologue
    "@26C8 vf1 vf2 vf3 vf4 @1BA0 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1860 vf18.zw vf5.w vf6.w @21C0 vf18.zw vf5.w vf6.w @1E48 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_constant_color_tex_transform({"strip-constant-transform", "SLUS-20686", 0x1580, 859 * 8, 0x92706C276D63B520ull, run<kConstantColorTexTransform>, true, 0,
    "vf7 vf23.xy vf24.xy vf30.xy" kFromPrologue
    "@2A28 vf1 vf2 vf3 vf4 @1D00 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1870 vf18.zw vf5.w vf6.w @2440 vf18.zw vf5.w vf6.w @1FC0 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_constant_color_tex_transform_uncompressed({"strip-constant-transform-float", "SLUS-20686", 0x1580, 442 * 8, 0x7B264CC5DE12181Eull, run<kConstantColorTexTransformUncompressed>, true, 0,
    "vf7 vf23.xy vf24.xy vf30.xy" kFromPrologue
    "@2200 vf1 vf2 vf3 vf4 @1C78 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1850 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_constant_color_projtex({"strip-constant-projected", "SLUS-20686", 0x1580, 451 * 8, 0x3DCB8DCC05744A38ull, run<kConstantColorProjtex>, true, 0,
    "vf8 vf23.xy vf24.xy vf30.xy vf31.xy" kFromPrologue
    "@2248 vf1 vf2 vf3 vf4 @1CE0 vf1 vf2 vf3 vf4 vf18.zw vf6.w vf7.w @18D8 vf18.zw vf6.w vf7.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_constant_color_projtex_uncompressed({"strip-constant-projected-float", "SLUS-20686", 0x1580, 433 * 8, 0x5721F97583FDFACEull, run<kConstantColorProjtexUncompressed>, true, 0,
    "vf8 vf23.xy vf24.xy vf30.xy vf31.xy" kFromPrologue
    "@21B8 vf1 vf2 vf3 vf4 @1CB8 vf1 vf2 vf3 vf4 vf18.zw vf6.w vf7.w @18C0 vf18.zw vf6.w vf7.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_constant_color_refl_envmap({"strip-constant-reflect", "SLUS-20686", 0x1580, 857 * 8, 0x2E02DEFB9E63B874ull, run<kConstantColorReflEnvmap>, true, 0,
    "vf7" kFromPrologue
    "@28E8 vf17.xyz vf1 vf2 vf3 vf4 @1C70 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1860 vf18.zw vf5.w vf6.w @2280 vf18.zw vf5.w vf6.w @1F38 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_constant_color_refl_envmap_uncompressed({"strip-constant-reflect-float", "SLUS-20686", 0x1580, 824 * 8, 0x8598E5631D15FC3Aull, run<kConstantColorReflEnvmapUncompressed>, true, 0,
    "vf7" kFromPrologue
    "@2808 vf17.xyz vf1 vf2 vf3 vf4 @1B68 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1860 vf18.zw vf5.w vf6.w @2258 vf18.zw vf5.w vf6.w @1E30 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_diffuse({"strip-diffuse", "SLUS-20686", 0x1580, 939 * 8, 0xD7C621EB3029EC99ull, run<kDiffuse>, true, 0,
    "vf9 vf10 vf11 vf12 vf8.z vf19.z" kFromPrologue
    "@2BF8 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2798 vf5.xyz vf6.xyz vf7.xyz @1D18 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @1888 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @2518 vf18.zw vf5.w vf6.w @2020 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_diffuse_uncompressed({"strip-diffuse-float", "SLUS-20686", 0x1580, 917 * 8, 0x0952294BE7E39567ull, run<kDiffuseUncompressed>, true, 0,
    "vf9 vf10 vf11 vf12 vf8.z vf19.z" kFromPrologue
    "@2B60 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2790 vf5.xyz vf6.xyz vf7.xyz @1D68 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @1880 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @2530 vf18.zw vf5.w vf6.w @2058 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_diffuse_tex_transform({"strip-diffuse-transform", "SLUS-20686", 0x1580, 902 * 8, 0xF5182C06621A1A21ull, run<kDiffuseTexTransform>, true, 0,
    "vf9 vf10 vf11 vf12 vf8.z vf19.z vf23.xy vf24.xy vf30.xy" kFromPrologue
    "@2A90 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2690 vf5.xyz vf6.xyz vf7.xyz @1C90 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @18B0 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @23F0 vf18.zw vf5.w vf6.w @1FB8 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_diffuse_scaled({"strip-diffuse-scaled", "SLUS-20686", 0x1580, 939 * 8, 0xF9297AC8B6EA7549ull, run<kDiffuseScaled>, true, 0,
    "vf9 vf10 vf11 vf12 vf8.z vf19.z" kFromPrologue
    "@2C00 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @27A0 vf5.xyz vf6.xyz vf7.xyz @1D38 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @18A8 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @2520 vf18.zw vf5.w vf6.w @2040 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_diffuse_scaled_tex_transform({"strip-diffuse-scaled-transform", "SLUS-20686", 0x1580, 933 * 8, 0xCA73643C56A08035ull, run<kDiffuseScaledTexTransform>, true, 0,
    "vf9 vf10 vf11 vf12 vf8.z vf19.z vf23.xy vf24.xy vf30.xy" kFromPrologue
    "@2BA0 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @27A0 vf5.xyz vf6.xyz vf7.xyz @1CB0 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @18D0 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @2500 vf18.zw vf5.w vf6.w @1FD8 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_specular_map({"strip-specular-map", "SLUS-20686", 0x1580, 886 * 8, 0x786F489DC2DD6372ull, run<kSpecularMap>, true, 0,
    "vf9 vf10 vf11 vf12 vf8.z vf22.z" kFromPrologue
    "@2A48 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf19.xy vf20.xy vf21.xy @2688 vf5.xyz vf6.xyz vf7.xyz vf19.xy vf20.xy vf21.xy @1C38 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf19.xy vf20.xy vf21.xy vf18.zw vf5.w vf6.w @18A0 vf5.xyz vf6.xyz vf7.xyz vf19.xy vf20.xy vf21.xy vf18.zw vf5.w vf6.w @2448 vf18.zw vf5.w vf6.w @1F30 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_brdf_shading_nl({"strip-shade-light", "SLUS-20686", 0x1580, 996 * 8, 0x1E7A6E69E169D3AFull, run<kBrdfShadingNL>, true, 0,
    "vf9 vf10 vf11 vf12 vf7.w vf8.z vf18.y vf19.z" kFromPrologue
    "@2C70 vf17.xyz vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2838 vf5.xyz vf6.xyz vf7.xyz @1D60 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @18F8 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @2570 vf18.zw vf5.w vf6.w @20B8 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_brdf_shading_ne({"strip-shade-eye", "SLUS-20686", 0x1580, 1041 * 8, 0x70EF8D0BDF3D7E98ull, run<kBrdfShadingNE>, true, 0,
    "vf9 vf10 vf11 vf12 vf7.w vf8.z vf18.xy vf19.z" kFromPrologue
    "@2D88 vf17.xyz vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2888 vf5.xyz vf6.xyz vf7.xyz @1D70 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @1910 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @25A8 vf18.zw vf5.w vf6.w @20E0 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_refraction({"strip-refraction", "SLUS-20686", 0x1580, 954 * 8, 0x0BD00CF79B650B7Eull, run<kRefraction>, true, 0,
    "vf7.w vf8" kFromPrologue
    "@2BD8 vf17.xyz vf1 vf2 vf3 vf4 @1CC8 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @18A8 vf18.zw vf5.w vf6.w @2420 vf18.zw vf5.w vf6.w @1FD0 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_specular({"strip-specular", "SLUS-20686", 0x1580, 1159 * 8, 0x93A1F2559BE20E59ull, run<kSpecular>, true, 0,
    "vf9 vf10 vf11 vf12.xyz vf7.w vf8.z vf19.z" kFromPrologue
    "@30D8 vf17.xyz vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2B00 vf5.xyz vf6.xyz vf7.xyz @1EA8 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @19A0 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @2798 vf18.zw vf5.w vf6.w @2248 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_specular_and_prelit_scaled({"strip-specular-prelit", "SLUS-20686", 0x1580, 1225 * 8, 0xC57ADC1163D14392ull, run<kSpecularAndPrelitScaled>, true, 0,
    "vf9 vf10 vf11 vf12.xyz vf7.w vf8.z vf19.z" kFromPrologue
    "@3298 vf17.xyz vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2D50 vf5.xyz vf6.xyz vf7.xyz @2088 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @19B8 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @29E0 vf18.zw vf5.w vf6.w @2440 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_chameleon({"strip-chameleon", "SLUS-20686", 0x1580, 1229 * 8, 0x4C8C180F7B2A82CDull, run<kChameleon>, true, 0,
    "vf9 vf10 vf11 vf12.xyz vf7.w vf8.z vf19.z" kFromPrologue
    "@3260 vf17.xyz vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2C68 vf5.xyz vf6.xyz vf7.xyz @1F48 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @19E8 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @28F0 vf18.zw vf5.w vf6.w @2330 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_chameleon_prelit({"strip-chameleon-prelit", "SLUS-20686", 0x1580, 1241 * 8, 0xA7134798E996CDF0ull, run<kChameleonPrelit>, true, 0,
    "vf9 vf10 vf11 vf12.xyz vf7.w vf8.z vf19.z" kFromPrologue
    "@3298 vf17.xyz vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz @2C28 vf5.xyz vf6.xyz vf7.xyz @1F20 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @19B8 vf5.xyz vf6.xyz vf7.xyz vf18.zw vf5.w vf6.w @28C8 vf18.zw vf5.w vf6.w @2308 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});

const ps2::vu1native::Register g_sky({"sky", "SLUS-20686", 0x1580, 152 * 8, 0x0763F6EBB29BB407ull, run_sky, true, 0, "@1530 vf1 vf2 vf3 vf4 @1A00 vf1 vf2 vf3 vf4", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const ps2::vu1native::Register g_wake({"wake", "SLUS-20686", 0x1580, 287 * 8, 0xC02866BF4290F133ull, run_wake, true, 0, "@1530 vf1 vf2 vf3 vf4 @1908 vf5.x vf6.y vf7.z vf8.w vf9.w @1CF8 vf1 vf2 vf3 vf4 vf5.x vf6.y vf7.z vf8.w vf9.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const ps2::vu1native::Register g_foam({"foam", "SLUS-20686", 0x1580, 295 * 8, 0x91182915DB7BAB67ull, run_foam, true, 0, "@1530 vf1 vf2 vf3 vf4 @1910 vf5.x vf6.y vf7.z vf8.w @1D38 vf1 vf2 vf3 vf4 vf5.x vf6.y vf7.z vf8.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const ps2::vu1native::Register g_rain({"rain", "SLUS-20686", 0x1580, 277 * 8, 0xC69544B221CCAA14ull, run_rain, true, 0, "@1530 vf1 vf2 vf3 vf4 @18D0 vf5.x vf6.y vf7.z vf8.w vf9.w @1CD8 vf1 vf2 vf3 vf4 vf5.x vf6.y vf7.z vf8.w vf9.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
#define kRefractLit "vf5.xyz vf6.xyz vf7 vf9 vf10 vf11 vf12 vf8.z vf22.z vf23.w vf24"
const ps2::vu1native::Register g_dual({"strip-dual", "SLUS-20686", 0x1580, 832 * 8, 0x31C39D59CBE838AEull, run<kDual>, true, 0,
    kDualLeaves kFromPrologue
    "@22C0 vf1 vf2 vf3 vf4 vf17.xyz vf5.xyz vf6.xyz vf7.xyz @1C70 vf5.xyz vf6.xyz vf7.xyz", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_color_coded({"strip-colour-coded", "SLUS-20686", 0x1580, 773 * 8, 0x3AD1F65B1ADC5BB9ull, run<kColourCoded>, true, 0,
    "vf7" kFromPrologue "@2788 vf1 vf2 vf3 vf4 @1BC8 vf1 vf2 vf3 vf4", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_glossy({"strip-glossy", "SLUS-20686", 0x1580, 1272 * 8, 0x57629A748746A5ADull, run<kGlossy>, true, 0,
    "vf9 vf10 vf11 vf12 vf8.z vf22.z vf23.w" kFromPrologue
    "@3340 vf1 vf2 vf3 vf4 vf5.xyz vf6.xyz vf7.xyz vf19.xy vf20.xy vf21.xy @2E68 vf5.xyz vf6.xyz vf7.xyz vf19.xy vf20.xy vf21.xy @20C8 vf1 vf2 vf3 vf4 vf5 vf6 vf7.xyz vf19.xy vf20.xy vf21.xy vf18.zw @1C20 vf5 vf6 vf7.xyz vf19.xy vf20.xy vf21.xy vf18.zw @2A08 vf18.zw vf5.w vf6.w @2488 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_prelit_reflect({"strip-dual-prelit-reflect", "SLUS-20686", 0x1580, 1269 * 8, 0x23312CB83784F1C4ull, run<kPrelitReflect>, true, 0,
    "vf23.xy vf24.xy vf30.xy vf7.w" kFromPrologue
    "@3218 vf1 vf2 vf3 vf4 vf17.xyz @1FA0 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1AD0 vf18.zw vf5.w vf6.w @2898 vf18.zw vf5.w vf6.w @2348 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_prelit_refract({"strip-dual-prelit-refraction", "SLUS-20686", 0x1580, 1302 * 8, 0x31F6E73BCFAE9270ull, run<kPrelitRefract>, true, 0,
    "vf7.w vf8.w vf9" kFromPrologue
    "@3280 vf1 vf2 vf3 vf4 vf17.xyz @1FA8 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w @1B58 vf18.zw vf5.w vf6.w @2818 vf18.zw vf5.w vf6.w @2378 vf18.zw vf5.w vf6.w", kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const Register g_refract_specular({"strip-dual-refraction-specular", "SLUS-20686", 0x1580, 814 * 8, 0xAAA6492E994A3891ull, run<kRefractSpecular>, true, 0,
    kFromPrologue
    "@2D70 vf17.xyz vf1 vf2 vf3 vf4 " kRefractLit " @2850 " kRefractLit " @2150 vf1 vf2 vf3 vf4 vf18.zw vf5.w vf6.w " kRefractLit " @1BC8 vf18.zw vf5.w vf6.w " kRefractLit, kStub, false, sd2vu::kSaveArea, sd2vu::kSaveEnd});
const ps2::vu1native::Register g_kick({"kick", "SLUS-20686", 0, 0x20, 0x5D4A58BA32AD3A7Cull, run_kick, true, 0});

}
