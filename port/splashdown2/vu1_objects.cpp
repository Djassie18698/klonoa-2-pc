// Splashdown: Rides Gone Wild (SLUS-20686): what runs before the strip modules, and the modules that make their own geometry, as native
// code (ps2/vu1_native.hpp): the prologue, the two kinds of particles, and the flat plants of the shore.
//
// Switch names: prologue, particles, particles-moving, plants.
#include "vu1_simd.hpp"

namespace {

using namespace sd2vu;

constexpr std::uint32_t kStub = 0x1530;  // the prologue stops here; the first MSCNT jumps from here to the module at 0x1580

inline std::uint32_t word(Call &c, std::uint32_t q, unsigned lane) { return load_u32(c.mem + q * 16 + lane * 4); }
inline V row(Call &c, std::uint32_t q) { return clamp4(raw(qword(c, q))); }
inline V xxx(V v) { return _mm_shuffle_ps(v, v, 0x00); }
inline V yyy(V v) { return _mm_shuffle_ps(v, v, 0x55); }
inline V zzz(V v) { return _mm_shuffle_ps(v, v, 0xAA); }
inline V all4(float v) { return _mm_set1_ps(v); }
inline V four(float x, float y, float z, float w) { return _mm_setr_ps(x, y, z, w); }
inline float lane(V v, unsigned i) {
    alignas(16) float f[4];
    _mm_store_ps(f, v);
    return f[i];
}
inline V load(const ps2::Reg128 &r) { return clamp4(_mm_loadu_si128(reinterpret_cast<const __m128i *>(&r))); }
inline void set(ps2::Reg128 &r, V v) { std::memcpy(&r, &v, 16); }

struct Matrix {
    V x, y, z, w;
    // ACC = x * v.x + y * v.y + z * v.z, + w * v.w, in this order
    V operator()(V v) const { return _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(x, xxx(v)), _mm_mul_ps(y, yyy(v))), _mm_mul_ps(z, zzz(v))), _mm_mul_ps(w, www(v))); }
};
inline Matrix matrix(Call &c, std::uint32_t q) { return {row(c, q), row(c, q + 1), row(c, q + 2), row(c, q + 3)}; }

