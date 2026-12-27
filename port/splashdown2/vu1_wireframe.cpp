// Splashdown: Rides Gone Wild (SLUS-20686): the VU1 modules for looking at the engine from inside, as native code: the wireframes of
// the 2D modules, of the terrain and of the triangle strips, and lines. Their programs lie on the disc with the others, but no material
// of the game names them: nothing in the game could be compared, only made-up batches.
//
//   icon-wire, iconnost-wire   as vu1_icon.cpp: the edges of quads, of a list and of a strip of triangles, and strips of lines
//   terrain-wire               a strip of the terrain with the heights from a table, then its edges
//   strip-wire                 the edges of a triangle strip (positions and texture coordinates as in vu1_strips.cpp), cut at the view
//   lines                      single lines, cut at the view
//   nop                        nothing: it waits for the next batch and draws none

#include "vu1_simd.hpp"

namespace {

using namespace sd2vu;

constexpr std::uint32_t kStub = 0x1530;  // where the resident prologue stops; a stub there jumps to the module
constexpr std::uint32_t kAway = 0x8001;  // the "no triangle" bit as these programs write it
constexpr std::uint32_t kLimit = 4080;   // the fog of XYZF2 at its largest

inline std::uint32_t word(Call &c, std::uint32_t q, unsigned lane) { return load_u32(qword(c, q) + lane * 4); }
inline V row(Call &c, std::uint32_t q) { return clamp4(raw(qword(c, q))); }
inline V get(const ps2::Reg128 &r) { return clamp4(raw(reinterpret_cast<const std::uint8_t *>(&r))); }
inline void put(ps2::Reg128 &r, V v) { sd2vu::put(reinterpret_cast<std::uint8_t *>(&r), v); }
inline void put_raw(ps2::Reg128 &r, __m128i v) { sd2vu::put(reinterpret_cast<std::uint8_t *>(&r), v); }
using sd2vu::put;
template <unsigned k>
inline V lane(V v) { return _mm_shuffle_ps(v, v, k * 0x55); }
inline float at(V v, unsigned k) {
    alignas(16) float f[4];
    _mm_store_ps(f, v);
    return f[k];
}
inline V madd(V acc, V a, V b) { return _mm_add_ps(acc, _mm_mul_ps(a, b)); }
inline V with_w(V v, float w) { return _mm_insert_ps(v, _mm_set_ss(w), 0x30); }
// m0 * x + m1 * y + m2 * z + m3 * w, in that order
inline V times(const V (&m)[4], V v) { return madd(madd(madd(_mm_mul_ps(m[0], lane<0>(v)), m[1], lane<1>(v)), m[2], lane<2>(v)), m[3], lane<3>(v)); }

// ---- Edges cut at the view (strip-wire, lines).
struct End {
    V place, colour, texture;
};
// A line's two ends brought inside the view, one plane after the other; false: nothing of it is inside.
bool cut(End &a, End &b) {
    std::uint32_t outside_a = outside(a.place), outside_b = outside(b.place);
    for (unsigned bit = 6; bit--;) {  // -z +z -y +y -x +x
        if (!((outside_a | outside_b) >> bit & 1u)) continue;
        if ((outside_a & outside_b) >> bit & 1u) return false;
        const unsigned k = bit / 2;
        const bool negative = bit & 1u;
        const float ax = at(a.place, k), aw = at(a.place, 3), bx = at(b.place, k), bw = at(b.place, 3);
        const float before = negative ? ax + aw : ax - aw, all = negative ? (before - bx) - bw : (before - bx) + bw;
        const V t = _mm_set1_ps(divide(before, all));
        const auto between = [&](V from, V to) { return _mm_sub_ps(from, _mm_mul_ps(_mm_sub_ps(from, to), t)); };
        const End on{between(a.place, b.place), between(a.colour, b.colour), between(a.texture, b.texture)};
        ((as_bits(all) >> 31 != 0) == negative ? a : b) = on;
        outside_a = outside(a.place), outside_b = outside(b.place);
    }
    return true;
}
// The first test: 0 whole, 1 to be cut, 2 not to be drawn. The GS cuts what stays within the guard band.
unsigned judge(V a, V b, V band) {
    constexpr std::uint32_t kSides = 0x2F;  // all but +z
    const std::uint32_t x = outside(a), y = outside(b);
    if (!((x | y) & kSides)) return 0;
    if (x & y) return 2;
    return ((outside(_mm_mul_ps(a, band)) | outside(_mm_mul_ps(b, band))) & kSides) ? 1 : 0;
}
struct Screen {
    V scale, centre;
    V operator()(V p, V q) const { return _mm_mul_ps(madd(_mm_mul_ps(scale, p), centre, lane<3>(p)), q); }
};
inline V one_over_w(V p) { return _mm_set1_ps(divide(1.0f, at(p, 3))); }

// ---- strip-wire
struct Vertex {
    std::uint8_t *stq, *colour, *xyz;
};
__attribute__((noinline)) bool strip_wire(Call &c, bool first) {
    Vu0Regs &r = c.r;
    const std::uint32_t n = word(c, c.top, 0) & 0x7FFFu;
    const bool skinned = static_cast<std::int16_t>(word(c, 37, 3)) > 0;
    const std::uint32_t out = c.top + (skinned ? 99 : 215), pos = c.top + 1, uv = pos + 2 * n;
    if (n < 2 || n > 200 || out + 1 + n * 3 + 6 > kQwords || uv + n > kQwords) return false;
    if (first)
        for (unsigned i = 0; i < 4; ++i) put_raw(r.vf[13 + i], raw(qword(c, 59 + i)));
    const std::uint32_t tag[4] = {0, 0x3000C000u, 0x412u, 0};
    std::memcpy(qword(c, out), tag, 16);
    const Screen screen{get(r.vf[25]), get(r.vf[26])};
    const V band = get(r.vf[27]), size = _mm_set1_ps(at(row(c, 42), 2));
    const std::uint32_t w3 = r.vf[3].w[3], w6 = r.vf[6].w[3];
    const auto load = [&](std::uint32_t v) {
        const __m128i p = raw(qword(c, pos + v));
        const std::uint32_t own = static_cast<std::uint32_t>(_mm_extract_epi32(p, 3)) & 0x7FFFu;
        if (skinned)
            for (unsigned i = 0; i < 4; ++i) put_raw(r.vf[13 + i], raw(qword(c, 147 + own + i)));
        const V x = _mm_cvtepi32_ps(p);
        End e;
        e.place = madd(madd(madd(get(r.vf[16]), get(r.vf[13]), lane<0>(x)), get(r.vf[14]), lane<1>(x)), get(r.vf[15]), lane<2>(x));
        e.colour = _mm_set1_ps(128.0f);
        const V t = _mm_mul_ps(_mm_cvtepi32_ps(raw(qword(c, uv + v))), size);
        e.texture = _mm_blend_ps(t, _mm_setr_ps(0, 0, 1.0f, 255.0f), 12);
        return e;
    };
    const auto cleared = [&](std::uint32_t v) { return !(word(c, pos + v, 3) & 0x8000u); };
    std::uint32_t at_out = out + 1, done = 0, left = (n - 2) * 4 + 2;
    const auto edge = [&](std::uint32_t from, std::uint32_t to) {
        End e[2] = {load(from), load(to)};
        __m128i q[2][3];
        const auto finish = [&] {
            for (unsigned i = 0; i < 2; ++i) {
                const V by = one_over_w(e[i].place);
                const V p = _mm_mul_ps(_mm_blend_ps(screen(e[i].place, by), e[i].texture, 8), _mm_set1_ps(16.0f));
                q[i][0] = _mm_insert_epi32(_mm_castps_si128(_mm_mul_ps(e[i].texture, by)), static_cast<int>(i ? w6 : w3), 3);
                q[i][1] = to_int(e[i].colour);
                const __m128i whole = to_int(p);
                q[i][2] = _mm_blend_epi16(whole, _mm_max_epi32(whole, _mm_setzero_si128()), 0x30);  // z: not below zero
            }
        };
        finish();
        const unsigned verdict = judge(e[0].place, e[1].place, band);
        if (verdict == 2 || (verdict == 1 && !cut(e[0], e[1])))
            for (auto &end : q) end[2] = _mm_insert_epi32(end[2], static_cast<int>(0xFFFF8000u), 3);
        else if (verdict == 1)
            finish();
        for (unsigned i = 0; i < 2; ++i)
            for (unsigned k = 0; k < 3; ++k) put(qword(c, at_out++), q[i][k]);
        done += 2;
    };
    std::uint32_t v = 0;
    for (;;) {
        // from every vertex to the next, and to the one after that; not where the strip starts again
        for (bool full = false; !full;) {
            const bool b = cleared(v + 1);
            if (b || !cleared(v)) edge(v, v + 1);
            else {
                load(v + 1);
                left -= 2;
            }
            ++v;
            if (done == left) break;
            if (cleared(v + 1)) edge(v - 1, v + 1);
            else {
                load(v + 1);
                left -= 2;
            }
            full = static_cast<std::int32_t>(out + 1 + n * 3) - static_cast<std::int32_t>(at_out) < 12 || done == left;
        }
        store_u32(qword(c, out), (done + 0x8000u) & 0xFFFFu);
        ps2::vu1native::kick(c, out);
        if (done == left) break;
        left -= done, done = 0, at_out = out + 1;
        ps2::vu1native::kick(c, 35);
    }
    return true;
}
bool run_strip_wire(Call &c) {
    if (c.pc != kStub && c.pc != 0x1580 && c.pc != 0x1C30) return false;
    const VuFloat mode;
    if (!strip_wire(c, c.pc != 0x1C30)) return false;
    c.r.tpc = 0x1C30;
    return true;
}

// ---- lines
__attribute__((noinline)) bool lines(Call &c, bool first) {
    Vu0Regs &r = c.r;
    const std::uint32_t n = word(c, c.top, 0) & 0x7FFFu, out = c.top + 215;
    if (n < 2 || (n & 1u) || c.top + 1 + n * 2 > kQwords || out + 1 + n * 3 > kQwords) return false;
    if (first)
        for (unsigned i = 0; i < 4; ++i) put_raw(r.vf[13 + i], raw(qword(c, 59 + i)));
    put(qword(c, out), raw(qword(c, c.top)));
    const V m[4] = {get(r.vf[13]), get(r.vf[14]), get(r.vf[15]), get(r.vf[16])};
    const Screen screen{get(r.vf[25]), get(r.vf[26])};
    const V band = get(r.vf[27]), zero = _mm_setzero_ps();
    for (std::uint32_t i = 0; i < n; i += 2) {
        End e[2];
        __m128i colour[2];
        for (unsigned k = 0; k < 2; ++k) {
            const V x = row(c, c.top + 1 + i + k);
            e[k].place = madd(madd(madd(m[3], m[0], lane<0>(x)), m[1], lane<1>(x)), m[2], lane<2>(x));
            colour[k] = raw(qword(c, c.top + 1 + n + i + k));
            e[k].texture = zero;
        }
        V p[2];
        for (unsigned k = 0; k < 2; ++k) p[k] = screen(e[k].place, one_over_w(e[k].place));
        std::uint32_t w = kLimit;
        const unsigned verdict = judge(e[0].place, e[1].place, band);
        if (verdict == 1)
            for (unsigned k = 0; k < 2; ++k) e[k].colour = _mm_cvtepi32_ps(colour[k]);
        if (verdict == 2 || (verdict == 1 && !cut(e[0], e[1]))) {
            w = 0x8000u + kLimit;
        } else if (verdict == 1) {
            for (unsigned k = 0; k < 2; ++k) p[k] = screen(e[k].place, one_over_w(e[k].place)), colour[k] = to_int(e[k].colour);
        }
        for (unsigned k = 0; k < 2; ++k) {
            std::uint8_t *const q = qword(c, out + 1 + (i + k) * 3);
            std::memset(q, 0, 12);
            put(q + 16, colour[k]);
            const V fixed = _mm_mul_ps(_mm_blend_ps(p[k], _mm_max_ps(p[k], zero), 4), _mm_set1_ps(16.0f));
            put(q + 32, _mm_insert_epi32(to_int(fixed), static_cast<int>(w), 3));
        }
    }
    return true;
}
bool run_lines(Call &c) {
    if (c.pc != kStub && c.pc != 0x1580 && c.pc != 0x1758) return false;
    {
        const VuFloat mode;
        if (!lines(c, c.pc != 0x1758)) return false;
    }
    c.r.tpc = 0x1758;
    ps2::vu1native::kick(c, c.top + 215);
    return true;
}

// ---- icon-wire, iconnost-wire
struct Icon {
    bool st;
    unsigned m;  // the first of the four matrix registers
    std::uint32_t tag_at, batch, empty, quads, list, strip, line;
    std::uint32_t tag;
};
constexpr Icon kIcon{true, 15, 0x1600, 0x1678, 0x1748, 0x1A00, 0x1BF0, 0x1E68, 0x1F08, 0x30014000u};
constexpr Icon kIconNoST{false, 11, 0x15E0, 0x1658, 0x1728, 0x1998, 0x1B60, 0x1DC0, 0x1E58, 0x20014000u};

struct Corner {
    V place, texture;
};
__attribute__((noinline)) bool icon(Call &c, const Icon &s, std::uint32_t count, std::uint32_t kind) {
    Vu0Regs &r = c.r;
    const V m[4] = {get(r.vf[s.m]), get(r.vf[s.m + 1]), get(r.vf[s.m + 2]), get(r.vf[s.m + 3])};
    const std::uint32_t out = c.top + 215, step = s.st ? 2 : 1, per = s.st ? 3 : 2;
    const __m128i one_colour = raw(reinterpret_cast<const std::uint8_t *>(&r.vf[2])), empty_tag = raw(reinterpret_cast<const std::uint8_t *>(&r.vf[4]));
    // z comes from a register each: 0; behind the texture coordinates 1 and 0
    const auto corner = [&](std::uint32_t v) {
        Corner k;
        k.place = _mm_mul_ps(_mm_cvtepi32_ps(raw(qword(c, c.top + 1 + v * step))), _mm_set1_ps(1.0f / 16.0f));
        k.texture = s.st ? _mm_mul_ps(_mm_cvtepi32_ps(raw(qword(c, c.top + 2 + v * step))), _mm_set1_ps(1.0f / 4096.0f)) : _mm_setzero_ps();
        return k;
    };
    std::uint32_t to = out;
    const auto open = [&](std::uint32_t vertices) {
        to = out;
        std::uint8_t *const q = qword(c, to++);
        std::memcpy(q, &r.vf[1], 16);
        store_u32(q, (r.vf[1].w[0] | vertices) & 0xFFFFu);
    };
    const auto vertex = [&](const Corner &k, unsigned place_from, unsigned texture_from, bool starts) {
        if (s.st) {
            std::uint8_t *const q = qword(c, to++);
            put(q, k.texture);
            std::memcpy(q + 8, &r.vf[texture_from].w[2], 8);
        }
        put(qword(c, to++), one_colour);
        const V p = _mm_insert_ps(k.place, _mm_set_ss(as_float(r.vf[place_from].w[2])), 0x20);
        const V v = madd(madd(madd(_mm_mul_ps(m[0], lane<0>(p)), m[1], lane<1>(p)), m[2], lane<2>(p)), m[3], _mm_set1_ps(1.0f));
        const __m128i fixed = _mm_blend_epi16(to_int(_mm_mul_ps(v, _mm_set1_ps(16.0f))), _mm_castps_si128(v), 0xC0);
        put(qword(c, to++), starts ? _mm_insert_epi32(fixed, static_cast<int>(kAway), 3) : fixed);
    };
    // the next packet, and one without anything between it and the one after
    const auto send = [&](bool more) {
        ps2::vu1native::kick(c, out);
        if (!more) return;
        put(qword(c, to), empty_tag);
        ps2::vu1native::kick(c, to);
    };
    const auto mix = [](const Corner &x, const Corner &y) { return Corner{_mm_blend_ps(x.place, y.place, 2), _mm_blend_ps(x.texture, y.texture, 2)}; };
    std::uint32_t v = 0;
    if (kind == 0) {
        if (count & 1u || count * 4 > 0x7FFFu) return false;
        for (std::uint32_t left = count * 4; left;) {
            const std::uint32_t now = left < 64 ? left : 64;
            left -= now;
            open(now);
            for (std::uint32_t i = 0; i < now; i += 8, v += 2) {
                const Corner a = corner(v), b = corner(v + 1), ab = mix(a, b), ba = mix(b, a);
                vertex(ab, 5, 9, true), vertex(a, 6, 10, false), vertex(b, 7, 11, false), vertex(ab, 5, 9, false);
                vertex(a, 6, 10, true), vertex(ba, 8, 12, false), vertex(b, 7, 11, false), vertex(a, 6, 10, false);
            }
            send(left);
        }
    } else if (kind == 2) {
        const float all = static_cast<float>(count) * as_float(0x3FAAAAACu);
        std::uint32_t left = static_cast<std::uint32_t>(static_cast<std::int32_t>(all));
        if (!left || left & 3u) return false;
        while (left) {
            const std::uint32_t now = left < 68 ? left : 68;
            left -= now;
            open(now);
            for (std::uint32_t i = 0; i < now; i += 4, v += 3) {
                const Corner a = corner(v);
                vertex(a, 5, 9, true), vertex(corner(v + 1), 8, 12, false), vertex(corner(v + 2), 8, 12, false), vertex(a, 5, 9, false);
            }
            send(left);
        }
    } else {
        const auto strip = [&](std::uint32_t vertices, std::uint32_t from, std::uint32_t by) {
            open(vertices);
            for (std::uint32_t i = 0; i < vertices; ++i) vertex(corner(from + i * by), 5, 9, false);
        };
        strip(count, 0, 1), send(kind == 3);
        if (kind == 3) {
            // the edges between every second vertex: those from the second on, then those from the first
            if (count < 2) return false;
            strip(count / 2, 1, 2), send(true);
            strip((count + 1) / 2, 0, 2), send(false);
        }
    }
    return true;
}
bool run_icon(Call &c, const Icon &s) {
    Vu0Regs &r = c.r;
    if (c.pc == 0x1580) {
        if (c.top + 5 > kQwords) return false;
        std::memcpy(&r.vf[2], qword(c, c.top), 16);
        for (unsigned i = 0; i < 4; ++i) std::memcpy(&r.vf[s.m + i], qword(c, c.top + 1 + i), 16);
        for (unsigned i = 5; i <= 8; ++i) r.vf[i].w[2] = 0, r.vf[i].w[3] = as_bits(1.0f);
        if (s.st)
            for (unsigned i = 9; i <= 12; ++i) r.vf[i].w[2] = as_bits(1.0f), r.vf[i].w[3] = 0;
        r.tpc = s.tag_at;
        return true;
    }
    if (c.pc == s.tag_at) {
        if (c.top >= kQwords) return false;
        std::memcpy(&r.vf[1], qword(c, c.top), 16);
        r.vf[1].w[1] = s.tag;
        r.vf[4].w[0] = 0x8000u, r.vf[4].w[1] = 0x10000000u, r.vf[4].w[2] = 0xFu, r.vf[4].w[3] = 0;
        r.vi[10] = kAway;
        r.tpc = s.batch;
        return true;
    }
    if (c.pc != s.batch && c.pc != s.empty && c.pc != s.quads && c.pc != s.list && c.pc != s.strip && c.pc != s.line) return false;
    const std::uint32_t count = word(c, c.top, 0) & 0xFFFFu, kind = word(c, c.top, 1) & 0xFFFFu;
    if (!count || kind == 1 || kind > 4) {
        r.tpc = s.empty;
        return true;
    }
    // a batch that does not lie in memory in one piece, or before what is drawn of it: the program itself
    const std::uint32_t step = s.st ? 2 : 1, per = s.st ? 3 : 2, longest = kind == 0 ? 64 : kind == 2 ? 68 : count;
    if (count > 200 || (kind == 3 && count < 2) || (kind == 0 && count & 1u) || (kind == 2 && count % 3)) return false;
    if (1 + count * step > 215 || c.top + 215 + 2 + longest * per > kQwords) return false;
    {
        const VuFloat mode;
        if (!icon(c, s, count, kind)) return false;
    }
    r.tpc = kind == 0 ? s.quads : kind == 2 ? s.list : kind == 3 ? s.strip : s.line;
    return true;
}
bool run_icon_wire(Call &c) { return run_icon(c, kIcon); }
bool run_iconnost_wire(Call &c) { return run_icon(c, kIconNoST); }

// ---- terrain-wire
__attribute__((noinline)) void terrain_start(Call &c) {
    auto &vf = c.r.vf;
    V view[4], object[4], own[4];
    for (unsigned i = 0; i < 4; ++i) view[i] = row(c, 8 + i), object[i] = row(c, 16 + i), own[i] = row(c, i);
    V both[4];
    for (unsigned i = 0; i < 4; ++i) both[i] = times(view, object[i]);
    for (unsigned i = 0; i < 4; ++i) put(vf[21 + i], times(both, own[i]));
    const V zero = _mm_setzero_ps(), texture = row(c, 73), offset = row(c, 72), height = row(c, 39);
    vf[16].w[0] = vf[16].w[2] = as_bits(at(_mm_add_ps(zero, texture), 1));
    put_raw(vf[17], raw(qword(c, 72))), put_raw(vf[18], raw(qword(c, 39)));
    vf[17].w[2] = as_bits(at(_mm_add_ps(zero, offset), 1));
    vf[17].w[3] = as_bits(at(_mm_sub_ps(_mm_set1_ps(at(height, 1)), _mm_mul_ps(offset, height)), 3));
    put_raw(vf[1], raw(qword(c, 43))), put_raw(vf[2], raw(qword(c, 44)));
    put_raw(vf[7], raw(qword(c, 50))), put_raw(vf[14], raw(qword(c, 51))), put_raw(vf[15], raw(qword(c, 52))), put_raw(vf[11], raw(qword(c, 65)));
    vf[12].w[3] = as_bits(1.0f);
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned k = 0; k < 4; ++k) store_u32(qword(c, 59 + i) + k * 4, i == k ? as_bits(1.0f) : 0u);
}
__attribute__((noinline)) void terrain(Call &c, std::uint32_t n) {
    auto &vf = c.r.vf;
    const std::uint32_t out = c.top + 56, first = out + 1, second = first + n * 3;
    std::uint8_t *const tag = qword(c, out);
    std::memcpy(tag + 4, &vf[7].w[1], 12), store_u32(tag, (2 * n) | 0x8000u);
    store_u32(qword(c, 75) + 12, 0xFFFFu), store_u32(qword(c, 77) + 12, 0xFFFFu);
    const V zero = _mm_setzero_ps(), m[4] = {get(vf[21]), get(vf[22]), get(vf[23]), get(vf[24])};
    const V scale = get(vf[16]), offset = get(vf[17]), place = get(vf[18]), one = _mm_set1_ps(1.0f);
    const __m128i colour = raw(reinterpret_cast<const std::uint8_t *>(&vf[11]));
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::uint8_t *const in = qword(c, c.top + 1 + i);
        const V grid = _mm_cvtepi32_ps(raw(in));
        // the height: one of the four in a quadword of the table (the other quadword picks it)
        const V h = _mm_mul_ps(_mm_cvtepi32_ps(raw(qword(c, 162 + (load_u32(in + 4) & 0xFFFFu)))), row(c, 59 + (load_u32(in + 12) & 0xFFFFu)));
        const float sum = ((at(h, 1) + at(h, 0)) + at(h, 2)) + at(h, 3);
        const V st = madd(_mm_add_ps(offset, zero), grid, scale);
        const float y = at(offset, 3) + sum * at(place, 3);
        const V p = _mm_add_ps(grid, place);
        const V clip = madd(madd(madd(_mm_add_ps(m[3], zero), m[0], lane<0>(p)), m[1], _mm_set1_ps(y)), m[2], lane<2>(p));
        const V q = one_over_w(clip);
        std::uint8_t *const to = qword(c, first + i * 3);
        store_xyz(to, _mm_mul_ps(_mm_blend_ps(_mm_shuffle_ps(st, st, 0xE8), one, 4), q));
        put(to + 16, colour);
        put(to + 32, _mm_insert_epi32(_mm_castps_si128(_mm_mul_ps(clip, q)), static_cast<int>(kLimit), 3));
    }
    // the strip's own edges, and behind them those between every second vertex, each of the two rows as a strip of its own
    std::uint32_t to = second;
    const auto copy = [&](std::uint32_t from, bool starts) {
        const std::uint8_t *const a = qword(c, from);
        std::uint8_t *const b = qword(c, to);
        std::memcpy(b, a, 12), std::memcpy(b + 16, a + 16, 32);
        if (starts) store_u32(b + 44, (load_u32(a + 44) & 0xFFFFu) | kAway);
        to += 3;
    };
    for (unsigned odd = 0; odd < 2; ++odd) {
        std::uint32_t from = first + odd * 3;
        copy(from, true), from += 6;
        do copy(from, false), from += 6;
        while (from < second);
    }
    const V size = get(vf[1]), centre = get(vf[2]);
    std::uint32_t before = 0;
    for (std::uint32_t i = 0; i < 2 * n; ++i) {
        std::uint8_t *const q = qword(c, first + i * 3 + 2);
        const V v = clamp4(raw(q));
        const std::uint32_t code = outside(with_w(v, 1.0f));
        const __m128i fixed = to_int(_mm_mul_ps(madd(_mm_add_ps(centre, zero), size, v), _mm_set1_ps(16.0f)));
        const std::uint32_t w = code | before ? 0xFFFFu : load_u32(q + 12) & 0xFFFFu;
        put(q, _mm_insert_epi32(fixed, static_cast<int>(w), 3));
        before = code;
    }
}
bool run_terrain_wire(Call &c) {
    auto &vf = c.r.vf;
    if (c.pc == 0x1580) {
        const VuFloat mode;
        terrain_start(c);
        c.r.tpc = 0x1848;
        return true;
    }
    if (c.pc != 0x1848 && c.pc != 0x1C68) return false;
    const std::uint32_t n = word(c, c.top, 0) & 0x7FFFu;
    if (n < 3 || n > 54 || c.top + 57 + n * 6 + 6 > kQwords) return false;
    if (c.pc == 0x1848) {
        for (const auto [q, from] : {std::pair{50u, 7u}, std::pair{51u, 14u}, std::pair{52u, 15u}}) std::memcpy(qword(c, q), &vf[from], 16);
        ps2::vu1native::kick(c, 50);
        std::memcpy(&vf[7], qword(c, 40), 16);
        vf[7].w[1] = 0x301D4000u;
    }
    {
        const VuFloat mode;
        terrain(c, n);
    }
    c.r.tpc = 0x1C68;
    ps2::vu1native::kick(c, c.top + 56);
    return true;
}

