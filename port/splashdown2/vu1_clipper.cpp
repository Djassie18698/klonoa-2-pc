// Splashdown: Rides Gone Wild's triangle clipper (the program at 0x0080 of VU1's code memory) as native code.
//
// Every strip module calls it from the middle of its loop, for a triangle that crosses a side of the view and may not be left to the
// GS (flag 1 of the object). It cuts the triangle against the six planes in turn (a polygon goes from one of two buffers to the other),
// projects what is left, drops it if it faces away (flag 0x20), kicks it as a fan and goes back to the loop.
// In data memory: the corners in clip space at 74 + 1, 76 - 1 (which of the two comes first changes with every vertex) and 78, their
// packet entries just before the place 79.x names, the caller's registers at 80-82 and 83-98, the two buffers from 106 and 134 on
// (a tag, then position, colour and texture for each corner). The registers come back as they were.
#include "vu1_simd.hpp"

namespace {

using namespace sd2vu;

static_assert(kSaveArea == 80 && kSaveEnd == 99);

// CLIPw: six more bits in the flag, +x -x +y -y +z -z from bit 0.
inline std::uint32_t outside(V v) {
    const V w = _mm_andnot_ps(_mm_set1_ps(-0.0f), www(v));
    const unsigned more = static_cast<unsigned>(_mm_movemask_ps(_mm_cmpgt_ps(v, w))), less = static_cast<unsigned>(_mm_movemask_ps(_mm_cmplt_ps(v, _mm_sub_ps(_mm_setzero_ps(), w))));
    const auto spread = [](unsigned m) { return (m & 1u) | (m & 2u) << 1 | (m & 4u) << 2; };
    return spread(more) | spread(less) << 1;
}

struct Corner {
    V place, colour, texture;
};

inline Corner corner(const std::uint8_t *q) { return {clamp4(raw(q)), clamp4(raw(q + 16)), clamp4(raw(q + 32))}; }

constexpr std::uint32_t kBuffer[2] = {107, 135};

}

