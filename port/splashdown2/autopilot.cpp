// Splashdown: Rides Gone Wild (USA, SLUS-20686): a driver for test runs. Off unless PS2_AUTOPILOT is set.
//
// A scripted run (--press) cannot steer round a course, so without this no run without a person ever finished a race.
// PS2_AUTOPILOT=1 drives for the player in port 1: it holds the throttle and steers along the middle of the course, which
// the game keeps in memory for its own riders. It only presses buttons (what the game reads from the controller), so
// everything the game does with them is the game's own. It lets go when the player has finished, and presses nothing
// when no event with a course is running. PS2_AUTOPILOT=both drives the second player too. PS2_AUTOPILOT=win also takes the
// throttle from the game's own riders (that does change the game), to see what comes after a race that was won, and
// PS2_AUTOPILOT_LAPS=<n> makes an event that short. PS2_AUTOPILOT_MENU=<n> also presses X every n frames wherever nothing is
// being driven, which takes a career from one race to the next; PS2_AUTOPILOT_KEYS=<letters> are the buttons to press there
// in turn instead: u d l r the arrows, x o t s for cross, circle, triangle, START, anything else a pause.
// PS2_AUTOPILOT_LOG=<file> writes a line for every frame ridden: frame, lap, x, height, z, speed, steering, way left, place, stunts, performance;
// in a lesson: frame, lesson, try (0 the demo), x, height, z, speed, nose, the place in the demo.
//
// Where things are (read off the running program):
//   0x003B5C50 -> +0x300 the event: +0x1B8 the riders' craft (pointers), +0x3C4 the course, +0x3D0 how many laps
//                 +0x30C the event's settings: +0x48 how many riders, +0x4C how many of them are people
//   a craft: +0x30 it has finished, +0x5C0 the player's number (-1: the game's own rider), +0x840 where it is,
//            +0x1054 the driver of the game's own riders (+0xD80 what it does: 0 nothing, 2 and 3 it races)
//            +0x994 its lap, +0x1004 its place on the course: segment, point, how far to the next point (0..1)
//            +0x7E8 its rider, +0x270 the way it points, +0x88 -> +0x30 it is in the air
//   in Training the event has +0x3B0 the lesson, +0x3B4 what it does (1 shows the demo, 3 the player tries, 4 passed, 5 not passed), +0x3B8 the
//            lessons, 0xA0 bytes each (+0x00 the name, +0x64 the names and +0x70 the numbers of the stunts to do, +0x88 the stunt off a ramp:
//            0 flat spin, 1 barrel roll, 2 flip, +0x8C how full the meter has to be, +0x90 hydroplane), +0x3CC and +0x3D0 which craft is
//            the player's and which the demo's
//   a segment: +0x00 flags (closed for), +0x08 flags (open for), +0x1C its first point, +0x24 how many segments follow,
//              +0x30 -> pointers to them
//   a point: +0x10 the middle of the course there, +0x60 the length to the next one, +0x90 the next one (0: the segment ends)

#include "autopilot.hpp"

#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace sd2 {
namespace {

using namespace ps2;

constexpr std::uint32_t kGame = 0x003B5C50u;

// The driver keeps its own place on the course. The game's is not enough: on some stretches the disc's course data has an
// empty height window (Dino Dominion after its first junction), and there the game only finds the craft again further on.
struct Place {
    std::uint32_t segment = 0, point = 0;
    float t = 0;
};

struct Driver {
    Place place;
    std::uint32_t known = 0;  // the point the game last had the craft at
    std::uint32_t craft = 0;
    std::uint64_t frame = 0, still_since = 0, told = 0, reset_until = 0, gain_since = 0, moved = 0, from_since = 0;
    float x = 0, z = 0, dx = 0, dz = 0, turning = 0, pace = 0, from_x = 0, from_z = 0;
    int steer = 0;
    float left = 0;  // the shortest way to the end of this lap so far
    std::uint32_t lap = 0;
    float height = 0, up[8] = {};
    int falling = 0, stunts = 0;
    std::uint64_t stunt_from = 0, stunt_until = 0;
    bool gas = true;
    bool finished = false, started = false;
} g_driver[2];

bool pointer(std::uint32_t a) { return a >= 0x00100000u && a < 0x02000000u - 0x2000u && !(a & 3u); }
float f32(std::uint32_t a) { return std::bit_cast<float>(ld32(a)); }

std::uint32_t craft_of(int player, std::uint32_t &event) {
    const std::uint32_t game = ld32(kGame);
    if (!pointer(game)) return 0;
    event = ld32(game + 0x300u);
    const std::uint32_t settings = ld32(game + 0x30Cu);
    if (!pointer(event) || !pointer(settings) || !pointer(ld32(event + 0x3C4u))) return 0;
    const std::uint32_t riders = ld32(settings + 0x48u);
    for (std::uint32_t i = 0; i < riders && i < 8u; ++i) {
        const std::uint32_t craft = ld32(event + 0x1B8u + 4u * i);
        if (pointer(craft) && ld32(craft + 0x5C0u) == static_cast<std::uint32_t>(player)) return craft;
    }
    return 0;
}

// The way on from the end of `segment`: the shortest that is open to everyone on this lap, as the game's own riders choose.
// The ways only people can take (0x40, 0x100) are its short cuts and need a trick, so they are for want of another.
std::uint32_t way_on(std::uint32_t segment, std::uint32_t lap) {
    const std::uint32_t count = ld32(segment + 0x24u), list = ld32(segment + 0x30u), closed = lap == 0 ? 0x400u : lap == 1 ? 0x800u : 0x2000u;
    if (!pointer(list) || !count || count > 16u) return 0;
    for (const std::uint32_t shut : {closed | 0x340u, closed | 0x200u, 0u}) {
        std::uint32_t best = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t s = ld32(list + 4u * i);
            if (pointer(s) && pointer(ld32(s + 0x1Cu)) && !(ld32(s) & shut) && (!best || f32(s + 0x14u) < f32(best + 0x14u))) best = s;
        }
        if (best) return best;
    }
    return 0;
}

