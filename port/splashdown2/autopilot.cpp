// Splashdown: Rides Gone Wild (USA, SLUS-20686): a driver for test runs. Off unless PS2_AUTOPILOT is set.
//
// A scripted run (--press) cannot steer round a course, so without this no run without a person ever finished a race.
// PS2_AUTOPILOT=1 drives for the player in port 1: it holds the throttle and steers along the middle of the course, which
// the game keeps in memory for its own riders. It only presses buttons (what the game reads from the controller), so
// everything the game does with them is the game's own. It lets go when the player has finished, and presses nothing
// when no event with a course is running. PS2_AUTOPILOT=both drives the second player too. PS2_AUTOPILOT=win also takes the
// throttle from the game's own riders (that does change the game), to see what comes after a race that was won, and
// PS2_AUTOPILOT_LAPS=<n> makes an event that short.
//
// Where things are (read off the running program):
//   0x003B5C50 -> +0x300 the event: +0x1B8 the riders' craft (pointers), +0x3C4 the course, +0x3D0 how many laps
//                 +0x30C the event's settings: +0x48 how many riders, +0x4C how many of them are people
//   a craft: +0x30 it has finished, +0x5C0 the player's number (-1: the game's own rider), +0x840 where it is,
//            +0x1054 the driver of the game's own riders (+0xD80 what it does: 0 nothing, 2 and 3 it races)
//            +0x994 its lap, +0x1004 its place on the course: segment, point, how far to the next point (0..1)
//   a segment: +0x00 flags (closed for), +0x08 flags (open for), +0x1C its first point, +0x24 how many segments follow,
//              +0x30 -> pointers to them
//   a point: +0x10 the middle of the course there, +0x60 the length to the next one, +0x90 the next one (0: the segment ends)

#include "autopilot.hpp"