// ---- nop
bool run_nop(Call &c) {
    if (c.pc != 0x1580 && c.pc != kStub && c.pc != 0x15A0) return false;
    c.r.tpc = 0x15A0;
    return true;
}

using ps2::vu1native::Register;
const Register g_icon_wire({"icon-wire", "SLUS-20686", 0x1580, 307 * 8, 0x3D0E9ACF2E473B0Cull, run_icon_wire, true, 0,
    "vf2 vf5.z vf6.z vf7.z vf8.z vf9.zw vf10.zw vf11.zw vf12.zw vf15 vf16 vf17 vf18 "
    "@1678 vf1 vf4 vi10 @1748 vf1 vf4 vi10 @1A00 vf1 vf4 vi10 @1BF0 vf1 vf4 vi10 @1E68 vf1 vf4 vi10 @1F08 vf1 vf4 vi10"});
const Register g_iconnost_wire({"iconnost-wire", "SLUS-20686", 0x1580, 285 * 8, 0x8D9DE4A1DDC66EB3ull, run_iconnost_wire, true, 0,
    "vf2 vf5.z vf6.z vf7.z vf8.z vf11 vf12 vf13 vf14 "
    "@1658 vf1 vf4 vi10 @1728 vf1 vf4 vi10 @1998 vf1 vf4 vi10 @1B60 vf1 vf4 vi10 @1DC0 vf1 vf4 vi10 @1E58 vf1 vf4 vi10"});
const Register g_terrain_wire({"terrain-wire", "SLUS-20686", 0x1580, 223 * 8, 0xA61D94AA3E85048Full, run_terrain_wire, true, 0,
    "vf1.xyz vf2.xyz vf11 vf12.w vf16.xz vf17.xzw vf18.xzw vf21 vf22 vf23 vf24 vf7.yzw @1848 vf7 vf14 vf15"});
const Register g_strip_wire({"strip-wire", "SLUS-20686", 0x1580, 449 * 8, 0x7C4C84A5B78E5386ull, run_strip_wire, true, 0,
    "vf25.xyz vf26.xyz vf27 vf3.w vf6.w @1C30 vf13 vf14 vf15 vf16", kStub});
const Register g_lines({"lines", "SLUS-20686", 0x1580, 237 * 8, 0x95D7BAE202932629ull, run_lines, true, 0, "vf25.xyz vf26.xyz vf27 @1758 vf13 vf14 vf15 vf16", kStub});
const Register g_nop({"nop", "SLUS-20686", 0x1580, 6 * 8, 0x6EED37381C637196ull, run_nop, true, 0, nullptr, kStub});

}