struct Gate {  // the course at one place: the middle, the left and the right edge
    float x, z, lx, lz, rx, rz, at;
};

// Moves `place` on to where the course, up to `reach` units further, comes nearest to the craft.
float follow(Place &place, std::uint32_t lap, float x, float y, float z, float reach) {
    Place at = place, best = place;
    float nearest = 1e30f, gone = 0;
    for (int steps = 0; steps < 100 && gone < reach; ++steps) {
        const std::uint32_t next = ld32(at.point + 0x90u);
        if (!pointer(next)) {
            const std::uint32_t way = way_on(at.segment, lap);
            if (!way) break;
            at = {way, ld32(way + 0x1Cu), 0};
            continue;
        }
        const float ax = f32(at.point + 0x10u), ay = f32(at.point + 0x14u), az = f32(at.point + 0x18u);
        const float dx = f32(next + 0x10u) - ax, dy = f32(next + 0x14u) - ay, dz = f32(next + 0x18u) - az, square = dx * dx + dz * dz;
        float t = square > 0 ? ((x - ax) * dx + (z - az) * dz) / square : 0;
        t = t < at.t ? at.t : t > 1 ? 1 : t;
        const float ox = ax + dx * t - x, oz = az + dz * t - z, oy = (ay + dy * t - y) * 0.5f, off = std::sqrt(ox * ox + oy * oy + oz * oz);
        if (off < nearest) {
            nearest = off;
            best = {at.segment, at.point, t};
        }
        gone += f32(at.point + 0x60u) * (1 - at.t);
        at = {at.segment, next, 0};
    }
    place = best;
    return nearest;
}

// The course in front of `place`: the places `ahead` units on, where the course has a point.
int course_ahead(Place at, std::uint32_t lap, float ahead, Gate *gates, int room) {
    int n = 0;
    float gone = 0;
    for (int steps = 0; steps < 100 && n < room && gone < ahead; ++steps) {
        const std::uint32_t next = ld32(at.point + 0x90u);
        if (!pointer(next)) {
            const std::uint32_t way = way_on(at.segment, lap);
            if (!way) break;
            at = {way, ld32(way + 0x1Cu), 0};
            continue;
        }
        const float length = f32(at.point + 0x60u);
        // a place every 10 units, so that a long straight has some as well
        for (float along = length * at.t; along < length && n < room && gone < ahead; along += 10) {
            const float t = along / length;
            const auto mix = [&](std::uint32_t o) { return f32(at.point + o) + (f32(next + o) - f32(at.point + o)) * t; };
            gates[n++] = {mix(0x10u), mix(0x18u), mix(0x20u), mix(0x28u), mix(0x30u), mix(0x38u), gone};
            gone += length - along < 10 ? length - along : 10;
        }
        at = {at.segment, next, 0};
    }
    return n;
}

// The buoys (event +0x38C, the next at +0xAC) have to be passed on one side, or the craft stalls: +0x34 1 it counts, +0x40 where
// it is, +0x50 the way it is passed, +0x60 the side to pass on, 100 units long. The course is narrowed to that side there.
void narrow_at_buoys(std::uint32_t event, Gate *gates, int n) {
    if (!(ld32(event + 0x374u) & 0x40u)) return;
    int left = 100;
    for (std::uint32_t buoy = ld32(event + 0x38Cu); pointer(buoy) && left--; buoy = ld32(buoy + 0xACu)) {
        if (!(ld32(buoy + 0x34u) & 1u)) continue;
        const float x = f32(buoy + 0x40u), z = f32(buoy + 0x48u), sx = f32(buoy + 0x60u) / 100, sz = f32(buoy + 0x68u) / 100;
        int at = -1;
        float nearest = 60;
        for (int i = 0; i < n; ++i)
            if (const float off = std::hypot(gates[i].x - x, gates[i].z - z); off < nearest) nearest = off, at = i;
        if (at < 0) continue;
        const Gate &from = gates[at > 0 ? at - 1 : at], &to = gates[at + 1 < n ? at + 1 : at];
        if ((to.x - from.x) * f32(buoy + 0x50u) + (to.z - from.z) * f32(buoy + 0x58u) <= 0) continue;  // another part of the course
        gates[at] = {x + sx * 16, z + sz * 16, x + sx * 2, z + sz * 2, x + sx * 46, z + sz * 46, gates[at].at};
    }
}

