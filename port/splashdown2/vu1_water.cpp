// Splashdown: Rides Gone Wild (SLUS-20686): Vu1WaterScreenSpaceRenderer, the water surface, as native code (ps2/vu1_native.hpp).
//
// What the module does (453 instructions at 0x1580 of VU1's micro memory, about 1530 starts a frame). The water is a grid in screen
// space, three sections of 19 columns side by side. Every MSCNT brings one row of 20 points: a normal and a height offset as four
// bytes each (from quadword 78) and a depth as an integer (five quadwords from 98). For each point:
//   ray       the point's direction from the eye: origin + column * step (+ row * step), less the eye position
//   position  eye + ray / (base + depth * scale), raised by the height offset
//   ST 1      the reflection of the eye direction on the normal, as a sphere map: 0.5 + 0.5 * R.xz / (|R.y| + 1)
//   ST 2      the grid coordinates (column + 1, row + 1) * step
//   XYZF      position * matrix / w, cut to the clip box, fog from the distance to the eye
// A row is the lower edge of one triangle strip and the upper edge of the next: it is written into two of three rotating output
// buffers (five quadwords of tags, then STQ, RGBAQ, XYZF2 of the two rows in turn), and each buffer holds the strip twice, once per
// texture (138 quadwords apart). From the third row on every start kicks the strip that is complete. After the last row the next
// section starts; after the last section the program ends.
//
// The numbers are the program's bit for bit, the EFU's lengths included (vu1_simd.hpp); `PS2_VU1_NATIVE=water=verify` checks that.
// The first start of a frame (MSCAL, through the stub behind the prologue the strip modules share) moves the constants to where they stay,
// fills the fixed quadwords of the vertices in the three buffers and does the first row.

#include "vu1_simd.hpp"

namespace {

using namespace sd2vu;

constexpr std::uint32_t kStub = 0x1530, kResume = 0x22E8, kEnd = 0x2390;
constexpr std::uint32_t kPoints = 78, kDepths = 98, kDepthFloats = 103, kRow = 20;  // quadwords of data memory; points in a row
constexpr unsigned kLanes = 24, kStored = 21;  // the program works one point past the row (its loop is pipelined) and stores it
constexpr std::uint32_t kLayer = 138, kBuffer = 276;

struct Out {
    std::uint8_t *first, *second;  // where the row goes in the two buffers
};

inline std::uint8_t *at(Call &c, std::uint32_t q) { return c.mem + q * 16; }
inline std::uint32_t word(Call &c, std::uint32_t q, unsigned lane) { return load_u32(at(c, q) + lane * 4); }

// The lengths of the normals (a - 127, y, b - 127) with a and b bytes and one y for the whole game: a grid of water has few different
// ones, so they are kept. `key` is what an entry was made from, y included (0: empty; a real key has bit 16 set).
struct NormalLengths {
    static constexpr std::uint32_t kEntries = 4096;
    std::uint32_t y = 0, key[kEntries] = {};
    float length[kEntries];

