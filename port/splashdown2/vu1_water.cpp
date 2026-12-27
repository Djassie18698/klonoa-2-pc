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
//
// Above 1x the grid is drawn finer (Finer, below). `PS2_VU1_NATIVE=water=coarse` draws the console's grid at every scale.

#include "vu1_simd.hpp"

#include "ps2/video.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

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

// ---- The same water for a picture larger than the console's.
// The grid has one row for every line of the console's picture, but a column is some 13 pixels wide (a third more than the game meant, with
// the 16:9 picture). Two things of that show, the more the larger the picture is:
//   - Where the water ends, or another water lies behind it (a pool in the stadium), the depth jumps from one point to the next. The cell
//     between them falls away behind the wall, and the water ends in steps as wide as a column. Here the steps are only read for where the
//     edge runs: it passes a column (or a row) where they move by one, and straight between two such places. Each water goes on in its own
//     plane as far as that.
//   - The reflection is worked out at the points and drawn straight between them, which bends it at every column. Here the normals between
//     two points lie on a curve through their neighbours, and the reflection is worked out for each.
//   - A row that differs from the ones above and below is a line across the water, and a wave that folds over itself is blended twice.
//     Here every row is a mean with its neighbours, and what a nearer row hides is not drawn.
// The rows of all three sections are kept and drawn when the last one is there (the game leaves out the third section's last row, which lies
// above the picture, and does not start the program again), one texture after the other.
struct Finer {
    static constexpr int kColumns = 58, kRows = 512, kParts = 4, kFine = (kColumns - 1) * kParts + 1, kFineRoom = (kFine + 7) & ~7;
    static constexpr float kJump = 0.12f;  // of the depth: a step within one water is below 1/16, one to another water above 1/4
    bool on = false;
    int stored = 0;
    float depth[kRows][kColumns], x[kRows][kColumns], z[kRows][kColumns], height[kRows][kColumns];

    struct Point {
        __m128 st1, st2;
        __m128i xyzf;
    };
    struct Line {
        Point p[kFineRoom];
        bool curved[kColumns];
    };
    Line lines[2];
    std::vector<__m128i> first, second;  // the two packets

    // what the points of a frame have in common
    float step[3], down[3], origin[3], eye[3], matrix[4][4], normal_y, height_scale, height_base, depth_base, depth_scale, fog_base, fog_scale, s_step, t_step;

    void keep(Call &c, int row) {
        const int section = static_cast<int>(as_float(c.r.vf[7].w[0]) + 1.0f) / 19;
        if (row < 0 || row >= kRows || section < 0 || section > 2) return;
        for (int i = 0; i < static_cast<int>(kRow); ++i) {
            const int at_column = section * 19 + i;
            height[row][at_column] = static_cast<float>(static_cast<std::int32_t>(word(c, kPoints + i, 0)));
            x[row][at_column] = static_cast<float>(static_cast<std::int32_t>(word(c, kPoints + i, 1)));
            z[row][at_column] = static_cast<float>(static_cast<std::int32_t>(word(c, kPoints + i, 2)));
            depth[row][at_column] = static_cast<float>(static_cast<std::int32_t>(word(c, kDepths + i / 4, i & 3)));
        }
        ++stored;
    }

    void constants(Call &c) {
        const Vu0Regs &r = c.r;
        const auto f = [&](std::uint32_t q, unsigned lane) { return as_float(word(c, q, lane)); };
        for (unsigned k = 0; k < 3; ++k) step[k] = f(72, k), down[k] = f(77, k) * f(58, 0), origin[k] = f(65, k), eye[k] = as_float(r.vf[2].w[k]);
        for (unsigned m = 0; m < 4; ++m)
            for (unsigned k = 0; k < 4; ++k) matrix[m][k] = f(73 + m, k);
        normal_y = as_float(r.vf[3].w[1]), height_scale = as_float(r.vf[1].w[1]), height_base = f(63, 0);
        depth_base = as_float(r.vf[6].w[1]), depth_scale = as_float(r.vf[6].w[2]);
        fog_base = f(58, 2), fog_scale = f(58, 3), s_step = f(59, 0), t_step = f(59, 1);
    }