// Where to steer for: as far along the course as can be reached in a straight line inside its edges.
bool target(std::uint32_t event, const Place &place, std::uint32_t lap, float x, float z, float nearest, float farthest, float &tx, float &tz) {
    static Gate gates[64];
    const int n = course_ahead(place, lap, farthest, gates, 64);
    if (n == 0) return false;
    narrow_at_buoys(event, gates, n);
    int far = n - 1;
    while (far > 0 && gates[far].at > nearest) {
        const float dx = gates[far].x - x, dz = gates[far].z - z;
        bool clear = true;
        for (int i = 0; i < far && clear; ++i) {
            const Gate &g = gates[i];
            if (g.at < 12) continue;
            // where the line crosses the course there, 0 the left edge, 1 the right one
            const float ex = g.rx - g.lx, ez = g.rz - g.lz, cross = ex * dz - ez * dx;
            if (std::fabs(cross) < 1e-3f) continue;
            const float u = ((x - g.lx) * dz - (z - g.lz) * dx) / cross;
            clear = u > 0.2f && u < 0.8f;
        }
        if (clear) break;
        --far;
    }
    tx = gates[far].x;
    tz = gates[far].z;
    return true;
}

// The line the rivals take. The driver watches them, as a player learns a course, and keeps the fastest one of every lap: the way through
// the course is wide where a craft can leave it (a bend high above the water), and nothing in it says how fast a bend can be taken.
struct Spot {
    float x, y, z, speed;
};
std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<Spot>> g_line;  // by course and lap
std::vector<Spot> g_seen[8];
std::uint32_t g_seen_lap[8], g_seen_event;

void watch_rivals(std::uint32_t event, std::uint32_t course) {
    if (event != g_seen_event) {
        g_seen_event = event;
        for (std::vector<Spot> &seen : g_seen) seen.clear();
    }
    for (std::uint32_t i = 0; i < 8u; ++i) {
        const std::uint32_t other = ld32(event + 0x1B8u + 4u * i);
        if (!pointer(other) || ld32(other + 0x5C0u) != 0xFFFFFFFFu) continue;  // a player
        std::vector<Spot> &seen = g_seen[i];
        const std::uint32_t lap = ld32(other + 0x994u);
        const bool over = ld32(other + 0x30u) != 0;
        if (!seen.empty() && (lap != g_seen_lap[i] || over)) {
            std::vector<Spot> &best = g_line[{course, g_seen_lap[i]}];
            if (best.empty() || seen.size() < best.size()) best = seen;
            seen.clear();
        }
        g_seen_lap[i] = lap;
        const float x = f32(other + 0x840u), z = f32(other + 0x848u);
        const float step = seen.empty() ? 0 : std::hypot(x - seen.back().x, z - seen.back().z);
        if (over || (!seen.empty() && step < 0.01f)) continue;  // it waits for the start
        seen.push_back({x, f32(other + 0x844u), z, seen.empty() || step > 20 ? 0 : seen.back().speed * 0.8f + step * 0.2f});
    }
}

// Where the driver got stuck on its own way it takes the rivals' line the next time, and the other way round.
struct Trouble {
    std::uint32_t course;
    float left;  // the way left there: a fork the wrong way was taken at lies well before the rock behind it
    bool line;
};
std::vector<Trouble> g_trouble;

bool near_trouble(std::uint32_t course, float left) {
    const Trouble *next = nullptr;
    for (const Trouble &t : g_trouble)
        if (t.course == course && left > t.left - 100 && left < t.left + 900 && (!next || t.left > next->left)) next = &t;
    return next && next->line;
}

void trouble(std::uint32_t course, float left, bool on_the_line) {
    for (Trouble &t : g_trouble)
        if (t.course == course && std::fabs(t.left - left) < 100) {
            t.line = !on_the_line;
            return;
        }
    g_trouble.push_back({course, left, !on_the_line});
}

// The point of the line `ahead` further on, and the lowest speed on it up to `brake` further on. False: no line, or not on it.
bool on_line(std::uint32_t course, std::uint32_t lap, float x, float y, float z, float ahead, float brake, float &tx, float &tz, float &slowest) {
    auto known = g_line.find({course, lap});
    for (std::uint32_t other = 0; known == g_line.end() && other < 4; ++other) known = g_line.find({course, other});  // the rivals did not ride this lap yet
    if (known == g_line.end()) return false;
    const std::vector<Spot> &line = known->second;
    std::size_t at = 0;
    float near = 45.0f * 45.0f;
    bool found = false;
    for (std::size_t i = 0; i < line.size(); ++i)
        if (const float dx = line[i].x - x, dy = (line[i].y - y) * 1.5f, dz = line[i].z - z, far = dx * dx + dy * dy + dz * dz; far < near) near = far, at = i, found = true;
    if (!found) return false;
    slowest = 9;
    bool aimed = false;
    float gone = 0;
    for (std::size_t i = at; i + 1 < line.size() && (!aimed || gone < brake); ++i) {
        const float step = std::hypot(line[i + 1].x - line[i].x, line[i + 1].z - line[i].z);
        if (step > 20) return false;  // it was put back on the course here
        gone += step;
        if (gone < brake && line[i].speed > 0.2f) slowest = std::min(slowest, line[i].speed);
        if (!aimed && gone >= ahead) tx = line[i + 1].x, tz = line[i + 1].z, aimed = true;
    }
    return aimed;
}