// ---- The prologue (0x1080): the matrices of an object, or of each of its bones (163 on), and the constants every module uses.
__attribute__((noinline)) bool prologue(Call &c) {
    Vu0Regs &r = c.r;
    const std::uint32_t flags = word(c, 41, 0) & 0xFFFFu;
    const V scale = _mm_blend_ps(row(c, 43), all4(1.0f), 8), centre = _mm_blend_ps(row(c, 44), _mm_setzero_ps(), 8);
    r.vi[4] = static_cast<std::uint16_t>(flags), r.vi[1] = static_cast<std::uint16_t>(word(c, 37, 3));
    r.vi[3] = flags & 0x4000u, r.vi[6] = flags & 0x400u;
    set(r.vf[25], scale), set(r.vf[26], centre);
    std::memcpy(&r.vf[25], c.mem + 43 * 16, 12), std::memcpy(&r.vf[26], c.mem + 44 * 16, 12);
    r.tpc = kStub;
    if (flags & 0x4000u) {
        r.vi[6] = 0x400;
        return true;
    }

    const bool scaled = flags & 0x40u;
    const int bones = static_cast<std::int16_t>(r.vi[1]);
    const unsigned stride = r.vi[6] ? 12 : 16;
    const Matrix view = matrix(c, 16), projection = matrix(c, 8), light = matrix(c, 20);
    const V quant = row(c, 42), eye_world = row(c, 32), zero = _mm_setzero_ps();
    std::uint32_t at = bones > 0 ? 163 : 0;
    V m[4], seen[4], clip[4], screen[4], lit[3], eye;
    for (int left = bones;; --left) {
        for (unsigned i = 0; i < 4; ++i) m[i] = row(c, at + i);
        for (unsigned i = 0; i < 4; ++i) seen[i] = view(m[i]);
        for (unsigned i = 0; i < 4; ++i) clip[i] = projection(seen[i]);
        if (scaled)
            for (unsigned i = 0; i < 3; ++i) clip[i] = _mm_mul_ps(clip[i], xxx(quant));
        for (unsigned i = 0; i < 4; ++i) put(qword(c, 59 + i), clip[i]), screen[i] = _mm_add_ps(_mm_mul_ps(scale, clip[i]), _mm_mul_ps(centre, www(clip[i])));
        for (unsigned i = 0; i < 3; ++i) {
            const V sum = _mm_add_ps(_mm_add_ps(_mm_mul_ps(light.x, xxx(m[i])), _mm_mul_ps(light.y, yyy(m[i]))), _mm_mul_ps(light.z, zzz(m[i])));
            lit[i] = _mm_add_ps(sum, _mm_mul_ps(four(0, 0, 0, 1), www(m[i])));
        }
        // the eye in the object's own space: the matrix turned over
        V a = m[0], b = m[1], d = m[2], e = zero;
        _MM_TRANSPOSE4_PS(a, b, d, e);
        const V off = _mm_sub_ps(eye_world, m[3]);
        V own = _mm_add_ps(_mm_add_ps(_mm_mul_ps(a, xxx(off)), _mm_mul_ps(b, yyy(off))), _mm_mul_ps(d, zzz(off)));
        if (scaled) {
            for (V &v : lit) v = _mm_mul_ps(v, yyy(quant));
            own = _mm_mul_ps(own, www(quant));
        }
        eye = own;
        if (bones <= 0) break;
        for (unsigned i = 0; i < 3; ++i) seen[i] = _mm_mul_ps(seen[i], yyy(quant));
        for (unsigned i = 0; i < 4; ++i) put(qword(c, at + i), clip[i]), put(qword(c, at + 4 + i), seen[i]);
        for (unsigned i = 0; i < 3; ++i) put(qword(c, at + 8 + i), lit[i]);
        std::memcpy(qword(c, at + 11), &eye, 12), store_u32(qword(c, at + 11) + 12, word(c, 32, 3));
        at += stride;
        if (left <= 1) break;
    }
    std::uint32_t eye_w = word(c, 32, 3);
    std::memcpy(&r.vf[17], &eye, 12), r.vf[17].w[3] = eye_w;
    std::memcpy(c.mem + 58 * 16, &r.vf[17], 16);
    for (unsigned i = 0; i < 4; ++i) set(r.vf[1 + i], screen[i]), set(r.vf[19 + i], seen[i]);
    for (unsigned i = 0; i < 3; ++i) set(r.vf[5 + i], lit[i]);

    // fog: z is scaled by w, and w by the size of the numbers
    std::memcpy(&r.vf[18], c.mem + 33 * 16, 16);
    const V fog = row(c, 33);
    r.vf[18].w[2] = as_bits(lane(_mm_mul_ps(fog, www(fog)), 2));
    if (scaled) r.vf[18].w[3] = as_bits(lane(_mm_mul_ps(fog, xxx(quant)), 3));
    // the lights' colours, for normals of 1 / 128
    for (unsigned i = 0; i < 4; ++i) {
        const V v = row(c, 24 + i), big = _mm_mul_ps(v, all4(128.0f));
        std::uint32_t w = word(c, 24 + i, 3);
        set(r.vf[9 + i], big);
        if (i < 3) r.vf[9 + i].w[3] = w;
    }
    put(qword(c, 65), _mm_mul_ps(row(c, 65), all4(as_float(0x3F800004u))));
    const std::uint32_t constants[4] = {as_bits(8388608.0f + 255.0f), as_bits(524288.0f + 255.0f), as_bits(8388608.0f), as_bits(524288.0f)};
    std::memcpy(&r.vf[8], constants, 16);
    const std::uint32_t tag[8] = {0x8001u, 0x10000000u, 0xFu, 0, 0, 0, 0, 127};  // 35, 36: a packet that does nothing
    std::memcpy(c.mem + 35 * 16, tag, 32);
    set(r.vf[27], _mm_add_ps(four(lane(row(c, 43), 3), lane(row(c, 44), 3), 1, 1), zero));

    const Matrix texture = matrix(c, 4);
    for (unsigned i = 0; i < 4; ++i) set(r.vf[13 + i], texture(seen[i]));
    set(r.vf[29], four(divide(1.0f, lane(texture.x, 0)), divide(1.0f, lane(texture.y, 1)), 1, 1));
    std::memcpy(c.mem + 46 * 16, &r.vf[29], 16);
    constexpr unsigned kLoaded[4] = {23, 24, 30, 31};
    for (unsigned i = 0; i < 4; ++i) std::memcpy(&r.vf[kLoaded[i]], c.mem + (28 + i) * 16, 16);
    std::memcpy(&r.vf[28], c.mem + 42 * 16, 16);
    r.r = 0;
    r.vi[1] = static_cast<std::uint16_t>(bones > 0 ? 0 : bones - 1);
    r.vi[2] = static_cast<std::uint16_t>(at), r.vi[3] = 127, r.vi[5] = flags & 0x40u;
    if (bones > 0) r.vi[7] = static_cast<std::uint16_t>(stride);
    return true;
}