    // `count` points (a multiple of 8) of the grid, as row() works them out; the columns count from the first point on. `under` is the column
    // for ST 2: that texture is the picture of what is under the water, and beside the game's own points there is none of it.
    void points(int count, const float *row, const float *column, const float *under, const float *d, const float *nx, const float *nz, const float *h, Point *out) const {
        const F8 one = splat(1.0f), half = splat(0.5f), zero = _mm256_setzero_ps();
        const auto fma = [](F8 a, F8 b, F8 c) { return _mm256_add_ps(_mm256_mul_ps(a, b), c); };
        for (int g = 0; g < count; g += 8) {
            const F8 col = _mm256_loadu_ps(column + g), line = _mm256_loadu_ps(row + g), t2 = _mm256_mul_ps(splat(t_step), _mm256_add_ps(line, one));
            const F8 far = _mm256_div_ps(one, fma(_mm256_loadu_ps(d + g), splat(depth_scale), splat(depth_base)));
            F8 pos[3], v[3];
            for (unsigned k = 0; k < 3; ++k) pos[k] = fma(fma(splat(step[k]), _mm256_sub_ps(col, one), fma(splat(down[k]), line, splat(origin[k] - eye[k]))), far, splat(eye[k]));
            pos[1] = _mm256_add_ps(pos[1], fma(_mm256_loadu_ps(h + g), splat(height_scale / 4096.0f), splat(height_base)));
            for (unsigned k = 0; k < 3; ++k) v[k] = _mm256_sub_ps(pos[k], splat(eye[k]));
            F8 n[3] = {_mm256_sub_ps(_mm256_loadu_ps(nx + g), splat(127.0f)), splat(normal_y), _mm256_sub_ps(_mm256_loadu_ps(nz + g), splat(127.0f))};
            const auto dot = [&](const F8 *a, const F8 *b) { return fma(a[0], b[0], fma(a[1], b[1], _mm256_mul_ps(a[2], b[2]))); };
            const F8 distance = _mm256_sqrt_ps(dot(v, v)), nq = _mm256_div_ps(one, _mm256_sqrt_ps(dot(n, n))), vq = _mm256_div_ps(one, distance);
            for (unsigned k = 0; k < 3; ++k) n[k] = _mm256_mul_ps(n[k], nq), v[k] = _mm256_mul_ps(v[k], vq);
            const F8 both = dot(n, v), twice = _mm256_add_ps(both, both);
            const F8 rx = _mm256_sub_ps(_mm256_mul_ps(n[0], twice), v[0]), ry = _mm256_sub_ps(_mm256_mul_ps(n[1], twice), v[1]), rz = _mm256_sub_ps(_mm256_mul_ps(n[2], twice), v[2]);
            const F8 rq = _mm256_div_ps(half, _mm256_add_ps(_mm256_andnot_ps(splat(-0.0f), ry), one));
            F8 clip[4];
            for (unsigned k = 0; k < 4; ++k) clip[k] = fma(splat(matrix[0][k]), pos[0], fma(splat(matrix[1][k]), pos[1], fma(splat(matrix[2][k]), pos[2], splat(matrix[3][k]))));
            const F8 q = _mm256_div_ps(one, clip[3]);
            const auto within = [](F8 value, float low, float high) { return _mm256_max_ps(_mm256_min_ps(value, splat(high)), splat(low)); };
            const auto fixed = [](F8 value) { return _mm256_castsi256_ps(_mm256_cvttps_epi32(_mm256_mul_ps(value, splat(16.0f)))); };
            __m128 st1[8], st2[8], xyzf[8];
            quadwords(_mm256_mul_ps(fma(rx, rq, half), q), _mm256_mul_ps(fma(rz, rq, half), q), q, zero, st1);
            quadwords(_mm256_mul_ps(_mm256_mul_ps(splat(s_step), _mm256_loadu_ps(under + g)), q), _mm256_mul_ps(t2, q), q, zero, st2);
            // the picture is 1792 to 2304 by 1824 to 2272: the GS cuts what is a little outside
            quadwords(fixed(within(_mm256_mul_ps(clip[0], q), 1536.0f, 2560.0f)), fixed(within(_mm256_mul_ps(clip[1], q), 1568.0f, 2528.0f)), fixed(within(_mm256_mul_ps(clip[2], q), 0.0f, as_float(0x4B002C80u))),
                      fixed(within(fma(splat(fog_scale), distance, splat(fog_base)), 0.0f, 255.0f)), xyzf);
            for (int i = 0; i < 8; ++i) out[g + i] = {st1[i], st2[i], _mm_castps_si128(xyzf[i])};
        }
    }