void press(native::Pad &pad, int button) {
    pad.buttons = static_cast<std::uint16_t>(pad.buttons | 1u << button);
    pad.pressure[button] = 0xFF;
}

// ---- Training: every lesson shows how it is done first. The driver watches the demo's craft and then rides the same way at the same speed,
// leaning as it did; for the stunts it enters what the lesson says.

struct Seen {
    float x, y, z, speed, nose;
};

std::FILE *log_file() {
    static std::FILE *const log = os::env("PS2_AUTOPILOT_LOG").empty() ? nullptr : os::open(os::env("PS2_AUTOPILOT_LOG"), "w");
    return log;
}

struct Lesson {
    static constexpr std::size_t kMost = 60 * 180;
    Seen way[kMost];
    std::size_t count = 0, at = 0;
    std::uint32_t state = 0, lesson = ~0u;
    std::uint64_t frame = 0, stunt_from = 0, hop_from = 0;
    float x = 0, z = 0, dx = 0, dz = 0, turning = 0;
    float start_x = 0, start_z = 0, start_ahead_x = 0, start_ahead_z = 0;
    int tries = 0, stunts = 0, ramp = 0, hops = 0;
    bool shown = false;  // the demo rode; else it only talked
    bool in_air = false;
    const char *keys = "";
} g_lesson;

std::string text(std::uint32_t at) {
    std::string s;
    if (at >= 0x00100000u && at < 0x02000000u)
        for (std::uint32_t i = 0; i < 40; ++i) {
            const char c = static_cast<char>(ld8(at + i));
            if (c < ' ') break;
            s += c;
        }
    return s;
}

// the arrows of a chain of stunts, after its first one
const char *chain(std::uint32_t stunt) {
    switch (stunt) {
    case 42: return "uu";  // handlebar handstand
    case 20: return "du";  // lightning rod
    case 21: return "rr";  // body variable
    case 54: return "lr";  // metronome
    case 74: return "ll";  // whirlybird
    default: return "";
    }
}

