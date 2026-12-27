#pragma once

// Button prompts for an Xbox pad, drawn as shapes: a coloured disc with a letter (A B X Y) and a key cap with two (LB LT RB RT).
// The shapes are made here, from a few corners and arcs; nothing is taken from anyone's artwork. As triangles they are sharp at any
// internal resolution. Coordinates: x to the right, y down, a letter fills -1..1 both ways.

#include <cmath>
#include <vector>

namespace sd2::glyphs {

struct Point {
    float x, y;
};
using Triangles = std::vector<Point>;  // three points each

inline void fan(Triangles &out, std::initializer_list<Point> corners) {  // a convex shape
    const Point *p = corners.begin();
    for (std::size_t i = 2; i < corners.size(); ++i) out.push_back(p[0]), out.push_back(p[i - 1]), out.push_back(p[i]);
}

// The right half of a ring around (cx, cy): the bowls of B and R.
inline void bowl(Triangles &out, float cx, float cy, float outer_x, float outer_y, float inner_x, float inner_y) {
    constexpr int kSteps = 10;
    for (int i = 0; i < kSteps; ++i) {
        const float a = 3.14159265f * (static_cast<float>(i) / kSteps - 0.5f), b = 3.14159265f * (static_cast<float>(i + 1) / kSteps - 0.5f);
        const Point oa{cx + outer_x * std::cos(a), cy + outer_y * std::sin(a)}, ob{cx + outer_x * std::cos(b), cy + outer_y * std::sin(b)};
        const Point ia{cx + inner_x * std::cos(a), cy + inner_y * std::sin(a)}, ib{cx + inner_x * std::cos(b), cy + inner_y * std::sin(b)};
        fan(out, {oa, ob, ib, ia});
    }
}

inline void box(Triangles &out, float x0, float y0, float x1, float y1) { fan(out, {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}); }

inline Triangles letter(char c) {
    Triangles t;
    switch (c) {
    case 'A':
        fan(t, {{0.0f, -1.0f}, {0.0f, -0.40f}, {-0.50f, 1.0f}, {-1.0f, 1.0f}, {-0.29f, -1.0f}});
        fan(t, {{0.0f, -1.0f}, {0.29f, -1.0f}, {1.0f, 1.0f}, {0.50f, 1.0f}, {0.0f, -0.40f}});
        fan(t, {{-0.24f, 0.27f}, {0.24f, 0.27f}, {0.37f, 0.63f}, {-0.37f, 0.63f}});
        break;
    case 'B':
        box(t, -0.80f, -1.0f, -0.34f, 1.0f);
        box(t, -0.34f, -1.0f, 0.20f, -0.63f), box(t, -0.34f, -0.18f, 0.20f, 0.18f), box(t, -0.34f, 0.63f, 0.20f, 1.0f);
        bowl(t, 0.20f, -0.41f, 0.52f, 0.59f, 0.10f, 0.23f), bowl(t, 0.20f, 0.41f, 0.64f, 0.59f, 0.19f, 0.23f);
        break;
    case 'L':
        box(t, -0.75f, -1.0f, -0.27f, 1.0f), box(t, -0.27f, 0.60f, 0.75f, 1.0f);
        break;
    case 'R':
        box(t, -0.80f, -1.0f, -0.34f, 1.0f);
        box(t, -0.34f, -1.0f, 0.15f, -0.62f), box(t, -0.34f, -0.05f, 0.15f, 0.32f);
        bowl(t, 0.15f, -0.34f, 0.62f, 0.66f, 0.17f, 0.29f);
        fan(t, {{-0.14f, 0.32f}, {0.36f, 0.24f}, {0.88f, 1.0f}, {0.33f, 1.0f}});
        break;
    case 'T':
        box(t, -0.88f, -1.0f, 0.88f, -0.60f), box(t, -0.24f, -0.60f, 0.24f, 1.0f);
        break;
    case 'X':
        fan(t, {{-0.98f, -1.0f}, {-0.42f, -1.0f}, {0.98f, 1.0f}, {0.42f, 1.0f}});
        fan(t, {{0.98f, -1.0f}, {0.42f, -1.0f}, {-0.98f, 1.0f}, {-0.42f, 1.0f}});
        break;
    case 'Y':
        fan(t, {{0.0f, -0.20f}, {0.0f, 0.22f}, {-0.24f, 0.22f}, {-1.0f, -1.0f}, {-0.46f, -1.0f}});
        fan(t, {{0.0f, -0.20f}, {0.46f, -1.0f}, {1.0f, -1.0f}, {0.24f, 0.22f}, {0.0f, 0.22f}});
        box(t, -0.24f, 0.22f, 0.24f, 1.0f);
        break;
    }
    return t;
}

// Outlines, closed (the last point is the first), convex and with the origin inside: filled from the origin.
inline std::vector<Point> disc(float radius) {
    constexpr int kSteps = 40;
    std::vector<Point> p;
    for (int i = 0; i <= kSteps; ++i) {
        const float a = 6.2831853f * static_cast<float>(i % kSteps) / kSteps;
        p.push_back({radius * std::cos(a), radius * std::sin(a)});
    }
    return p;
}
inline std::vector<Point> cap(float half_width, float half_height, float corner) {  // a rounded rectangle
    constexpr int kSteps = 6;
    std::vector<Point> p;
    for (int q = 0; q < 4; ++q) {
        const float cx = (q == 0 || q == 3 ? 1.0f : -1.0f) * (half_width - corner), cy = (q < 2 ? 1.0f : -1.0f) * (half_height - corner);
        for (int i = 0; i <= kSteps; ++i) {
            const float a = 1.5707963f * (static_cast<float>(q) + static_cast<float>(i) / kSteps);
            p.push_back({cx + corner * std::cos(a), cy + corner * std::sin(a)});
        }
    }
    p.push_back(p.front());
    return p;
}

}