    // the depth of the water at (row, column) if it goes on level to another point of the grid
    float level(int row, int column, float at_row, float at_column) const {
        const float d = depth[row][column];
        const float ray = origin[1] + step[1] * static_cast<float>(column - 1) + down[1] * static_cast<float>(row) - eye[1];
        if (std::fabs(ray) < 1e-6f) return d;
        const float base = depth_base / depth_scale;  // what is in proportion to the ray is base + depth
        return d + (d + base) * (step[1] * (at_column - static_cast<float>(column)) + down[1] * (at_row - static_cast<float>(row))) / ray;
    }
    // The same for a point that is drawn. Close to the horizon the ray is next to level, and what it says of its neighbours means nothing: the
    // point could land right before the eye or behind it, and the cell would lie across the picture. From one point to the next the water
    // comes at most to half its distance there.
    float drawn_level(int row, int column, float at_row, float at_column) const {
        const float d = depth[row][column];
        return std::clamp(level(row, column, at_row, at_column), 0.0f, 2.0f * d + depth_base / depth_scale);
    }
    bool together(int row, int column, int other_row, int other_column) const {
        const float a = depth[row][column], b = depth[other_row][other_column];
        return std::fabs(level(row, column, static_cast<float>(other_row), static_cast<float>(other_column)) - b) <= kJump * std::max(a, b);
    }

    // Whether the water at a point is level, as the points around it say (a point alone says nothing). Along a row the depth of level water
    // is the same to within 256 (of 24 bits), from row to row it is what level() says to within 1024. Rapids and falls are far from that:
    // how those go on beyond their last point is not known, and their edges stay the console's.
    bool flat[kRows][kColumns];
    void all_flat(int rows) {
        for (int r = 0; r < rows; ++r)
            for (int i = 0; i < kColumns; ++i) {
                const float d = depth[r][i];
                bool side = false, off_level = false;
                const int beside[4][2] = {{r, i - 1}, {r, i + 1}, {r - 1, i}, {r + 1, i}};
                for (const auto &b : beside) {
                    if (b[0] < 0 || b[0] >= rows || b[1] < 0 || b[1] >= kColumns || !together(r, i, b[0], b[1])) continue;
                    const float off = std::fabs(level(r, i, static_cast<float>(b[0]), static_cast<float>(b[1])) - depth[b[0]][b[1]]);
                    side |= b[0] == r;
                    off_level |= off > (b[0] == r ? 256.0f : 2048.0f);
                }
                flat[r][i] = d > 0.0f && side && !off_level;
            }
    }
    bool sloped(int row, int column) const { return depth[row][column] > 0.0f && !flat[row][column]; }