// True while it rides a lesson itself.
bool lesson(std::uint32_t event, native::Pad &pad) {
    Lesson &l = g_lesson;
    const std::uint32_t state = ld32(event + 0x3B4u), number = ld32(event + 0x3B0u), lessons = ld32(event + 0x3B8u);
    if (!pointer(lessons) || number >= ld32(event + 0x3BCu) || state == 0 || state > 5) return false;
    const std::uint32_t entry = lessons + number * 0xA0u;
    const std::uint32_t craft = ld32(event + 0x1B8u + 4u * (ld32(event + (state == 1 ? 0x3D0u : 0x3CCu)) & 7u));
    if (!pointer(craft)) return false;
    const std::uint64_t now = frames_run();
    if (state != l.state || number != l.lesson) {
        if (number != l.lesson) l.tries = 0;
        if (state == 1 || number != l.lesson) l.count = 0;
        if (state == 3) ++l.tries;
        if (state >= 3)
            std::fprintf(stderr, "[autopilot] lesson %u (%s): %s at frame %llu\n", number + 1u, text(ld32(entry)).c_str(), state == 3 ? "trying it" : state == 4 ? "PASSED" : "not passed",
                         static_cast<unsigned long long>(now));
        l.state = state;
        l.lesson = number;
        l.at = 0;
        l.dx = l.dz = l.turning = 0;
        l.x = f32(craft + 0x840u);
        l.z = f32(craft + 0x848u);
        l.start_x = l.x;
        l.start_z = l.z;
        l.start_ahead_x = f32(craft + 0x270u);
        l.start_ahead_z = f32(craft + 0x278u);
        l.hops = 0;
        l.hop_from = 0;
        l.shown = false;
        if (state == 3)  // from where the demo sets off; before that it may still come from the lesson before, or stand and explain
            for (std::size_t i = 0; i + 60 < l.count; ++i)
                if (std::hypot(l.way[i].x - l.x, l.way[i].z - l.z) < 4 && l.way[i + 60].speed > 0.3f && std::hypot(l.way[i + 60].x - l.x, l.way[i + 60].z - l.z) > 4) {
                    l.at = i;
                    l.shown = true;
                    break;
                }
        l.in_air = false;
        l.keys = "";
        l.ramp = 0;
        l.frame = now;
    }
    if (state != 1 && state != 3) return true;
    if (state == 3 && l.count == 0) return false;  // nothing was shown: ridden like a race
    const float x = f32(craft + 0x840u), y = f32(craft + 0x844u), z = f32(craft + 0x848u), nose = f32(craft + 0x274u);
    static int steer = 0, lean = 0;
    static bool gas = false;
    if (now != l.frame) {
        const float was_x = l.dx, was_z = l.dz;
        l.dx = l.dx * 0.6f + (x - l.x) * 0.4f;
        l.dz = l.dz * 0.6f + (z - l.z) * 0.4f;
        l.x = x;
        l.z = z;
        l.frame = now;
        const float speed = std::hypot(l.dx, l.dz);
        if (std::FILE *const log = log_file())
            std::fprintf(log, "%llu,L%u,%d,%.2f,%.2f,%.2f,%.3f,%.3f,%d\n", static_cast<unsigned long long>(now), number + 1u, state == 1 ? 0 : l.tries, static_cast<double>(x), static_cast<double>(y),
                         static_cast<double>(z), static_cast<double>(speed), static_cast<double>(nose), static_cast<int>(l.at));
        if (state == 1) {
            if (l.count < Lesson::kMost) l.way[l.count++] = {x, y, z, speed, nose};
            return true;
        }
        float nearest = 1e30f;
        const std::size_t from = l.at;
        for (std::size_t i = from; i < l.count && i < from + 90; ++i)
            if (const float off = std::hypot(l.way[i].x - x, l.way[i].z - z); off < nearest) nearest = off, l.at = i;
        while (l.at + 1 < l.count && l.way[l.at].speed < 0.15f && l.way[l.at + 1].speed < 0.15f) ++l.at;  // the demo stands still while it explains
        const std::uint32_t body = ld32(craft + 0x88u);
        const bool air = pointer(body) && ld32(body + 0x30u) != 0;
        steer = lean = 0;
        gas = l.count == 0 || l.at + 1 >= l.count;  // no demo: just on
        if (l.at + 1 < l.count) {
            // a lesson that did not work out is ridden another way the next time: looking further ahead, or slower
            static constexpr float kAhead[] = {14, 20, 26, 17, 32}, kPace[] = {1, 1, 0.9f, 0.8f, 1, 0.7f, 0.6f};
            const float ahead = kAhead[(l.tries - 1) % 5], pace = ld32(entry + 0x88u) <= 2u || ld32(entry + 0x94u) ? 1 : kPace[(l.tries - 1) % 7];  // a stunt off a ramp needs the speed
            std::size_t to = l.at;
            while (to + 1 < l.count && std::hypot(l.way[to].x - x, l.way[to].z - z) < ahead * (0.7f + speed)) ++to;
            const float wx = l.way[to].x - x, wz = l.way[to].z - z;
            const float hx = speed > 0.1f ? l.dx : f32(craft + 0x270u), hz = speed > 0.1f ? l.dz : f32(craft + 0x278u);
            const float angle = std::atan2(hx * wz - hz * wx, hx * wx + hz * wz);
            l.turning = l.turning * 0.8f + (speed > 0.1f ? std::atan2(was_x * l.dz - was_z * l.dx, was_x * l.dx + was_z * l.dz) : 0) * 0.2f;
            const float amount = (angle * 2 - l.turning * 20) * (speed < 0.6f ? 0.6f : speed);
            steer = static_cast<int>(127.0f * (amount > 1 ? 1 : amount < -1 ? -1 : amount));
            const Seen &there = l.way[l.at + 25 < l.count ? l.at + 25 : l.count - 1], &here = l.way[l.at + 3 < l.count ? l.at + 3 : l.count - 1];
            gas = (there.speed > 0.15f && speed < there.speed * pace + 0.05f) || there.y > here.y + 2;  // up a ramp: never without
            // Where the demo rolls out to stand and explain, and rides on after that: no time for it (lesson 28 has 45 seconds). As fast as the bends allow
            std::size_t stop = l.at;
            while (stop < l.count && stop < l.at + 700 && l.way[stop].speed >= 0.15f) ++stop;
            bool rides_on = false;
            for (std::size_t i = stop; i < l.count && i < stop + 900 && !rides_on; ++i) rides_on = l.way[i].speed > 0.5f;
            if (stop < l.count && rides_on && there.speed < 0.9f) {
                const auto on = [&](std::size_t i, float way) {
                    for (float gone = 0; i + 1 < l.count && gone < way; ++i) gone += std::hypot(l.way[i + 1].x - l.way[i].x, l.way[i + 1].z - l.way[i].z);
                    return i;
                };
                const Seen &a = l.way[l.at], &b = l.way[on(l.at, 20)], &c = l.way[on(l.at, 55)];
                const float bend = std::fabs(std::atan2((b.x - a.x) * (c.z - b.z) - (b.z - a.z) * (c.x - b.x), (b.x - a.x) * (c.x - b.x) + (b.z - a.z) * (c.z - b.z)));
                gas = speed < (bend < 0.3f ? 1.2f : bend < 0.8f ? 0.9f : 0.7f) * pace;
            }
            float push = (here.nose - nose) * 5;                       // up with the nose: lean back
            if (here.y < y - 0.6f) push += (here.y - y) * 0.35f;       // the demo dives there
            if (std::fabs(push) < 0.3f) push = 0;
            // to be landed well: when the demo's way did not do it, the nose a little higher or lower
            static constexpr float kNose[] = {0, 0.3f, -0.3f, 0.6f, -0.6f, 1, -1};
            if (ld32(entry + 0x94u) && l.in_air) push += kNose[(l.tries - 1) % 7];
            // a tight turn wants the nose down; without it for every third try
            if (!air && l.tries % 3 && std::fabs(amount) > 0.7f && speed > 0.6f && !ld32(entry + 0x94u)) push = -0.8f;
            lean = static_cast<int>(127.0f * (push > 1 ? 1 : push < -1 ? -1 : push));
        }
        if (ld32(entry + 0x90u) && speed > 1.2f) lean = 127;
        if (l.count && !l.shown && number == 6u) {
            // buoys to be passed on the wrong side, to see what that does: along a line beside them
            static constexpr float kBeside[] = {30, -30, 45, -45, 60, -60};
            const float wx = l.start_ahead_x * 50, wz = l.start_ahead_z * 50, off = kBeside[(l.tries - 1) % 6];
            const float along = (x - l.start_x) * l.start_ahead_x + (z - l.start_z) * l.start_ahead_z;
            const float tx = l.start_x + l.start_ahead_x * along + wx - l.start_ahead_z * off - x, tz = l.start_z + l.start_ahead_z * along + wz + l.start_ahead_x * off - z;
            const float hx = speed > 0.1f ? l.dx : l.start_ahead_x, hz = speed > 0.1f ? l.dz : l.start_ahead_z;
            const float amount = std::atan2(hx * tz - hz * tx, hx * tx + hz * tz) * 1.5f;
            steer = static_cast<int>(127.0f * (amount > 1 ? 1 : amount < -1 ? -1 : amount));
            gas = speed < 0.9f;
        } else if (l.count && !l.shown) {
            // only told what to do: one wall after the other to be hopped over. Nose down, then up with it; the next one where that ends
            gas = speed < 1.25f;
            const std::uint64_t since = now - l.hop_from;
            const float gone = std::hypot(x - l.start_x, z - l.start_z);
            if (!l.hops ? gone > 40.0f + static_cast<float>((l.tries - 1) % 5) * 10 : !air && since > 95u + static_cast<unsigned>((l.tries - 1) / 5 % 5) * 8) {
                ++l.hops;
                l.hop_from = now;
            }
            if (l.hops) lean = now - l.hop_from < 42 ? -127 : now - l.hop_from < 80 ? 127 : 0;
        }
        // stunts
        const std::uint32_t off_ramp = ld32(entry + 0x88u);
        l.ramp = !air && nose > 0.2f && speed > 0.6f ? l.ramp + 1 : 0;
        // both ways round, and a little later on the ramp when that did not do it
        if (off_ramp <= 2u && l.ramp == 3 + (l.tries - 1) / 2 % 4 * 5 && now - l.stunt_from > 60) {
            const bool other = l.tries % 2 == 0;
            l.keys = off_ramp == 0 ? (other ? "2ur" : "2ul") : off_ramp == 1 ? (other ? "2rl" : "2lr") : (other ? "2ud" : "2du");
            l.stunt_from = now;
        }
        if (air && !l.in_air && off_ramp > 2u && y > 0) {
            static std::string keys;
            const bool fill = f32(entry + 0x8Cu) > 0;
            static const char *const kFirst[] = {"1l", "1r", "1u", "1d", "3l", "3r", "3u", "3d"};
            keys = fill ? kFirst[l.stunts % 8] : "";
            if (ld32(entry + 0x70u) == 5u) keys = std::string("1l") + chain(ld32(entry + 0x78u)) + chain(ld32(entry + 0x80u));
            l.keys = keys.c_str();
            l.stunt_from = now;
            ++l.stunts;
        }
        l.in_air = air;
    }
    if (state == 1) return true;
    if (gas) press(pad, 14);
    pad.axes[2] = static_cast<std::uint8_t>(128 - steer);
    pad.axes[3] = static_cast<std::uint8_t>(128 + lean);
    // the shoulder button first, then the arrows one after the other
    if (const std::uint64_t since = now - l.stunt_from; *l.keys) {
        constexpr std::uint64_t kEach = 8;
        const std::string keys = l.keys;
        const std::uint64_t last = 4 + kEach * (keys.size() - 1) + 6;
        const bool hold = keys[0] == '2' && since < (l.in_air ? 200u : 40u);  // a stunt of the craft starts past the ramp's end and turns for as long as the button is held
        if (keys[0] == '2' && l.in_air) pad.axes[2] = pad.axes[3] = 128;  // nothing pushes it over in the air
        if (since < last || hold) {
            const auto arrow = [&](char c) { press(pad, c == 'u' ? 4 : c == 'r' ? 5 : c == 'd' ? 6 : 7); };
            pad.axes[2] = pad.axes[3] = 128;
            press(pad, keys[0] == '1' ? 10 : keys[0] == '2' ? 8 : 11);
            if (since >= 4 && (since - 4) / kEach < keys.size() - 1 && (since - 4) % kEach < 5) {
                arrow(keys[1 + (since - 4) / kEach]);
            }
        }
    }
    return true;
}

}