// ---- Vu1Particles: flat pictures at given places. A batch at TOP: the GIF tag (y, z, w), the number of particles, two quadwords for each
// (place and the particles up to the next change of texture, negative for the second texture; size and opacity), then two quadwords of
// texture coordinates for each. The packets go to TOP + 52 (tag 50) and TOP + 212 (tag 54): four vertices of three quadwords for each.
__attribute__((noinline)) bool particles(Call &c) {
    const std::uint32_t top = c.top;
    const std::uint32_t total = word(c, top + 1, 0) & 0xFFFFu;
    constexpr unsigned kMost = 12;
    if (!total || total > kMost || top + 212 + 1 + 12 * kMost > kQwords) return false;
    const std::uint8_t *const place = qword(c, top + 2), *const texture = place + total * 32;
    for (std::uint32_t i = 0; i < total;) {
        const int n = static_cast<std::int16_t>(load_u32(place + i * 32 + 12));
        if (!n || i + static_cast<unsigned>(n < 0 ? -n : n) > total) return false;
        i += static_cast<unsigned>(n < 0 ? -n : n);
    }
    const Matrix screen{load(c.r.vf[1]), load(c.r.vf[2]), load(c.r.vf[3]), load(c.r.vf[4])}, clip{load(c.r.vf[13]), load(c.r.vf[14]), load(c.r.vf[15]), load(c.r.vf[16])};
    const V eye = row(c, 58), fog = row(c, 33), size_scale = all4(lane(_mm_add_ps(row(c, 41), _mm_setzero_ps()), 2));
    alignas(32) float x[16] = {}, y[16] = {}, z[16] = {}, far[16];
    for (std::uint32_t i = 0; i < total; ++i) {
        alignas(16) float d[4];
        _mm_store_ps(d, _mm_sub_ps(clamp4(raw(place + i * 32)), eye));
        x[i] = d[0], y[i] = d[1], z[i] = d[2];
    }
    lengths(reinterpret_cast<const F8 *>(x), reinterpret_cast<const F8 *>(y), reinterpret_cast<const F8 *>(z), reinterpret_cast<F8 *>(far), (total + 7) & ~7u);
    __m128i colours[4];
    for (unsigned i = 0; i < 4; ++i) colours[i] = to_int(row(c, 46 + i));
    const V one = four(1, 1, 1, 1), zero = _mm_setzero_ps(), most = all4(4095.0f);
    for (std::uint32_t i = 0; i < total;) {
        const int n = static_cast<std::int16_t>(load_u32(place + i * 32 + 12));
        const std::uint32_t count = static_cast<std::uint32_t>(n < 0 ? -n : n), tag_at = top + (n > 0 ? 52 : 212);
        std::uint8_t *out = qword(c, tag_at);
        std::memcpy(out, qword(c, top), 16);
        store_u32(out, ((4 * count) + 0x8000u) & 0xFFFFu);
        out += 16;
        for (const std::uint32_t end = i + count; i < end; ++i, out += 12 * 16) {
            const V at = _mm_blend_ps(clamp4(raw(place + i * 32)), one, 8), more = clamp4(raw(place + i * 32 + 16));
            const V p = screen(at), q = all4(divide(1.0f, lane(p, 3)));
            const V middle = _mm_mul_ps(p, q), half = _mm_blend_ps(_mm_mul_ps(_mm_mul_ps(more, size_scale), q), zero, 12);
            float f = lane(fog, 3) * (far[i] - lane(fog, 2));
            f = f < 255.0f ? f : 255.0f;
            f = f > 0.0f ? f : 0.0f;
            const std::uint32_t haze = static_cast<std::uint32_t>(static_cast<std::int32_t>(f * 16.0f)) & 0xFFFFu;
            // against the view's sides: x, y and z of the clip place
            const V k = clip(at), kw = _mm_andnot_ps(all4(-0.0f), www(k));
            const bool beyond = _mm_movemask_ps(_mm_cmpgt_ps(_mm_andnot_ps(all4(-0.0f), k), kw)) & 7;
            const V low = _mm_sub_ps(middle, half), high = _mm_add_ps(middle, half);
            const V high_cut = _mm_blend_ps(_mm_min_ps(high, most), high, 12), low_cut = _mm_blend_ps(_mm_min_ps(low, most), low, 12);
            const auto positive = [&](V v) { return _mm_blend_ps(_mm_max_ps(v, zero), v, 12); };
            const V corners[4] = {positive(low), positive(_mm_blend_ps(low_cut, high_cut, 2)), positive(_mm_blend_ps(low_cut, high_cut, 1)), high_cut};
            const std::uint32_t opacity = as_bits(lane(more, 3) + 8388608.0f);
            const std::uint8_t *const st = texture + i * 32;
            const std::uint32_t offsets[4] = {0, 24, 8, 16};
            for (unsigned v = 0; v < 4; ++v) {
                std::uint8_t *const o = out + v * 48;
                const std::uint32_t rest[2] = {0x3F800000u, 0x3F800000u};
                std::memcpy(o, st + offsets[v], 8), std::memcpy(o + 8, rest, 8);
                put(o + 16, colours[v]), store_u32(o + 28, opacity);
                put(o + 32, to_int(_mm_mul_ps(corners[v], all4(16.0f))));
                store_u32(o + 44, (haze + (v < 2 || beyond ? 0x8000u : 0)) & 0xFFFFu);
            }
        }
        ps2::vu1native::kick(c, n > 0 ? 50 : 54);
        ps2::vu1native::kick(c, tag_at);
    }
    c.r.tpc = 0x1A38;
    return true;
}