    void line(int row, Line &out) const {
        alignas(32) float rows[kFineRoom], column[kFineRoom], under[kFineRoom], d[kFineRoom], nx[kFineRoom], nz[kFineRoom], h[kFineRoom];
        // the weights of the four points around, for the places between the two in the middle (Catmull and Rom's curve)
        static constexpr float kWeights[kParts][4] = {{0, 1, 0, 0}, {-0.0703125f, 0.8671875f, 0.2265625f, -0.0234375f}, {-0.0625f, 0.5625f, 0.5625f, -0.0625f}, {-0.0234375f, 0.2265625f, 0.8671875f, -0.0703125f}};
        bool next[kColumns] = {};
        for (int i = 0; i + 1 < kColumns; ++i) next[i] = together(row, i, row, i + 1);
        for (int i = 0; i + 1 < kColumns; ++i) {
            const int before = i > 0 && next[i - 1] ? i - 1 : i, after = i + 2 < kColumns && next[i + 1] ? i + 2 : i + 1;
            for (int k = 0; k < kParts; ++k) {
                const int o = i * kParts + k;
                const float part = static_cast<float>(k) / kParts;
                const float *const w = kWeights[k];
                const auto curve = [&](const float *v) { return w[0] * v[before] + w[1] * v[i] + w[2] * v[i + 1] + w[3] * v[after]; };
                column[o] = static_cast<float>(i) + part;
                under[o] = made[row][i] ? static_cast<float>(i - 1) : made[row][i + 1] ? std::min(column[o], static_cast<float>(i)) : column[o];
                d[o] = depth[row][i] + (depth[row][i + 1] - depth[row][i]) * part;
                nx[o] = curve(x[row]), nz[o] = curve(z[row]), h[o] = curve(height[row]);
            }
        }
        for (int o = kFine - 1; o < kFineRoom; ++o) column[o] = kColumns - 1, under[o] = made[row][kColumns - 1] ? kColumns - 2 : column[o], d[o] = depth[row][kColumns - 1], nx[o] = x[row][kColumns - 1], nz[o] = z[row][kColumns - 1], h[o] = height[row][kColumns - 1];
        std::fill(rows, rows + kFineRoom, static_cast<float>(row));
        points(kFineRoom, rows, column, under, d, nx, nz, h, out.p);
        // whether a straight cell would do: the reflection's place in its texture at the quarters
        for (int i = 0; i + 1 < kColumns; ++i) {
            out.curved[i] = false;
            if (!next[i] || depth[row][i] <= 0.0f || depth[row][i + 1] <= 0.0f) continue;
            const auto place = [&](int o) {
                const __m128 st = out.p[o].st1;
                return _mm_div_ps(st, _mm_shuffle_ps(st, st, 0xAA));
            };
            const __m128 a = place(i * kParts), b = place((i + 1) * kParts);
            for (int k = 1; k < kParts && !out.curved[i]; ++k) {
                const __m128 off = _mm_sub_ps(place(i * kParts + k), _mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(b, a), _mm_set1_ps(static_cast<float>(k) / kParts))));
                out.curved[i] = (_mm_movemask_ps(_mm_cmpgt_ps(_mm_andnot_ps(_mm_set1_ps(-0.0f), off), _mm_set1_ps(0.25f / 128.0f))) & 3) != 0;
            }
        }
    }

    static __m128i tag(std::uint32_t count, bool last) { return _mm_set_epi32(0, 0x412, 0x30024000, static_cast<int>(count | (last ? 0x8000u : 0u))); }
    std::size_t tag_first = 0, tag_second = 0;
    void open() {
        tag_first = first.size(), tag_second = second.size();
        first.push_back(_mm_setzero_si128()), second.push_back(_mm_setzero_si128());
    }
    void vertex(const Point &p) {
        const __m128i v1[3] = {_mm_castps_si128(p.st1), colour[0], p.xyzf}, v2[3] = {_mm_castps_si128(p.st2), colour[1], p.xyzf};
        first.insert(first.end(), v1, v1 + 3), second.insert(second.end(), v2, v2 + 3);
    }
    void close() {
        const std::uint32_t count = static_cast<std::uint32_t>(first.size() - tag_first - 1) / 3;
        first[tag_first] = tag(count, false), second[tag_second] = tag(count, false);
    }
    __m128i colour[2];

    // off the picture to one side
    static bool outside_picture(const Point &a, const Point &b, const Point &c, const Point &d) {
        alignas(16) std::int32_t low[4], high[4];
        _mm_store_si128(reinterpret_cast<__m128i *>(low), _mm_min_epi32(_mm_min_epi32(a.xyzf, b.xyzf), _mm_min_epi32(c.xyzf, d.xyzf)));
        _mm_store_si128(reinterpret_cast<__m128i *>(high), _mm_max_epi32(_mm_max_epi32(a.xyzf, b.xyzf), _mm_max_epi32(c.xyzf, d.xyzf)));
        return high[0] < 1792 * 16 || low[0] > 2304 * 16 || high[1] < 1824 * 16 || low[1] > 2272 * 16;
    }

    // How far a water reaches beyond its last point towards the next one, 0 to 1: to the right and left of a point, to the next row and the one before.
    std::uint8_t reach[4][kRows][kColumns];
    // One line of points (`count`, a step (sr, sc) apart) and the line beside it at (br, bc): the runs in which a point's water ends between the two.
    void edges(std::uint8_t (*out)[kColumns], int row, int column, int sr, int sc, int count, int br, int bc) {
        const auto r = [&](int k) { return row + k * sr; };
        const auto q = [&](int k) { return column + k * sc; };
        const auto ends = [&](int k) { return depth[r(k)][q(k)] > 0.0f && !together(r(k), q(k), r(k) + br, q(k) + bc); };
        const auto goes_on = [&](int k) { return depth[r(k)][q(k)] > 0.0f && depth[r(k + 1)][q(k + 1)] > 0.0f && together(r(k), q(k), r(k + 1), q(k + 1)); };
        for (int k = 0; k < count;) {
            if (!ends(k)) {
                ++k;
                continue;
            }
            int last = k;
            while (last + 1 < count && goes_on(last) && ends(last + 1)) ++last;
            // at each end of the run the edge passes the points beside it (1: the water is there too) or its own (0: the water ends here as well)
            const bool open_before = k == 0, open_after = last + 1 == count;
            float before = !open_before && goes_on(k - 1) ? 1.0f : 0.0f, after = !open_after && goes_on(last) ? 1.0f : 0.0f;
            if (open_before) before = open_after ? 0.5f : after;
            if (open_after) after = before;
            for (int n = k; n <= last; ++n) {
                const float u = (static_cast<float>(n - k) + 0.5f) / static_cast<float>(last - k + 1);
                const float at_n = before != after ? before + (after - before) * u : before == 0.0f ? std::min(u, 1.0f - u) : before == 1.0f ? std::max(u, 1.0f - u) : before;
                out[r(n)][q(n)] = static_cast<std::uint8_t>(at_n * 255.0f + 0.5f);
            }
            k = last + 1;
        }
    }
    void side_edges(int rows) {
        for (int i = 0; i + 1 < kColumns; ++i) edges(reach[0], 0, i, 1, 0, rows, 0, 1), edges(reach[1], 0, i + 1, 1, 0, rows, 0, -1);
    }
    // The points stand for the middles of the columns: an edge lies half a column further to the right than they say. The game's water also
    // ends a little short of the walls: a quarter of a column more, outwards, which the wall hides. Where this takes an edge past the
    // next point, the point changes sides.
    void aside(int rows) {
        std::memset(made, 0, sizeof made);
        for (int r = 0; r < rows; ++r) {
            bool jump[kColumns] = {};
            for (int i = 0; i + 1 < kColumns; ++i) jump[i] = !together(r, i, r, i + 1);
            for (int i = kColumns - 2; i >= 0; --i) {
                if (!jump[i] || (i + 2 < kColumns && jump[i + 1])) continue;
                if (sloped(r, i) || sloped(r, i + 1)) continue;
                const float left = depth[r][i], right = depth[r][i + 1];
                const float place = left > right ? static_cast<float>(reach[0][r][i]) / 255.0f : 1.0f - static_cast<float>(reach[1][r][i + 1]) / 255.0f;
                if (place + (left > right ? 0.75f : 0.25f) < 1.0f) continue;
                depth[r][i + 1] = left > 0.0f ? drawn_level(r, i, static_cast<float>(r), static_cast<float>(i + 1)) : 0.0f;
                x[r][i + 1] = x[r][i], z[r][i + 1] = z[r][i], height[r][i + 1] = height[r][i], made[r][i + 1] = left > 0.0f, flat[r][i + 1] = left > 0.0f;
            }
        }
    }
    // Each row with its two neighbours, 1 2 1. A point that aside() made has nothing of its own: it takes the mean of nine rows.
    bool made[kRows][kColumns];
    float kept[2][3][kColumns];
    void even(int rows) {
        for (int r = 0; r < rows; ++r)
            for (int i = 1; i < kColumns; ++i) {
                if (!made[r][i]) continue;
                float sum[3] = {}, count = 0;
                for (int o = std::max(r - 4, 0); o <= std::min(r + 4, rows - 1); ++o)
                    if (!made[o][i - 1] && depth[o][i - 1] > 0.0f && std::fabs(depth[o][i - 1] - level(r, i, static_cast<float>(o), static_cast<float>(i - 1))) <= kJump * depth[r][i])
                        sum[0] += x[o][i - 1], sum[1] += z[o][i - 1], sum[2] += height[o][i - 1], ++count;
                if (count > 0) x[r][i] = sum[0] / count, z[r][i] = sum[1] / count, height[r][i] = sum[2] / count;
            }
        bool above[kColumns] = {};  // (the row before)
        for (int r = 0; r < rows; ++r) {
            float (&own)[3][kColumns] = kept[r & 1], (&before)[3][kColumns] = kept[~r & 1];
            float *const now[3] = {x[r], z[r], height[r]};
            for (int k = 0; k < 3; ++k) std::memcpy(own[k], now[k], sizeof own[k]);
            for (int i = 0; i < kColumns; ++i) {
                const bool below = r + 1 < rows && together(r, i, r + 1, i);
                const float *const next[3] = {x[r + below] + i, z[r + below] + i, height[r + below] + i};
                for (int k = 0; k < 3; ++k) now[k][i] = 0.5f * own[k][i] + 0.25f * ((above[i] ? before[k][i] : own[k][i]) + (below ? *next[k] : own[k][i]));
                above[i] = below;
            }
        }
    }
    void all_edges(int rows) {
        all_flat(rows);
        side_edges(rows);
        aside(rows);
        side_edges(rows);
        even(rows);
        for (int r = 0; r + 1 < rows; ++r) edges(reach[2], r, 0, 0, 1, kColumns, 1, 0), edges(reach[3], r + 1, 0, 0, 1, kColumns, -1, 0);
    }

    // A cell with more than one water, or with the end of one: each on its own, the farthest first.
    void split(int row, int i) {
        // around the cell
        const int rows[4] = {row, row, row + 1, row + 1}, columns[4] = {i, i + 1, i + 1, i};
        static constexpr int kTowards[4] = {0, 2, 1, 3};  // from a corner to the next: right, next row, left, row before
        static constexpr int kBack[4] = {1, 3, 0, 2};
        bool done[4];
        float d[4];
        for (int k = 0; k < 4; ++k) d[k] = depth[rows[k]][columns[k]], done[k] = d[k] <= 0.0f;
        struct Sheet {
            int from;
            bool own[4];
        } sheets[4];
        int count = 0;
        for (;;) {
            int nearest = -1;
            for (int k = 0; k < 4; ++k)
                if (!done[k] && (nearest < 0 || d[k] > d[nearest])) nearest = k;
            if (nearest < 0) break;
            Sheet &s = sheets[count++];
            s.from = nearest;
            for (int k = 0; k < 4; ++k) {
                s.own[k] = !done[k] && (k == nearest || together(rows[nearest], columns[nearest], rows[k], columns[k]));
                done[k] |= s.own[k];
            }
        }
        while (count--) {
            const Sheet &s = sheets[count];
            alignas(32) float line[8], column[8], under[8], deep[8], nx[8], nz[8], h[8];
            int n = 0;
            const auto add = [&](int like, float at_row, float at_column) {
                line[n] = at_row, column[n] = at_column, under[n] = static_cast<float>(columns[like] - made[rows[like]][columns[like]]), deep[n] = drawn_level(rows[like], columns[like], at_row, at_column);
                nx[n] = x[rows[like]][columns[like]], nz[n] = z[rows[like]][columns[like]], h[n] = height[rows[like]][columns[like]];
                ++n;
            };
            // it goes on under a nearer water: something stands between the two
            const auto has = [&](int k) { return s.own[k] || d[k] > d[s.from]; };
            for (int k = 0; k < 4; ++k) {
                const int next = (k + 1) & 3;
                const float r0 = static_cast<float>(rows[k]), c0 = static_cast<float>(columns[k]), r1 = static_cast<float>(rows[next]), c1 = static_cast<float>(columns[next]);
                if (has(k)) add(s.own[k] ? k : s.from, r0, c0);
                if (has(k) == has(next)) continue;
                const int own = has(k) ? k : next;
                const float far = s.own[own] ? static_cast<float>(reach[has(k) ? kTowards[k] : kBack[k]][rows[own]][columns[own]]) / 255.0f : 1.0f, part = has(k) ? far : 1.0f - far;
                add(s.own[own] ? own : s.from, r0 + (r1 - r0) * part, c0 + (c1 - c0) * part);
            }
            const int corners = n;
            while (n < 8) line[n] = line[0], column[n] = column[0], under[n] = under[0], deep[n] = deep[0], nx[n] = nx[0], nz[n] = nz[0], h[n] = h[0], ++n;
            Point p[8];
            points(8, line, column, under, deep, nx, nz, h, p);
            if (corners < 3 || (outside_picture(p[0], p[1], p[2], p[3]) && (corners < 5 || outside_picture(p[3], p[4], p[std::min(5, corners - 1)], p[0])))) continue;
            open();
            // from one side to the other and back: a strip
            for (int low = 0, high = corners - 1; low <= high; ++low, --high) {
                vertex(p[low]);
                if (low != high) vertex(p[high]);
            }
            close();
        }
    }

    void draw(Call &c, int rows) {
        if (rows < 2) return;
        constants(c);
        all_edges(rows);
        first.clear(), second.clear();
        for (unsigned k = 0; k < 4; ++k) first.push_back(raw(at(c, 50 + k))), second.push_back(raw(at(c, 54 + k)));
        colour[0] = raw(at(c, 70)), colour[1] = raw(at(c, 71));
        Line *near = &lines[0], *far = &lines[1];
        line(0, *near);
        for (int row = 0; row + 1 < rows; ++row, std::swap(near, far)) {  // row 0 is the nearest
            line(row + 1, *far);
            for (int i = 0; i + 1 < kColumns; ++i)
                if (together(row, i, row + 1, i) && together(row, i + 1, row + 1, i + 1))
                    for (int o = i * kParts; o <= (i + 1) * kParts; ++o) far->p[o].xyzf = _mm_blend_epi16(far->p[o].xyzf, _mm_min_epi32(far->p[o].xyzf, near->p[o].xyzf), 0x0C);
            bool strip = false;
            for (int i = 0; i + 1 < kColumns; ++i) {
                const Point *const a = near->p + i * kParts, *const b = far->p + i * kParts;
                const bool whole = together(row, i, row, i + 1) && together(row + 1, i, row + 1, i + 1) && together(row, i, row + 1, i) && together(row, i + 1, row + 1, i + 1);
                if (!whole || outside_picture(a[0], b[0], a[kParts], b[kParts])) {
                    if (strip) close(), strip = false;
                    if (!whole && !outside_picture(a[0], b[0], a[kParts], b[kParts])) {
                        if (sloped(row, i) || sloped(row, i + 1) || sloped(row + 1, i) || sloped(row + 1, i + 1)) open(), vertex(a[0]), vertex(b[0]), vertex(a[kParts]), vertex(b[kParts]), close();
                        else split(row, i);
                    }
                    continue;
                }
                if (!strip) open(), vertex(a[0]), vertex(b[0]), strip = true;
                // (a side that is straight has no points of its own between the ends, so that it meets its neighbour without a gap)
                if (near->curved[i] || far->curved[i])
                    for (int k = 1; k < kParts; ++k) vertex(a[near->curved[i] ? k : 2 * k < kParts ? 0 : kParts]), vertex(b[far->curved[i] ? k : 2 * k < kParts ? 0 : kParts]);
                vertex(a[kParts]), vertex(b[kParts]);
            }
            if (strip) close();
        }
        if (first.size() == 4) return;
        first.push_back(tag(0, true)), second.push_back(tag(0, true));
        ps2::vu1native::send(c, first.data(), static_cast<std::uint32_t>(first.size()));
        ps2::vu1native::send(c, second.data(), static_cast<std::uint32_t>(second.size()));
    }
};
Finer &finer() {
    static Finer f;
    return f;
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
    Finer &fine = finer();
    if (first) {
        set_up(c);
        // (a comparison with the program is about the program's own grid)
        fine.on = ps2::video_scale() > 1 && c.mode != "coarse" && !ps2::vu1native::verifying();
        fine.stored = 0;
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
    if (fine.on) fine.keep(c, static_cast<int>(as_float(r.vf[4].w[1])));
    {
        const VuFloat mode;
        row(c, {at(c, current + first_at), at(c, following + second_at)});
    }
    if (const int all = static_cast<int>(word(c, 59, 2) & 0xFFFFu); fine.on && fine.stored == all * 3 - 1) fine.draw(c, all - 1);
    r.tpc = kResume;
    if (static_cast<std::int16_t>(r.vi[3] - (word(c, 59, 2) & 0xFFFFu) + 2u) <= 0) {
        std::memset(at(c, current + 125), 0, 13 * 16);
        r.vi[1] = static_cast<std::uint16_t>(current);
        if (!fine.on) ps2::vu1native::kick(c, current);
    }
    return true;
}

// what lives across a resume: the eye, the scales, the row and the column
const ps2::vu1native::Register g_water({"water", "SLUS-20686", 0x1580, 453 * 8, 0x412A0DC2F2470CD5ull, run_water, true, 1u << 7,
                                        "@22E8 vf1.y vf2.xyz vf3.y vf4.y vf6.yz vi3 @2390 vi1", kStub});

}