void autopilot(int player, native::Pad &pad) {
    static const std::uint64_t every = std::strtoul(os::env("PS2_AUTOPILOT_MENU").c_str(), nullptr, 10);
    const auto menu = [&] {
        if (!every || player != 0 || frames_run() % every >= 4) return;
        static const std::string keys = os::env("PS2_AUTOPILOT_KEYS").empty() ? "x" : os::env("PS2_AUTOPILOT_KEYS");
        static const std::string names = "udlrxots";
        static constexpr int bits[] = {4, 6, 7, 5, 14, 13, 12, 3};
        const std::size_t which = names.find(keys[frames_run() / every % keys.size()]);
        if (which == std::string::npos) return;  // any other letter: a pause
        pad.buttons = static_cast<std::uint16_t>(pad.buttons | 1u << bits[which]);
        pad.pressure[bits[which]] = 0xFF;
    };
    static const std::string setting = os::env("PS2_AUTOPILOT");
    if (setting.empty() || setting == "0" || player < 0 || player > 1 || (player == 1 && setting != "both")) return;
    Driver &d = g_driver[player];
    std::uint32_t event = 0;
    if (const std::uint32_t game = ld32(kGame); player == 0 && pointer(game) && pointer(ld32(game + 0x300u)) && pointer(ld32(game + 0x30Cu)) && ld32(ld32(game + 0x30Cu) + 0x30u) == 6u) {
        if (lesson(ld32(game + 0x300u), pad)) return;
        if (ld32(ld32(game + 0x300u) + 0x3B4u) != 3u) return menu();
    }
    const std::uint32_t craft = craft_of(player, event);
    if (!craft) {
        d = Driver{};
        menu();
        return;
    }
    const std::uint64_t now = frames_run();
    if (craft != d.craft) {
        d = Driver{};
        d.craft = craft;
        d.still_since = d.told = now;
        std::fprintf(stderr, "[autopilot] player %d: driving from frame %llu, %u laps, event type %u, course %u\n", player + 1, static_cast<unsigned long long>(now), ld32(event + 0x3D0u),
                     ld32(ld32(ld32(kGame) + 0x30Cu) + 0x30u), ld32(ld32(ld32(kGame) + 0x30Cu) + 0x40u));
    }
    if (ld32(craft + 0x30u)) {
        if (!d.finished) std::fprintf(stderr, "[autopilot] player %d: finished at frame %llu, place %u\n", player + 1, static_cast<unsigned long long>(now), ld32(craft + 0x990u) + 1u);
        d.finished = true;
        menu();
        return;
    }
    d.finished = false;
    static const std::uint32_t laps = static_cast<std::uint32_t>(std::strtoul(os::env("PS2_AUTOPILOT_LAPS").c_str(), nullptr, 10));
    if (laps && ld32(event + 0x3D0u) > laps) st32(event + 0x3D0u, laps);
    if (setting == "win")
        for (std::uint32_t i = 0; i < 8u; ++i) {
            const std::uint32_t other = ld32(event + 0x1B8u + 4u * i);
            if (!pointer(other) || other == craft || ld32(other + 0x5C0u) != 0xFFFFFFFFu) continue;
            if (const std::uint32_t driver = ld32(other + 0x1054u); pointer(driver) && ld32(driver + 0xD80u) == 2u) st32(driver + 0xD80u, 0);
        }
    if (now != d.frame) {
        const float x = f32(craft + 0x840u), z = f32(craft + 0x848u);
        const float step = std::hypot(x - d.x, z - d.z), was_x = d.dx, was_z = d.dz;
        if (step > 0.15f && step < 20.0f) {
            d.dx = d.dx * 0.6f + (x - d.x) * 0.4f;
            d.dz = d.dz * 0.6f + (z - d.z) * 0.4f;
        }
        // put somewhere else, or the game knows a new place: start from the game's place again
        const std::uint32_t point = ld32(craft + 0x1008u);
        if (step >= 20.0f) d.dx = d.dz = d.turning = 0;
        if ((step >= 20.0f || point != d.known) && pointer(point) && pointer(ld32(craft + 0x1004u))) d.place = {ld32(craft + 0x1004u), point, f32(craft + 0x100Cu)}, d.known = point;
        const std::uint32_t lap = ld32(craft + 0x994u);
        if (d.place.point) follow(d.place, lap, x, f32(craft + 0x844u), z, 120.0f);
        if (step > 0.3f) d.still_since = now;
        if (step > 0.8f && step < 20.0f) d.started = true;
        if (!d.started || std::hypot(x - d.from_x, z - d.from_z) > 25) d.from_x = x, d.from_z = z, d.from_since = now;  // rubbing along a wall is no getting on
        if (step > 0 || f32(craft + 0x844u) != d.height) d.moved = now;  // on still water the waves only lift it
        d.x = x;
        d.z = z;
        d.frame = now;
        const float speed = std::hypot(d.dx, d.dz);
        float tx = 0, tz = 0;
        d.steer = 0;
        const std::uint32_t course = ld32(ld32(ld32(kGame) + 0x30Cu) + 0x40u);
        if (player == 0) watch_rivals(event, course);
        float slowest = 9;
        const bool line = near_trouble(course, f32(craft + 0x980u)) && on_line(course, lap, x, f32(craft + 0x844u), z, 14 + speed * 14, speed * 45, tx, tz, slowest);
        d.pace = step < 20 ? d.pace * 0.8f + step * 0.2f : 0;  // `speed` keeps its last value where the craft stands
        d.gas = !line || d.pace < 0.5f || d.pace < slowest * 1.3f + 0.1f;
        if (speed > 0.05f && (line || (d.place.point && target(event, d.place, lap, x, z, 20 + speed * 20, 260, tx, tz)))) {
            const float wx = tx - x, wz = tz - z;
            const float angle = std::atan2(d.dx * wz - d.dz * wx, d.dx * wx + d.dz * wz);
            // how fast the craft is turning already, so that it does not swing past the direction it should take
            const float turning = std::atan2(was_x * d.dz - was_z * d.dx, was_x * d.dx + was_z * d.dz);
            d.turning = d.turning * 0.8f + turning * 0.2f;
            const float hard = speed < 0.6f ? 0.6f : speed;  // it turns slower the faster it is, and swings from side to side when slow
            const float amount = (angle * 2 - d.turning * 20) * hard;
            d.steer = static_cast<int>(127.0f * (amount > 1 ? 1 : amount < -1 ? -1 : amount));
        }
        // In the air (up fast, and slower every frame by what the game's gravity takes): a stunt, or two on a high jump, let go of
        // before the water. They fill the performance meter, which makes the craft faster.
        const float height = f32(craft + 0x844u), up = height - d.height, slower = (d.up[now % 8] - up) / 8;
        d.falling = step < 20.0f && slower > 0.01f && slower < 0.035f ? d.falling + 1 : 0;
        d.height = height;
        d.up[now % 8] = up;
        if (now >= d.stunt_until && d.falling >= 4 && up > 0.35f) {
            d.stunt_from = now;
            d.stunt_until = now + (up > 0.7f ? 56 : 26);
            ++d.stunts;
        }
        std::FILE *const log = log_file();
        std::uint32_t first = 0;  // the rival in front
        for (std::uint32_t i = 0; log && i < 8u; ++i)
            if (const std::uint32_t other = ld32(event + 0x1B8u + 4u * i); pointer(other) && other != craft && pointer(ld32(other + 0x1004u)) && (!first || ld32(other + 0x990u) < ld32(first + 0x990u))) first = other;
        if (log && player == 0)
            std::fprintf(log, "%llu,%u,%.2f,%.2f,%.2f,%.3f,%d,%.0f,%u,%d,%.3f,%.2f,%.2f,%.2f,%u,%.0f,%.3f\n", static_cast<unsigned long long>(now), lap + 1u, static_cast<double>(x), static_cast<double>(f32(craft + 0x844u)),
                         static_cast<double>(z), static_cast<double>(speed), d.steer, static_cast<double>(f32(craft + 0x980u)), ld32(craft + 0x990u) + 1u,
                         d.stunts, static_cast<double>(f32(craft + 0x618u)), first ? static_cast<double>(f32(first + 0x840u)) : 0, first ? static_cast<double>(f32(first + 0x844u)) : 0, first ? static_cast<double>(f32(first + 0x848u)) : 0,
                         first ? ld32(first + 0x994u) + 1u : 0u, first ? static_cast<double>(f32(first + 0x980u)) : 0, first ? static_cast<double>(f32(first + 0x618u)) : 0);
        const float left = f32(craft + 0x980u);
        if (d.gain_since == 0 || lap != d.lap || left < d.left - 15.0f || left > d.left + 2000.0f) {  // the way left is counted anew every lap, some frames after the lap
            d.lap = lap;
            d.left = left;
            d.gain_since = now;
        }
        // stuck, or going round without getting on: SELECT puts the craft back on the course
        if (now - d.still_since > (d.started ? 75u : 600u) || now - d.gain_since > 480 || (d.started && now - d.from_since > 150)) {
            d.reset_until = now + 10;
            d.from_since = now;
            if (d.started) trouble(course, f32(craft + 0x980u), line);
            d.still_since = d.gain_since = now;
        }
        if (now - d.told >= 1200) {
            d.told = now;
            std::fprintf(stderr, "[autopilot] player %d: frame %llu, lap %u of %u, %.0f to the finish, place %u\n", player + 1, static_cast<unsigned long long>(now), ld32(craft + 0x994u) + 1u,
                         ld32(event + 0x3D0u), static_cast<double>(f32(craft + 0x980u)), ld32(craft + 0x990u) + 1u);
        }
    }
    if (now - d.moved > 5) d.from_since = now;
    if (now - d.moved > 5) {  // the waves always move a craft: the game is paused, and the menu is not the driver's
        d.still_since = d.gain_since = now;
        if (!d.started) menu();  // the page of tips before the start
        return;
    }
    constexpr int kSelect = 0, kCross = 14;
    if (d.gas) {
        pad.buttons = static_cast<std::uint16_t>(pad.buttons | 1u << kCross);
        pad.pressure[kCross] = 0xFF;
    }
    if (now < d.reset_until) pad.buttons = static_cast<std::uint16_t>(pad.buttons | 1u << kSelect);
    pad.axes[2] = static_cast<std::uint8_t>(128 - d.steer);
    if (const std::uint64_t at = now - d.stunt_from; now < d.stunt_until && at % 28 < 24) {
        static constexpr int kButton[] = {10, 11, 9}, kArrow[] = {4, 5, 6, 7};  // L1 R1 R2, up right down left
        const int which = d.stunts * 5 + static_cast<int>(at / 28);
        pad.buttons = static_cast<std::uint16_t>(pad.buttons | 1u << kButton[which % 3] | 1u << kArrow[which % 4]);
        pad.pressure[kButton[which % 3]] = pad.pressure[kArrow[which % 4]] = 0xFF;
        pad.axes[2] = 128;
    }
}

}