// ---- Vu1ParticlePhysics: particles that fly: each has the place and the time it was made at, a speed, how it turns, how long it lives and
// its kind (three quadwords from 184: colour and opacity; how much of the speed counts, across and up, and the opacity at the end;
// what pulls at it). A batch at TOP, one array after the other: place and time, speed and growth, size, life, which way
// up and pictures a second, and kind, first picture, visibility. The pictures' corners lie from 84 on. Output at TOP + 99: tag 50 and a sprite each.
__attribute__((noinline)) bool moving_particles(Call &c) {
    const std::uint32_t top = c.top, step = word(c, 50, 0) & 0x7FFFu, count = step ? step : 1;
    constexpr unsigned kMost = 24;
    if (count > kMost || top + 99 + 1 + 5 * count > kQwords || top + 3 * step + 32 > kQwords) return false;
    const bool foggy = word(c, 41, 0) & 2u;
    // One more than there are: the corners of what lies behind the last one stay in 74 - 81.
    const unsigned groups = (count + 1 + 7) / 8;
    struct alignas(32) Row {
        float v[32];
        F8 &operator[](unsigned g) { return reinterpret_cast<F8 *>(v)[g]; }
    };
    struct alignas(32) IntRow {
        std::uint32_t v[32];
        I8 &operator[](unsigned g) { return reinterpret_cast<I8 *>(v)[g]; }
    };
    IntRow kind, first, table, turn, rgba[4], low[3], high[2], picture, late;
    Row colour[4], keep[3], pull[3], place[3], clip[4];
    const std::uint8_t *const lists = c.mem + top * 16;
    const F8 now = splat(word(c, 47, 3)), rate = splat(word(c, 48, 2)), size_rate = splat(word(c, 48, 3)), size_scale = splat(word(c, 51, 3)), zero = _mm256_setzero_ps();
    I8 speed[4][4], spin[4][4], about[4][4], made[4][4];
    for (unsigned g = 0; g < groups; ++g) {
        columns4(lists + g * 128, made[g][0], made[g][1], made[g][2], made[g][3]);
        columns4(lists + (step + g * 8) * 16, speed[g][0], speed[g][1], speed[g][2], speed[g][3]);
        columns4(lists + (2 * step + g * 8) * 16, spin[g][0], spin[g][1], spin[g][2], spin[g][3]);
        columns4(lists + (3 * step + g * 8) * 16, about[g][0], about[g][1], about[g][2], about[g][3]);
        kind[g] = about[g][0], first[g] = about[g][1], table[g] = about[g][2], turn[g] = spin[g][2];
    }
    for (unsigned i = 0; i < count; ++i) {
        const std::uint32_t k = kind.v[i] * 3;
        const std::uint8_t *const a = qword(c, 184 + (k & 0xFFFFu)), *const b = qword(c, 185 + (k & 0xFFFFu)), *const d = qword(c, 186 + (k & 0xFFFFu));
        for (unsigned j = 0; j < 4; ++j) std::memcpy(&colour[j].v[i], a + j * 4, 4);
        for (unsigned j = 0; j < 3; ++j) std::memcpy(&keep[j].v[i], b + j * 4, 4), std::memcpy(&pull[j].v[i], d + j * 4, 4);
        table.v[i] = load_u32(qword(c, 322 + (table.v[i] & 0xFFFFu)));
    }
    for (unsigned j = 0; j < 4; ++j)
        for (unsigned i = count; i < groups * 8; ++i) colour[j].v[i] = 0, keep[j % 3].v[i] = 0, pull[j % 3].v[i] = 0;
    const F8 m[3][4] = {{splat(word(c, 59, 0)), splat(word(c, 59, 1)), splat(word(c, 59, 2)), splat(word(c, 59, 3))}, {splat(word(c, 60, 0)), splat(word(c, 60, 1)), splat(word(c, 60, 2)), splat(word(c, 60, 3))}, {splat(word(c, 61, 0)), splat(word(c, 61, 1)), splat(word(c, 61, 2)), splat(word(c, 61, 3))}};
    std::uint32_t beyond = 0;
    for (unsigned g = 0; g < groups; ++g) {
        const F8 born = clamp(_mm256_castsi256_ps(made[g][3]));
        const F8 t = mul(sub(now, born), splat(as_float(0x3A83126Fu))), tt = mul(t, t);
        picture[g] = to_int(add(to_float(first[g]), mul(t, mul(to_float(spin[g][3]), rate))), 1.0f);
        F8 p[3];
        for (unsigned j = 0; j < 3; ++j) {
            const F8 way = mul(mul(to_float(speed[g][j]), clamp(keep[j == 1][g])), t);
            p[j] = add(clamp(_mm256_castsi256_ps(made[g][j])), add(way, mul(clamp(pull[j][g]), tt)));
            place[j][g] = p[j];
        }
        F8 k[4];
        for (unsigned j = 0; j < 4; ++j) k[j] = clip[j][g] = add(add(add(mul(m[0][j], p[0]), mul(m[1][j], p[1])), mul(m[2][j], p[2])), splat(word(c, 62, j)));
        const F8 reach = _mm256_andnot_ps(_mm256_set1_ps(-0.0f), k[3]);
        F8 over = zero;
        for (unsigned j = 0; j < 3; ++j) over = _mm256_or_ps(over, _mm256_cmp_ps(_mm256_andnot_ps(_mm256_set1_ps(-0.0f), k[j]), reach, _CMP_GT_OQ));
        beyond |= static_cast<std::uint32_t>(_mm256_movemask_ps(over)) << (g * 8);
        const F8 q = reciprocal(k[3]);
        const F8 half = mul(mul(add(mul(to_float(spin[g][0]), size_rate), mul(t, to_float(speed[g][3]))), size_scale), q);
        for (unsigned j = 0; j < 3; ++j) {
            const F8 at = mul(add(mul(k[j], splat(word(c, 43, j))), mul(splat(word(c, 44, j)), k[3])), q);
            if (j == 2) {
                low[2][g] = to_int(at, 16.0f);
            } else {
                high[j][g] = to_int(_mm256_min_ps(add(at, half), splat(4095.0f)), 16.0f);
                low[j][g] = to_int(_mm256_max_ps(sub(at, half), zero), 16.0f);
            }
        }
        const F8 life = to_float(spin[g][1]), left = sub(add(born, life), now);
        late[g] = _mm256_srli_epi32(_mm256_castps_si256(left), 31);
        const F8 part = _mm256_max_ps(_mm256_min_ps(mul(left, reciprocal(life)), splat(1.0f)), zero);
        for (unsigned j = 0; j < 3; ++j) rgba[j][g] = to_int(clamp(colour[j][g]), 1.0f);
        rgba[3][g] = to_int(add(mul(part, clamp(colour[3][g])), clamp(keep[2][g])), 1.0f);
    }
    IntRow haze;
    if (foggy) {
        Row d[3], far;
        const F8 near = sub(splat(524288.0f), splat(c.r.vf[18].w[2])), thick = splat(c.r.vf[18].w[3]);
        for (unsigned j = 0; j < 3; ++j)
            for (unsigned g = 0; g < groups; ++g) d[j][g] = sub(splat(c.r.vf[17].w[j]), place[j][g]);
        lengths(&d[0][0], &d[1][0], &d[2][0], &far[0], groups * 8);
        for (unsigned g = 0; g < groups; ++g) haze[g] = _mm256_castps_si256(_mm256_min_ps(_mm256_max_ps(add(near, mul(thick, far[g])), splat(524288.0f)), splat(524543.0f)));
    }
    std::uint8_t *out = qword(c, top + 99);
    std::memcpy(out, c.mem + 50 * 16, 16);
    out += 16;
    // the picture's corners: (left, top) and (right, bottom), turned the four ways
    std::uint8_t *const ways = c.mem + 74 * 16;
    const auto corners_of = [&](unsigned i) {
        __m128i t;
        std::memcpy(&t, qword(c, 84 + (picture.v[i] & 0xFFFFu)), 16);
        return t;
    };
    const auto turn_picture = [&](__m128i corners) {
        std::uint32_t t[4];
        std::memcpy(t, &corners, 16);
        for (unsigned j = 2; j < 4; ++j) t[j] = as_bits(lane(_mm_add_ps(clamp4(_mm_set1_epi32(static_cast<int>(t[j]))), _mm_setzero_ps()), 0));
        const std::uint32_t pairs[8][2] = {{t[0], t[1]}, {t[2], t[3]}, {t[2], t[1]}, {t[0], t[3]}, {t[0], t[3]}, {t[2], t[1]}, {t[2], t[3]}, {t[0], t[1]}};
        for (unsigned j = 0; j < 8; ++j) std::memcpy(ways + j * 16, pairs[j], 8);
    };
    for (unsigned i = 0; i < count; ++i, out += 80) {
        turn_picture(corners_of(i));
        const std::uint32_t way = turn.v[i] * 2;
        const std::uint32_t hidden = ((late.v[i] ? 16u : 0u) + table.v[i] + (beyond >> i & 1u) + 32767u) & 0x8001u;
        const std::uint32_t last = foggy ? hidden | (haze.v[i] & 0xFFFFu) : hidden + 4080u;
        std::uint32_t words[20] = {rgba[0].v[i], rgba[1].v[i], rgba[2].v[i], rgba[3].v[i], 0, 0, 0x3F800000u, 0, low[0].v[i], low[1].v[i], low[2].v[i], last, 0, 0, 0x3F800000u, 0, high[0].v[i], high[1].v[i], low[2].v[i], last};
        std::memcpy(words + 4, qword(c, 74 + (way & 0xFFFFu)), 8), std::memcpy(words + 12, qword(c, 75 + (way & 0xFFFFu)), 8);
        if (i + 1 < count) {
            std::memcpy(out, words, 80);
            continue;
        }
        // The program looks up the picture behind the last one before it has finished the last sprite. What it finds there can be
        // anything, this sprite's own place too: only what is written by then may be there.
        std::memcpy(out, words, 16);
        if (count > 1) std::memcpy(out + 64, words + 16, 12);
        if (!foggy) store_u32(out + 44, last), store_u32(out + 76, last);
        const __m128i behind = corners_of(count);
        std::memcpy(out, words, 80);
        turn_picture(behind);
    }
    ps2::vu1native::kick(c, top + 99);
    c.r.tpc = foggy ? 0x20F0 : 0x1B60;
    return true;
}