__attribute__((noinline)) void sd2vu::clip_triangle(Call &c) {
    std::uint8_t *const m = c.mem;
    Vu0Regs &r = c.r;
    const std::uint32_t entries = load_u32(m + 79 * 16) & 0xFFFFu;
    const std::int32_t side = static_cast<std::int16_t>(load_u32(m + 79 * 16 + 4));

    std::uint32_t flag = r.clip;
    const auto test = [&](V v) __attribute__((always_inline)) { return flag = ((flag << 6) | outside(v)) & 0xFFFFFFu; };

    unsigned buffer = load_u32(m + 106 * 16) & 0xFFFFu ? 1 : 0;
    std::uint8_t *out = m + kBuffer[buffer] * 16;
    std::uint32_t beyond = 0;
    const std::uint32_t places[3] = {static_cast<std::uint32_t>(75 + side), static_cast<std::uint32_t>(75 - side), 78};
    float last_w = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const V place = clamp4(raw(m + places[i] * 16));
        const std::uint8_t *const st = qword(c, entries - 9 + i * 3), *const rgba = qword(c, entries - 8 + i * 3), *const xyz = qword(c, entries - 7 + i * 3);
        const __m128i colour = _mm_srai_epi32(_mm_slli_epi32(raw(rgba), 16), 16);
        last_w = static_cast<float>(load_u32(xyz + 12) & 0xFF0u) * 0.0625f;
        const V texture = _mm_blend_ps(_mm_mul_ps(clamp4(raw(st)), www(place)), _mm_set1_ps(last_w), 8);
        beyond |= test(place);
        put(out, raw(m + places[i] * 16)), put(out + 16, _mm_cvtepi32_ps(colour)), put(out + 32, texture);
        out += 48;
    }
    ps2::vu1native::kick(c, 35);

    unsigned corners = 3;
    // -z +z -y +y -x +x: the bit of the plane, the lane
    struct Plane {
        unsigned bit, lane;
    };
    for (const auto [bit, lane] : {Plane{5, 2}, Plane{4, 2}, Plane{3, 1}, Plane{2, 1}, Plane{1, 0}, Plane{0, 0}}) {
        if (!(beyond >> bit & 1u)) continue;
        const std::uint8_t *in = m + kBuffer[buffer] * 16;
        const std::uint8_t *const end = out;
        buffer ^= 1u;
        out = m + kBuffer[buffer] * 16;
        const unsigned count = corners;
        corners = 0, beyond = 0;
        const std::uint8_t *a_at = end - 48;
        Corner a = corner(a_at), b = corner(in);
        test(a.place), test(b.place);
        const auto distance = [&](V v) __attribute__((always_inline)) {
            alignas(16) float f[4];
            _mm_store_ps(f, v);
            return bit & 1u ? f[lane] + f[3] : f[lane] - f[3];
        };
        // a corner as it lies in memory (LQ, SQ): the bits stay as they are
        const auto keep = [&](const std::uint8_t *at, V place, bool tested) __attribute__((always_inline)) {
            std::memmove(out, at, 48);
            out += 48, ++corners;
            if (tested) beyond |= test(place);
        };
        for (unsigned i = 0; i < count; ++i) {
            const bool a_out = flag >> (6 + bit) & 1u, b_out = flag >> bit & 1u;
            if (!a_out && !b_out) {
                keep(a_at, a.place, bit != 0);
            } else if (a_out != b_out) {
                const float da = distance(a.place), db = distance(b.place), all = da - db;
                const Corner step{_mm_sub_ps(b.place, a.place), _mm_sub_ps(b.colour, a.colour), _mm_sub_ps(b.texture, a.texture)};
                const Corner &from = a_out ? b : a;
                if (!a_out) keep(a_at, a.place, true);
                const V t = _mm_set1_ps(divide(a_out ? db : da, all)), zero = _mm_setzero_ps();
                const auto on = [&](V v, V s) __attribute__((always_inline)) { return _mm_add_ps(_mm_add_ps(v, zero), _mm_mul_ps(s, t)); };
                const Corner cut{on(from.place, step.place), on(from.colour, step.colour), on(from.texture, step.texture)};
                put(out, cut.place), put(out + 16, cut.colour), put(out + 32, cut.texture);
                out += 48, ++corners;
                beyond |= test(cut.place);
            }
            a_at = in, a = b;
            in += 48;
            b = corner(in);  // after the last corner: what happens to lie there (only its flags are kept)
            test(a.place), test(b.place);
        }
        if (!corners) break;
    }

    if (corners) {  // then there are three at least: a corner that stays has a cut one or another that stays on each side
        const std::uint8_t *in = m + kBuffer[buffer] * 16;
        buffer ^= 1u;
        const std::uint32_t tag_at = kBuffer[buffer] - 1;
        const std::uint32_t tag[4] = {corners | 0x8000u, 0x3002C000u, 0x412u, 0};
        std::memcpy(m + tag_at * 16, tag, 16);
        store_u32(m + (kBuffer[buffer ^ 1u] - 1) * 16, 0);
        const V scale = clamp4(raw(m + 43 * 16)), centre = clamp4(raw(m + 44 * 16));
        std::uint8_t *const first = m + kBuffer[buffer] * 16;
        out = first;
        for (unsigned i = 0; i < corners; ++i, in += 48, out += 48) {
            const Corner k = corner(in);
            const float w = _mm_cvtss_f32(www(k.place));
            const V q = _mm_set1_ps(divide(1.0f, w));
            const V at = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(scale, k.place), _mm_mul_ps(centre, www(k.place))), q);
            put(out, _mm_blend_ps(_mm_mul_ps(k.texture, q), _mm_set1_ps(last_w), 8));
            put(out + 16, to_int(k.colour));
            put(out + 32, to_int(_mm_mul_ps(_mm_blend_ps(at, k.texture, 8), _mm_set1_ps(16.0f))));
        }
        bool seen = true;
        if (load_u32(m + 41 * 16) & 0x20u) {  // the polygon's area on the screen, from its first corner
            const auto place = [&](unsigned i) { return _mm_mul_ps(_mm_cvtepi32_ps(raw(first + i * 48 + 32)), _mm_set1_ps(0.0625f)); };
            alignas(16) float a[4], b[4];
            const V origin = place(0);
            _mm_store_ps(a, _mm_sub_ps(place(1), origin));
            float area = 0;
            for (unsigned i = 2; i < corners; ++i) {
                _mm_store_ps(b, _mm_sub_ps(place(i), origin));
                area = (a[0] * b[1] + area) - b[0] * a[1];
                a[0] = b[0], a[1] = b[1];
            }
            seen = (as_bits(area) >> 31 != 0) != (side < 0);
        }
        if (seen) ps2::vu1native::kick(c, tag_at);
    }
    for (const std::uint32_t at : places) test(clamp4(raw(m + at * 16)));
    r.clip = flag;
}

namespace {

bool run(Call &c) {
    std::uint8_t *const m = c.mem;
    Vu0Regs &r = c.r;
    const std::int32_t side = static_cast<std::int16_t>(load_u32(m + 79 * 16 + 4));
    if (side != 1 && side != -1) return false;
    // the caller's registers
    const std::uint32_t saved[10] = {r.vi[5], r.vi[6], r.vi[2], r.vi[3], r.vi[4], r.vi[8], r.vi[7], r.vi[9], r.vi[10], r.vi[1]};
    std::memcpy(m + kSaveArea * 16, saved, sizeof saved);
    constexpr unsigned kSaved[16] = {4, 9, 10, 5, 11, 12, 1, 2, 3, 6, 7, 8, 16, 13, 14, 15};
    for (unsigned i = 0; i < 16; ++i) std::memcpy(m + (83 + i) * 16, &r.vf[kSaved[i]], 16);
    const VuFloat mode;
    clip_triangle(c);
    r.tpc = r.vi[15] * 8u & 16383u;
    return true;
}

// all registers, at the place the program goes back to
const ps2::vu1native::Register g_clipper{{.name = "clipper", .game = "SLUS-20686", .address = 0x0080, .size = 0x0FF0, .hash = 0x67DF360DC293AE42ull, .run = run, .on_by_default = true,
                                          .vf_checked = 0xFFFFFFFFu, .live = "vi1 vi2 vi3 vi4 vi5 vi6 vi7 vi8 vi9 vi10 vi11 vi12 vi13 vi14 vi15 clip", .inner = true}};

}