    // false: an entry is missing or a component is no byte, the lengths are to be worked out (and handed to put)
    bool get(const std::uint32_t *a, const std::uint32_t *b, std::uint32_t with_y, float *out) {
        if (with_y != y) {
            std::memset(key, 0, sizeof key);
            y = with_y;
        }
        bool all = true;
        for (unsigned i = 0; i < kRow; ++i) {
            const std::uint32_t k = 0x10000u | a[i] << 8 | b[i], slot = (k * 0x9E3779B1u) >> 20;
            all &= key[slot] == k && (a[i] | b[i]) < 256u;
            out[i] = length[slot];
        }
        return all;
    }
    void put(const std::uint32_t *a, const std::uint32_t *b, const float *from) {
        for (unsigned i = 0; i < kRow; ++i) {
            if ((a[i] | b[i]) >= 256u) continue;
            const std::uint32_t k = 0x10000u | a[i] << 8 | b[i], slot = (k * 0x9E3779B1u) >> 20;
            key[slot] = k, length[slot] = from[i];
        }
    }
};
NormalLengths g_normals;

__attribute__((noinline)) void row(Call &c, const Out &out) {
    Vu0Regs &r = c.r;
    // the depths as floats, one per quadword
    const __m128i *const depths = reinterpret_cast<const __m128i *>(at(c, kDepths));
    for (unsigned i = 0; i < 5; ++i) {
        alignas(16) std::uint32_t f[4];
        _mm_store_ps(reinterpret_cast<float *>(f), _mm_cvtepi32_ps(_mm_loadu_si128(depths + i)));
        for (unsigned k = 0; k < 4; ++k) store_u32(at(c, kDepthFloats + i * 4 + k), f[k]);
    }
    const auto constant = [&](std::uint32_t q, unsigned lane) { return splat(word(c, q, lane)); };
    const F8 one = splat(1.0f), half = splat(0.5f);
    const F8 eye[3] = {splat(r.vf[2].w[0]), splat(r.vf[2].w[1]), splat(r.vf[2].w[2])};
    const F8 row_index = splat(r.vf[4].w[1]), row_scale = constant(58, 0);
    F8 origin[3], step[3], matrix[4][4];
    for (unsigned k = 0; k < 3; ++k) {
        step[k] = constant(72, k);
        origin[k] = _mm256_add_ps(constant(65, k), _mm256_mul_ps(_mm256_mul_ps(constant(77, k), row_index), row_scale));
    }
    for (unsigned m = 0; m < 4; ++m)
        for (unsigned k = 0; k < 4; ++k) matrix[m][k] = constant(73 + m, k);
    const F8 next_row = _mm256_add_ps(row_index, one);
    const F8 normal_y = splat(r.vf[3].w[1]), height_scale = splat(r.vf[1].w[1]), height_base = constant(63, 0);
    const F8 depth_base = splat(r.vf[6].w[1]), depth_scale = splat(r.vf[6].w[2]);
    const F8 fog_base = constant(58, 2), fog_scale = constant(58, 3), s_step = constant(59, 0), t2 = _mm256_mul_ps(constant(59, 1), next_row);
    const F8 low_x = splat(1792.0f), low_y = splat(1824.0f), high_x = splat(2304.0f), high_y = splat(2272.0f), high_z = splat(as_float(0x4B002C80u));
    const F8 zero = _mm256_setzero_ps();

    alignas(32) float columns[kLanes + 1];
    columns[0] = _mm256_cvtss_f32(splat(r.vf[7].w[0]));
    for (unsigned i = 0; i < kLanes; ++i) {
        __m128 v = _mm_add_ss(_mm_set_ss(columns[i]), _mm_set_ss(1.0f));
        columns[i + 1] = _mm_cvtss_f32(v);
    }

    constexpr unsigned kGroups = kLanes / 8;
    // [0..2] the normals, [3..5] the directions from the eye
    F8 x[2 * kGroups], y[2 * kGroups], z[2 * kGroups], length[2 * kGroups], pos[3][kGroups];
    alignas(32) std::uint32_t normal_a[kLanes], normal_b[kLanes];
    for (unsigned g = 0; g < kGroups; ++g) {
        I8 height, nx, nz, depth, unused1, unused2;
        columns3(at(c, kPoints + g * 8), height, nx, nz);
        columns3(at(c, kDepthFloats + g * 8), depth, unused1, unused2);
        _mm256_store_si256(reinterpret_cast<I8 *>(normal_a + g * 8), nx), _mm256_store_si256(reinterpret_cast<I8 *>(normal_b + g * 8), nz);
        x[g] = _mm256_sub_ps(_mm256_cvtepi32_ps(nx), splat(127.0f));
        y[g] = normal_y;
        z[g] = _mm256_sub_ps(_mm256_cvtepi32_ps(nz), splat(127.0f));
        const F8 q = reciprocal(_mm256_add_ps(depth_base, _mm256_mul_ps(clamp(_mm256_castsi256_ps(depth)), depth_scale)));
        const F8 column = _mm256_load_ps(columns + g * 8);
        const F8 raise = _mm256_add_ps(_mm256_mul_ps(height_scale, _mm256_mul_ps(_mm256_cvtepi32_ps(height), splat(1.0f / 4096.0f))), height_base);
        for (unsigned k = 0; k < 3; ++k) {
            const F8 ray = _mm256_sub_ps(_mm256_add_ps(_mm256_mul_ps(step[k], column), origin[k]), eye[k]);
            pos[k][g] = _mm256_add_ps(_mm256_mul_ps(ray, q), eye[k]);
        }
        pos[1][g] = _mm256_add_ps(pos[1][g], raise);
        x[kGroups + g] = _mm256_sub_ps(pos[0][g], eye[0]);
        y[kGroups + g] = _mm256_sub_ps(pos[1][g], eye[1]);
        z[kGroups + g] = _mm256_sub_ps(pos[2][g], eye[2]);
    }
    // the lanes past what is stored must not cost time with whatever lies there
    for (F8 *const v : {x + kGroups, y + kGroups, z + kGroups})
        for (unsigned i = kStored; i < kLanes; ++i) std::memcpy(reinterpret_cast<float *>(v) + i, v, 4);
    lengths(x + kGroups, y + kGroups, z + kGroups, length + kGroups, kLanes);
    if (!g_normals.get(normal_a, normal_b, r.vf[3].w[1], reinterpret_cast<float *>(length))) {
        lengths(x, y, z, length, kLanes);
        g_normals.put(normal_a, normal_b, reinterpret_cast<const float *>(length));
    } else {
        // the point past the row: what lies there is no normal
        float *const all = reinterpret_cast<float *>(length);
        ps2::Reg128 v{};
        std::memcpy(&v.w[0], reinterpret_cast<const float *>(x) + kRow, 4);
        std::memcpy(&v.w[1], reinterpret_cast<const float *>(y) + kRow, 4);
        std::memcpy(&v.w[2], reinterpret_cast<const float *>(z) + kRow, 4);
        all[kRow] = as_float(ps2::vuops::efu_root(ps2::vuops::efu_squares(v)));
    }
    for (unsigned g = 0; g < kGroups; ++g) {
        const F8 nq = reciprocal(length[g]), distance = length[kGroups + g], vq = reciprocal(distance);
        const F8 nx = _mm256_mul_ps(x[g], nq), ny = _mm256_mul_ps(y[g], nq), nz = _mm256_mul_ps(z[g], nq);
        const F8 vx = _mm256_mul_ps(x[kGroups + g], vq), vy = _mm256_mul_ps(y[kGroups + g], vq), vz = _mm256_mul_ps(z[kGroups + g], vq);
        const F8 dot = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(nx, vx), _mm256_mul_ps(ny, vy)), _mm256_mul_ps(nz, vz)), twice = _mm256_add_ps(dot, dot);
        const F8 rx = _mm256_sub_ps(_mm256_mul_ps(nx, twice), vx), ry = _mm256_sub_ps(_mm256_mul_ps(ny, twice), vy), rz = _mm256_sub_ps(_mm256_mul_ps(nz, twice), vz);
        const F8 rq = reciprocal(_mm256_add_ps(_mm256_andnot_ps(splat(-0.0f), ry), one));
        const F8 s1 = _mm256_add_ps(_mm256_mul_ps(_mm256_mul_ps(rx, rq), half), half), t1 = _mm256_add_ps(_mm256_mul_ps(_mm256_mul_ps(rz, rq), half), half);
        F8 clip[4];
        for (unsigned k = 0; k < 4; ++k)
            clip[k] = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(matrix[0][k], pos[0][g]), _mm256_mul_ps(matrix[1][k], pos[1][g])), _mm256_mul_ps(matrix[2][k], pos[2][g])), matrix[3][k]);
        const F8 q = reciprocal(clip[3]);
        const F8 px = _mm256_max_ps(_mm256_min_ps(_mm256_mul_ps(clip[0], q), high_x), low_x), py = _mm256_max_ps(_mm256_min_ps(_mm256_mul_ps(clip[1], q), high_y), low_y);
        const F8 pz = _mm256_max_ps(_mm256_min_ps(_mm256_mul_ps(clip[2], q), high_z), zero);
        const F8 fog = _mm256_max_ps(_mm256_min_ps(_mm256_add_ps(_mm256_mul_ps(fog_scale, distance), fog_base), splat(255.0f)), zero);
        const F8 s2 = _mm256_mul_ps(s_step, _mm256_loadu_ps(columns + g * 8 + 1));
        const auto fixed = [](F8 v) { return _mm256_castsi256_ps(_mm256_cvttps_epi32(_mm256_mul_ps(v, _mm256_set1_ps(16.0f)))); };
        __m128 st1[8], st2[8], xyzf[8];
        quadwords(_mm256_mul_ps(s1, q), _mm256_mul_ps(t1, q), q, zero, st1);
        quadwords(_mm256_mul_ps(s2, q), _mm256_mul_ps(t2, q), q, zero, st2);
        quadwords(fixed(px), fixed(py), fixed(pz), fixed(fog), xyzf);
        for (unsigned i = 0; i < 8 && g * 8 + i < kStored; ++i) {
            const std::size_t o = (g * 8 + i) * 6 * 16;
            for (std::uint8_t *const p : {out.first + o, out.second + o}) {
                store_xyz(p, st1[i]);
                _mm_storeu_ps(reinterpret_cast<float *>(p + 2 * 16), xyzf[i]);
                store_xyz(p + kLayer * 16, st2[i]);
                _mm_storeu_ps(reinterpret_cast<float *>(p + (kLayer + 2) * 16), xyzf[i]);
            }
        }
    }
    r.vf[4].w[1] = as_bits(_mm256_cvtss_f32(next_row));
    std::memcpy(at(c, 64), &r.vf[7], 16);
}