// ---- Vu1EcoSystem2D: trees and bushes made of one bent picture (three pairs of corners). The first start loads the camera (46 on) and stops;
// then every start draws the plant at TOP (place, colour; width and height as bytes, kind), or nothing if a corner is out of view.
__attribute__((noinline)) void plant(Call &c) {
    Vu0Regs &r = c.r;
    const std::uint32_t top = c.top;
    const std::uint8_t *const in = qword(c, top), *const more = qword(c, top + 1);
    const float unit = lane(load(r.vf[2]), 3);
    alignas(16) float pos[4];
    _mm_store_ps(pos, _mm_mul_ps(_mm_cvtepi32_ps(raw(in)), all4(unit)));
    const auto byte = [](std::uint32_t v) { return static_cast<float>(static_cast<std::int8_t>(v & 0xFFu)); };
    const std::uint32_t kind = 964 + (load_u32(more + 12) & 0xFFFFu);
    alignas(16) float a[4], b[4], k[4], side[4], eye[4], fog[4];
    const float one = lane(load(r.vf[7]), 2);
    _mm_store_ps(a, row(c, kind)), _mm_store_ps(b, row(c, kind + 1)), _mm_store_ps(k, row(c, kind + 2));
    _mm_store_ps(side, load(r.vf[2])), _mm_store_ps(eye, load(r.vf[6])), _mm_store_ps(fog, load(r.vf[18]));
    const float wide = byte(load_u32(more)) * k[1] + k[0], high = 0.0f + (byte(load_u32(more + 4)) * k[3] + k[2]);
    const float q = 0.0f + divide(wide + wide, a[2] - a[0]);
    const float up = (0.0f + a[3]) * high, base = pos[1] + up, crown = base + high;
    const float across = q * (0.0f + (a[2] - a[1])), across2 = q * (0.0f + (a[1] - a[0]));
    const float dx = side[0] * across, dz = side[2] * across, ex = side[0] * across2, ez = side[2] * across2;

    // the six corners, for the test
    const Matrix clip = matrix(c, 46), screen = matrix(c, 50);
    float x = pos[0] + dx, z = pos[2] - dz;
    std::uint32_t beyond = 0;
    const auto test = [&](float px, float py, float pz) {
        const V p = clip(four(px, py, pz, 1)), w = _mm_andnot_ps(all4(-0.0f), www(p));
        beyond |= static_cast<std::uint32_t>(_mm_movemask_ps(_mm_cmpgt_ps(_mm_andnot_ps(all4(-0.0f), p), w))) & 7u;
    };
    test(x, base, z);
    x = x - dx, z = z + dz;
    test(x, base, z);
    x = x - ex, z = z + ez;
    test(x, base, z), test(x, crown, z);
    x = x + ex, z = z - ez;
    test(x, crown, z);
    x = x + dx, z = z - dz;
    test(x, crown, z);

    std::uint8_t *const out = qword(c, top + 772);
    std::memcpy(out, &r.vf[1], 16);
    if (beyond) {
        ps2::vu1native::kick(c, 35);
        r.tpc = 0x1B78;
        return;
    }
    // and for the picture
    alignas(32) float ax[8] = {}, ay[8] = {}, az[8] = {}, far[8];
    const V zero = _mm_setzero_ps();
    const float x0 = pos[0] + dx, z0 = pos[2] - dz, x1 = x0 - dx, z1 = z0 + dz, x2 = x1 - ex, z2 = z1 + ez;
    const float x3 = x2 + ex, z3 = z2 - ez, x4 = x3 + dx, z4 = z3 - dz, top_y = base + high;
    const V s0 = screen(four(x0, base, z0, 1)), s1 = screen(four(x1, base, z1, 1)), s2 = screen(four(x2, base, z2, 1));
    const V s3 = screen(four(x2, top_y, z2, 1)), s4 = screen(four(x3, top_y, z3, 1)), s5 = screen(four(x4, top_y, z4, 1));
    ax[0] = eye[0] - pos[0], ay[0] = eye[1] - base, az[0] = eye[2] - pos[2];
    ax[1] = eye[0] - x2, ay[1] = eye[1] - top_y, az[1] = eye[2] - z2;
    lengths(reinterpret_cast<const F8 *>(ax), reinterpret_cast<const F8 *>(ay), reinterpret_cast<const F8 *>(az), reinterpret_cast<F8 *>(far), 8);
    const auto haze = [&](float d) {
        float f = fog[3] * (d - fog[2]);
        f = f < 255.0f ? f : 255.0f;
        return f > 0.0f ? f : 0.0f;
    };
    const float qa = divide(1.0f, lane(s0, 3)), qb = divide(1.0f, lane(s3, 3));
    const V low = _mm_blend_ps(_mm_mul_ps(s0, all4(qa)), all4(haze(far[0])), 8), up_there = _mm_blend_ps(_mm_mul_ps(s3, all4(qb)), all4(haze(far[1])), 8);
    const auto corner = [&](unsigned i, float s, float t, float inverse, std::uint32_t colour, V at, V depth) {
        std::uint8_t *const o = out + 16 + i * 48;
        put(o, _mm_blend_ps(_mm_mul_ps(_mm_add_ps(four(s, t, one, 0), zero), all4(inverse)), all4(1.0f), 8));
        std::memcpy(o + 16, &r.vf[colour], 12), std::memcpy(o + 28, in + 12, 4);
        put(o + 32, to_int(_mm_mul_ps(_mm_blend_ps(_mm_mul_ps(at, all4(inverse)), depth, 12), all4(16.0f))));
    };
    // the picture's columns: a.z, a.y, a.x; its rows: b.y below, b.x above
    corner(0, a[1], b[1], qa, 4, s1, low);
    corner(1, a[0], b[1], qa, 3, s2, low);
    corner(2, a[0], b[0], qb, 3, s3, up_there);
    corner(3, a[1], b[0], qb, 4, s4, up_there);
    corner(4, a[2], b[0], qb, 5, s5, up_there);
    corner(5, a[2], b[1], qa, 5, s0, low);
    ps2::vu1native::kick(c, top + 772);
    r.tpc = 0x1B48;
}