#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace sd2 {
namespace {

using namespace ps2;

constexpr std::uint32_t kGame = 0x003B5C50u;

struct Driver {
    std::uint32_t craft = 0;
    std::uint64_t frame = 0, still_since = 0, told = 0, reset_until = 0, gain_since = 0, moved = 0;
    float x = 0, z = 0, dx = 0, dz = 0, turning = 0;
    int steer = 0;
    float left = 0;  // the shortest way to the finish so far
    bool finished = false;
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

// The place on the middle of the course `ahead` units in front of the craft's own.
bool target(std::uint32_t craft, float ahead, float &x, float &z) {
    std::uint32_t segment = ld32(craft + 0x1004u), point = ld32(craft + 0x1008u);
    if (!pointer(segment) || !pointer(point)) return false;
    float t = f32(craft + 0x100Cu);
    for (int steps = 0; steps < 200; ++steps) {
        const std::uint32_t next = ld32(point + 0x90u);
        if (!pointer(next)) {
            const std::uint32_t count = ld32(segment + 0x24u), list = ld32(segment + 0x30u);
            if (!pointer(list) || !count || count > 16u) break;
            // the first way on that is open to everyone on this lap
            const std::uint32_t lap = ld32(craft + 0x994u), closed = lap == 0 ? 0x400u : lap == 1 ? 0x800u : 0x2000u;
            std::uint32_t way = 0;
            for (std::uint32_t i = 0; i < count && !way; ++i) {
                const std::uint32_t s = ld32(list + 4u * i);
                if (pointer(s) && !(ld32(s) & (closed | 0x200u))) way = s;
            }
            if (!way) way = ld32(list);
            if (!pointer(way) || !pointer(ld32(way + 0x1Cu))) break;
            segment = way;
            point = ld32(way + 0x1Cu);
            t = 0;
            continue;
        }
        const float length = f32(point + 0x60u), rest = length * (1.0f - t);
        if (ahead < rest && length > 0) {
            t += ahead / length;
            x = f32(point + 0x10u) + (f32(next + 0x10u) - f32(point + 0x10u)) * t;
            z = f32(point + 0x18u) + (f32(next + 0x18u) - f32(point + 0x18u)) * t;
            return true;
        }
        ahead -= rest;
        point = next;
        t = 0;
    }
    x = f32(point + 0x10u);
    z = f32(point + 0x18u);
    return true;
}

}

void autopilot(int player, native::Pad &pad) {
    static const std::string setting = os::env("PS2_AUTOPILOT");
    if (setting.empty() || setting == "0" || player < 0 || player > 1 || (player == 1 && setting != "both")) return;
    Driver &d = g_driver[player];
    std::uint32_t event = 0;
    const std::uint32_t craft = craft_of(player, event);
    if (!craft) {
        d = Driver{};
        return;
    }
    const std::uint64_t now = frames_run();
    if (craft != d.craft) {
        d = Driver{};
        d.craft = craft;
        d.still_since = d.told = now;
        std::fprintf(stderr, "[autopilot] player %d: driving from frame %llu, %u laps\n", player + 1, static_cast<unsigned long long>(now), ld32(event + 0x3D0u));
    }
    if (ld32(craft + 0x30u)) {
        if (!d.finished) std::fprintf(stderr, "[autopilot] player %d: finished at frame %llu, place %u\n", player + 1, static_cast<unsigned long long>(now), ld32(craft + 0x990u) + 1u);
        d.finished = true;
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
        if (step >= 20.0f) d.dx = d.dz = d.turning = 0;  // put somewhere else
        if (step > 0.3f) d.still_since = now;
        if (step > 0) d.moved = now;
        d.x = x;
        d.z = z;
        d.frame = now;
        const float speed = std::hypot(d.dx, d.dz);
        float tx = 0, tz = 0;
        d.steer = 0;
        if (speed > 0.05f && target(craft, 35.0f + speed * 30.0f, tx, tz)) {
            const float wx = tx - x, wz = tz - z;
            const float angle = std::atan2(d.dx * wz - d.dz * wx, d.dx * wx + d.dz * wz);
            // how fast the craft is turning already, so that it does not swing past the direction it should take
            const float turning = std::atan2(was_x * d.dz - was_z * d.dx, was_x * d.dx + was_z * d.dz);
            d.turning = d.turning * 0.8f + turning * 0.2f;
            const float amount = angle * 2.0f - d.turning * 25.0f;
            d.steer = static_cast<int>(127.0f * (amount > 1 ? 1 : amount < -1 ? -1 : amount));
        }
        const float left = f32(craft + 0x980u);
        if (d.gain_since == 0 || left < d.left - 15.0f) {
            d.left = left;
            d.gain_since = now;
        }
        // stuck, or going round without getting on: SELECT puts the craft back on the course
        if (now - d.still_since > 240 || now - d.gain_since > 480) {
            d.reset_until = now + 10;
            d.still_since = d.gain_since = now;
        }
        if (now - d.told >= 1200) {
            d.told = now;
            std::fprintf(stderr, "[autopilot] player %d: frame %llu, lap %u of %u, %.0f to the finish, place %u\n", player + 1, static_cast<unsigned long long>(now), ld32(craft + 0x994u) + 1u,
                         ld32(event + 0x3D0u), static_cast<double>(f32(craft + 0x980u)), ld32(craft + 0x990u) + 1u);
        }
    }
    if (now - d.moved > 5) {  // the waves always move a craft: the game is paused, and the menu is not the driver's
        d.still_since = d.gain_since = now;
        return;
    }
    constexpr int kSelect = 0, kCross = 14;
    pad.buttons = static_cast<std::uint16_t>(pad.buttons | 1u << kCross);
    pad.pressure[kCross] = 0xFF;
    if (now < d.reset_until) pad.buttons = static_cast<std::uint16_t>(pad.buttons | 1u << kSelect);
    pad.axes[2] = static_cast<std::uint8_t>(128 - d.steer);
}

}