// The next section: 19 columns on.
__attribute__((noinline)) std::uint32_t next_section(std::uint32_t column) { return as_bits(_mm_cvtss_f32(_mm_add_ss(_mm_set_ss(_mm256_cvtss_f32(splat(column))), _mm_set_ss(19.0f)))); }

// The constants of a frame, from the packet (58-75) to their places.
void set_up(Call &c) {
    Vu0Regs &r = c.r;
    std::uint8_t in[18][16];
    std::memcpy(in, at(c, 58), sizeof in);
    const auto from = [&](std::uint32_t q) { return in[q - 58]; };
    const auto lanes = [&](unsigned reg, std::uint32_t q, unsigned first, unsigned count) { std::memcpy(&r.vf[reg].w[first], from(q) + first * 4, count * 4); };
    lanes(1, 62, 1, 1), lanes(2, 64, 0, 3), lanes(3, 65, 0, 4), lanes(6, 75, 1, 2);
    std::memcpy(at(c, 65), from(72), 12), std::memcpy(at(c, 72), from(71), 12), std::memcpy(at(c, 77), from(70), 12);
    std::memcpy(at(c, 70), from(73), 16), std::memcpy(at(c, 71), from(74), 16);
    std::memcpy(at(c, 60), from(67), 16), std::memcpy(at(c, 61), from(68), 16), std::memcpy(at(c, 62), from(69), 16);
    for (unsigned i = 0; i < 4; ++i) std::memcpy(at(c, 73 + i), from(58 + i), 16);
    std::memcpy(at(c, 58), from(65), 4), std::memcpy(at(c, 58) + 8, from(65) + 8, 8);
    std::memcpy(at(c, 59), from(66), 16);
    store_u32(at(c, 59) + 8, static_cast<std::uint32_t>(_mm_extract_epi32(to_int(_mm_loadu_ps(reinterpret_cast<const float *>(from(66)))), 2)));
    store_u32(at(c, 66) + 4, load_u32(from(63) + 4) & 0xFFFFu);
    // the colours, which stay the same
    for (std::uint32_t q = 190; q < 190 + 40 * 3; q += 3)
        for (std::uint32_t b = 0; b < 3 * kBuffer; b += kBuffer) std::memcpy(at(c, q + b), from(73), 16), std::memcpy(at(c, q + b + kLayer), from(74), 16);
    for (unsigned i = 0; i < 4; ++i) r.vf[7].w[i] = i < 3 ? 0xBF800000u : 0u;
}