bool run_prologue(Call &c) {
    if (c.pc != 0x1080) return false;
    const VuFloat mode;
    return prologue(c);
}
bool run_particles(Call &c) {
    if (c.pc != kStub && c.pc != 0x1580 && c.pc != 0x1A38) return false;
    const VuFloat mode;
    return particles(c);
}
bool run_moving_particles(Call &c) {
    if (c.pc != kStub && c.pc != 0x1580 && c.pc != 0x1B60 && c.pc != 0x20F0) return false;
    const VuFloat mode;
    return moving_particles(c);
}
bool run_plants(Call &c) {
    if (c.pc == kStub || c.pc == 0x1580) {
        Vu0Regs &r = c.r;
        const auto put_lanes = [&](unsigned reg, std::uint32_t q, unsigned lanes) {
            for (unsigned i = 0; i < 4; ++i)
                if (lanes >> i & 1u) r.vf[reg].w[i] = word(c, q, i);
        };
        put_lanes(1, 54, 15), put_lanes(2, 56, 13), put_lanes(3, 57, 7), put_lanes(4, 58, 7), put_lanes(5, 59, 7), put_lanes(6, 60, 7), put_lanes(18, 61, 12);
        r.vf[7].w[2] = 0x3F800000u;
        r.tpc = 0x15D0;
        return true;
    }
    if (c.pc != 0x15D0 && c.pc != 0x1B48 && c.pc != 0x1B78) return false;
    const VuFloat mode;
    plant(c);
    return true;
}

using ps2::vu1native::Register;

// without the stub behind it, which belongs to the module that follows; every register it leaves is compared
const Register g_prologue({"prologue", "SLUS-20686", 0x1080, 0x4B0, 0x11BC904FC6FF03B1ull, run_prologue, true, 0xFFFFFFFFu, "vi1 vi2 vi3 vi4 vi5 vi6 vi7"});
const Register g_particles({"particles", "SLUS-20686", 0x1580, 154 * 8, 0x7037EB05E5032585ull, run_particles, true, 0,
                            "@1530 vf1 vf2 vf3 vf4 vf13 vf14 vf15 vf16 @1580 vf1 vf2 vf3 vf4 vf13 vf14 vf15 vf16 @1A38 vf1 vf2 vf3 vf4 vf13 vf14 vf15 vf16", kStub});
const Register g_moving_particles({"particles-moving", "SLUS-20686", 0x1580, 368 * 8, 0xA77B251818AD0E4Eull, run_moving_particles, true, 0,
                                   "@1530 vf17.xyz vf18.zw @1580 vf17.xyz vf18.zw @20F0 vf17.xyz vf18.zw", kStub});
#define kPlantCamera "vf1 vf2.xzw vf3.xyz vf4.xyz vf5.xyz vf6.xyz vf7.z vf18.zw "
const Register g_plants({"plants", "SLUS-20686", 0x1580, 193 * 8, 0x88A3B9C6B3F2F38Aull, run_plants, true, 0, "@15D0 " kPlantCamera "@1B48 " kPlantCamera "@1B78 " kPlantCamera, kStub});

}