bool run_water(Call &c) {
    Vu0Regs &r = c.r;
    if (c.pc == kEnd) {  // started again after the last section: it only counts that
        r.vi[1] = static_cast<std::uint16_t>(r.vi[1] + 1u);
        store_u32(at(c, 0), r.vi[1]);
        r.tpc = kEnd;
        return true;
    }
    const bool first = c.pc == kStub || c.pc == 0x1580;
    if (!first && c.pc != kResume) return false;
    std::uint32_t current = 0, following = 0, last = 0, first_at = 8, second_at = 5, rows = 0;
    if (first) {
        set_up(c);
    } else {
        // the buffers are used in turn
        current = word(c, 68, 0) & 0xFFFFu, following = word(c, 69, 0) & 0xFFFFu, last = word(c, 67, 0) & 0xFFFFu;
        for (const std::uint32_t b : {current, following, last})
            if (b < kDepthFloats + kLanes || b + kBuffer > kQwords) return false;  // not the layout this was written for: the program itself
        rows = (r.vi[3] - 1u) & 0xFFFFu;
        store_u32(at(c, 67), current), store_u32(at(c, 68), following), store_u32(at(c, 69), last);
    }
    if (rows) {
        r.vi[3] = static_cast<std::uint16_t>(rows);
    } else {
        if (!first) {
            // the last row of a section is out
            const std::uint32_t sections = (word(c, 66, 1) - 1u) & 0xFFFFu;
            ps2::vu1native::kick(c, 62);
            ps2::vu1native::kick(c, 62);
            {
                const VuFloat mode;
                r.vf[7].w[0] = next_section(r.vf[7].w[0]);
            }
            store_u32(at(c, 66) + 4, sections);
            if (!sections) {
                r.vi[3] = 0;
                r.vi[1] = 0;
                r.tpc = kEnd;
                return true;
            }
        }
        // tags and fixed quadwords of the three buffers
        current = 184, following = current + kBuffer, last = following + kBuffer;
        first_at = 5, second_at = 8;
        store_u32(at(c, 67), current), store_u32(at(c, 68), following), store_u32(at(c, 69), last);
        for (const std::uint32_t b : {current, following, last}) {
            std::memcpy(at(c, b), at(c, 50), 4 * 16);
            std::memcpy(at(c, b + 4), at(c, 60), 16);
            std::memcpy(at(c, b + kLayer), at(c, 54), 4 * 16);
            std::memcpy(at(c, b + kLayer + 4), at(c, 61), 16);
        }
        r.vi[3] = static_cast<std::uint16_t>(word(c, 59, 2));
        r.vf[4].w[1] = 0;
    }
    {
        const VuFloat mode;
        row(c, {at(c, current + first_at), at(c, following + second_at)});
    }
    r.tpc = kResume;
    if (static_cast<std::int16_t>(r.vi[3] - (word(c, 59, 2) & 0xFFFFu) + 2u) <= 0) {
        std::memset(at(c, current + 125), 0, 13 * 16);
        r.vi[1] = static_cast<std::uint16_t>(current);
        ps2::vu1native::kick(c, current);
    }
    return true;
}

// what lives across a resume: the eye, the scales, the row and the column
const ps2::vu1native::Register g_water({"water", "SLUS-20686", 0x1580, 453 * 8, 0x412A0DC2F2470CD5ull, run_water, true, 1u << 7,
                                        "@22E8 vf1.y vf2.xyz vf3.y vf4.y vf6.yz vi3 @2390 vi1", kStub});

}
