// Splashdown: Rides Gone Wild (USA, SLUS-20686): the controller without PADMAN.
//
// The game links Sony's libpad 2500 (0x0038B748..0x0038CAE0). Its calls are of two kinds: requests, sent to the PADMAN
// module on the second processor by RPC (open a port, set the mode, ...), and questions, answered from a 256-byte buffer
// per port and slot that PADMAN fills by DMA every vertical blank (the buttons, the state, the mode table, ...).
// Here both kinds are answered at once from the host's controller state (ps2::native::pad_at), so the game no longer
// reads what PADMAN copied. PADMAN.IRX and SIO2MAN.IRX are not loaded while the pad is native (the EE is told they loaded);
// SIO2MAN stays when the card is not native too, because MCMAN needs it.
//
// What a controller is "in" (digital, analog, pressure mode, the lock, the motor table) has to live somewhere a saved
// state keeps it. It lives where libpad itself keeps it: in the game's buffer for that port and in libpad's port table,
// in the fields PADMAN would have written. The native side keeps nothing of its own.
//
// PS2_NATIVE=pad            on             PS2_NATIVE=-pad (or 0)   off: libpad and PADMAN as before
// PS2_NATIVE=pad=watch      off, but what the game's own libpad answers is printed when it changes

#include "autopilot.hpp"
#include "button_texts.hpp"
#include "iop/sif.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace sd2 {
bool card_native();  // card.cpp: the memory card is answered natively (MCMAN is not loaded)
}

namespace {

using namespace ps2;

// libpad's own data
constexpr std::uint32_t kPortTable = 0x004A0A10u;  // 0x70 a port, 0x1C a slot: +0 buffer, +4 motor area, +8, +12, +16 open
constexpr std::uint32_t kMotorArea = 0x004A0B00u;  // 0x80 a port, 0x20 a slot
constexpr std::uint32_t kInitFlag = 0x003BAB10u;

// the buffer of a port (the first of its two 128-byte halves), as PADMAN lays it out
// (read off a run with PADMAN, PS2_NATIVE=pad=watch; the names are those of the open ps2sdk's libpad where it has one)
constexpr std::uint32_t kData = 0, kActAlign = 40, kActData = 48, kCombData = 64, kModeTable = 80, kFrame = 88, kLength = 96, kModeConfig = 100, kModeCurId = 101,
                        kModel = 102, kDataReady = 103, kNrOfModes = 104, kModeCurOffs = 105, kNrOfActuators = 106, kNrOfCombs = 107, kPressMode = 108,
                        kMainMode = 109, kLock = 110, kState = 112, kReqState = 113, kOk = 114, kButtonMask = 121;

constexpr std::uint8_t kDigital = 0x41, kAnalog = 0x73, kPressure = 0x79;
constexpr std::uint32_t kStateDisconnected = 0, kStateStable = 6, kNotOpen = 99;

bool g_watch = false;

bool valid(std::uint32_t port, std::uint32_t slot) { return port < 2u && slot < 4u; }
std::uint32_t entry(std::uint32_t port, std::uint32_t slot) { return kPortTable + port * 0x70u + slot * 0x1Cu; }
bool is_open(std::uint32_t port, std::uint32_t slot) { return ld32(entry(port, slot) + 16u) != 0; }
std::uint32_t buffer(std::uint32_t port, std::uint32_t slot) { return ld32(entry(port, slot)); }

void result(Cpu &c, std::int32_t v) { c.r[2].sd[0] = v; }

// The button mask a DualShock 2 reports once it is in analog mode (all 18 buttons); nothing in digital mode.
void set_button_mask(std::uint32_t buf, bool analog) {
    static const std::uint8_t kMask[4] = {0xFF, 0xFF, 0x03, 0x00};
    for (std::uint32_t i = 0; i < 4; ++i) st8(buf + kButtonMask + i, analog ? kMask[i] : 0);
}

// A controller that has just been found: a DualShock 2 in digital mode, as after power-on. The values are the ones
// PADMAN writes for the emulated controller.
void plug_in(std::uint32_t buf) {
    for (std::uint32_t i = 0; i < 128; i += 4) st32(buf + i, 0);
    st8(buf + kModeConfig, 2);
    st8(buf + kModeCurId, kDigital);
    st8(buf + kModel, 3);
    st8(buf + kDataReady, 1);
    st8(buf + kNrOfModes, 2);
    st8(buf + kNrOfActuators, 2);
    st8(buf + kNrOfCombs, 1);
    st8(buf + kOk, 1);
    st16(buf + kModeTable, 4);       // digital
    st16(buf + kModeTable + 2u, 7);  // analog
    // the two motors: the small one (on or off) and the large one (a strength)
    static const std::uint8_t kActuators[8] = {0x01, 0x02, 0x00, 0x0A, 0x01, 0x01, 0x01, 0x14};
    for (std::uint32_t i = 0; i < 8; ++i) st8(buf + kActData + i, kActuators[i]);
    static const std::uint8_t kCombs[4] = {0x02, 0x00, 0x01, 0x00};
    for (std::uint32_t i = 0; i < 4; ++i) st8(buf + kCombData + i, kCombs[i]);
    for (std::uint32_t i = 0; i < 6; ++i) st8(buf + kActAlign + i, 0xFF);
    st8(buf + kActAlign + 6u, 6);
    set_button_mask(buf, false);
    st32(buf + kLength, 32);
    st8(buf + kData + 31u, 0x5A);
    st8(buf + kData + 1u, kDigital);
    st8(buf + kData + 2u, 0xFF);
    st8(buf + kData + 3u, 0xFF);
    st8(buf + kReqState, 0);
    st8(buf + kState, kStateStable);
}

// Brings the buffer's state in line with the host: plugged in or not. Returns the host's pad.
native::Pad sync(std::uint32_t port, std::uint32_t slot) {
    const native::Pad p = native::pad_at(static_cast<int>(port), static_cast<int>(slot));
    const std::uint32_t buf = buffer(port, slot);
    const std::uint8_t state = ld8(buf + kState);
    if (!p.connected) {
        if (state != kStateDisconnected) {
            st8(buf + kState, kStateDisconnected);
            st8(buf + kReqState, 0);
            st8(buf + kOk, 0);
            st32(buf + kLength, 0);
            native::set_rumble(native::pad_index(static_cast<int>(port), static_cast<int>(slot)), false, 0);
        }
    } else if (state != kStateStable) {
        plug_in(buf);
    }
    return p;
}

// what the game asked of the motors this run (scePadSetActDirect), for the line at exit
struct Rumble {
    std::uint64_t commands = 0, small_on = 0, large_on = 0;
    std::uint8_t strongest = 0;
} g_rumble;

void rumble_report() {
    if (g_rumble.commands)
        std::fprintf(stderr, "[native] pad: the game sent %llu motor commands to the host controller: %llu with the small motor on, %llu with the large motor on (strongest %u of 255)\n",
                     static_cast<unsigned long long>(g_rumble.commands), static_cast<unsigned long long>(g_rumble.small_on), static_cast<unsigned long long>(g_rumble.large_on),
                     g_rumble.strongest);
}

// ------------------------------------------------------------------------------------------------- the calls

bool pad_init(Cpu &c) {
    if (g_watch) return false;
    for (std::uint32_t port = 0; port < 2; ++port)
        for (std::uint32_t slot = 0; slot < 4; ++slot) {
            st32(entry(port, slot) + 16u, 0);
            st32(entry(port, slot) + 8u, 0);
            st32(entry(port, slot) + 12u, 0);
        }
    st32(kInitFlag, 1);
    result(c, 1);
    return true;
}

bool pad_end(Cpu &c) {
    if (g_watch) return false;
    st32(kInitFlag, 0);
    result(c, 1);
    return true;
}

bool pad_port_open(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0], buf = c.r[6].w[0];
    if (!valid(port, slot)) return false;
    if ((buf & 0x3Fu) || is_open(port, slot)) {
        result(c, 0);
        return true;
    }
    for (std::uint32_t half = 0; half < 2; ++half) {
        const std::uint32_t b = buf + half * 128u;
        for (std::uint32_t i = 0; i < 128; i += 4) st32(b + i, 0);
        for (std::uint32_t i = 0; i < 32; ++i) st8(b + i, 0xFF);
        st8(b + kState, 5);     // "executing a command" until the controller is looked at
        st8(b + kReqState, 2);
    }
    const std::uint32_t e = entry(port, slot);
    st32(e, buf);
    st32(e + 4u, kMotorArea + port * 0x80u + slot * 0x20u);
    st32(e + 8u, 0);
    st32(e + 12u, 0);
    st32(e + 16u, 1);
    result(c, 1);
    return true;
}

// The 32 bytes scePadRead hands the game, as PADMAN lays them out: status, id, two bytes of buttons (0 = pressed),
// in analog mode the four sticks, in pressure mode the twelve pressures; the rest 0 and 0x5A at the end.
void report(const native::Pad &p, std::uint8_t id, std::uint8_t *out) {
    std::memset(out, 0, 32);
    out[31] = 0x5A;
    out[1] = id;
    const std::uint16_t raw = static_cast<std::uint16_t>(~p.buttons);
    out[2] = static_cast<std::uint8_t>(raw);
    out[3] = static_cast<std::uint8_t>(raw >> 8);
    if (id == kDigital) return;
    std::memcpy(out + 4, p.axes, 4);
    if (id != kPressure) return;
    // right, left, up, down, triangle, circle, cross, square, l1, r1, l2, r2
    static const int kBits[12] = {5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9};
    for (int i = 0; i < 12; ++i) out[8 + i] = p.pressure[kBits[i]];
}

bool pad_read(Cpu &c) {
    sd2::button_texts();
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0], data = c.r[6].w[0];
    if (!valid(port, slot)) return false;
    if (!is_open(port, slot)) {
        result(c, 0);
        return true;
    }
    native::Pad p = sync(port, slot);
    const std::uint32_t buf = buffer(port, slot);
    if (p.connected && slot == 0) sd2::autopilot(static_cast<int>(port), p);
    if (!p.connected) {
        result(c, 0);
        return true;
    }
    std::uint8_t bytes[32];
    report(p, ld8(buf + kModeCurId), bytes);
    for (std::uint32_t i = 0; i < 32; ++i) {
        st8(buf + kData + i, bytes[i]);  // the buffer too: it is what libpad's own code would copy
        st8(data + i, bytes[i]);
    }
    st32(buf + kLength, 32);
    result(c, 32);
    return true;
}

bool pad_get_state(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0];
    if (!valid(port, slot)) return false;
    if (!is_open(port, slot)) {
        result(c, kNotOpen);
        return true;
    }
    result(c, sync(port, slot).connected ? kStateStable : kStateDisconnected);
    return true;
}

bool pad_get_req_state(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0];
    if (!valid(port, slot)) return false;
    result(c, 0);  // every request is done when its call returns
    if (is_open(port, slot)) sync(port, slot);
    return true;
}

bool pad_info_mode(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0];
    const std::int32_t term = static_cast<std::int32_t>(c.r[6].w[0]), index = static_cast<std::int32_t>(c.r[7].w[0]);
    if (!valid(port, slot)) return false;
    result(c, 0);
    if (!is_open(port, slot) || !sync(port, slot).connected) return true;
    const std::uint32_t buf = buffer(port, slot);
    const std::uint8_t id = ld8(buf + kModeCurId), offs = ld8(buf + kModeCurOffs), modes = ld8(buf + kNrOfModes);
    switch (term) {
    case 1: result(c, id == 0xF3 ? 0 : id >> 4); break;                              // the mode it is in: 4 digital, 7 analog
    case 2: result(c, ld16(buf + kModeTable + 2u * offs)); break;                    // the same from the mode table
    case 3: result(c, offs); break;
    case 4: result(c, index == -1 ? modes : index >= 0 && index < modes ? ld16(buf + kModeTable + 2u * static_cast<std::uint32_t>(index)) : 0); break;
    default: break;
    }
    return true;
}

bool pad_info_act(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0];
    const std::int32_t actuator = static_cast<std::int32_t>(c.r[6].w[0]), term = static_cast<std::int32_t>(c.r[7].w[0]);
    if (!valid(port, slot)) return false;
    result(c, 0);
    if (!is_open(port, slot) || !sync(port, slot).connected) return true;
    const std::uint32_t buf = buffer(port, slot);
    const std::int32_t count = ld8(buf + kNrOfActuators);
    if (actuator >= count) return true;
    if (actuator == -1) result(c, count);
    else if (actuator >= 0 && term >= 1 && term <= 4) result(c, ld8(buf + kActData + static_cast<std::uint32_t>(actuator) * 4u + static_cast<std::uint32_t>(term - 1)));
    return true;
}

bool pad_set_main_mode(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0], mode = c.r[6].w[0], lock = c.r[7].w[0];
    if (!valid(port, slot)) return false;
    result(c, 0);
    if (!is_open(port, slot) || !sync(port, slot).connected) return true;
    const std::uint32_t buf = buffer(port, slot);
    st8(buf + kModeCurId, mode ? kAnalog : kDigital);  // leaving or entering analog also ends the pressure mode
    st8(buf + kModeCurOffs, mode ? 1 : 0);
    st8(buf + kMainMode, mode ? 1 : 0);
    st8(buf + kPressMode, 0);
    st8(buf + kLock, static_cast<std::uint8_t>(lock));
    set_button_mask(buf, mode != 0);
    st8(buf + kReqState, 0);
    result(c, 1);
    return true;
}

bool pad_set_act_align(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0], data = c.r[6].w[0];
    if (!valid(port, slot)) return false;
    result(c, 0);
    if (!is_open(port, slot) || !sync(port, slot).connected) return true;
    const std::uint32_t buf = buffer(port, slot);
    for (std::uint32_t i = 0; i < 6; ++i) st8(buf + kActAlign + i, ld8(data + i));
    st8(buf + kReqState, 0);
    result(c, 1);
    return true;
}

bool pad_set_act_direct(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0], data = c.r[6].w[0];
    if (!valid(port, slot)) return false;
    result(c, 0);
    if (!is_open(port, slot) || !sync(port, slot).connected) return true;
    const std::uint32_t buf = buffer(port, slot);
    bool small_motor = false;
    std::uint8_t large = 0;
    for (std::uint32_t i = 0; i < 6; ++i) {
        const std::uint8_t which = ld8(buf + kActAlign + i), value = ld8(data + i);
        if (which == 0) small_motor = value & 1u;
        if (which == 1) large = value;
    }
    native::set_rumble(native::pad_index(static_cast<int>(port), static_cast<int>(slot)), small_motor, large);
    ++g_rumble.commands;
    if (small_motor) ++g_rumble.small_on;
    if (large) ++g_rumble.large_on;
    g_rumble.strongest = std::max(g_rumble.strongest, large);
    result(c, 1);
    return true;
}

bool pad_info_press_mode(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0];
    if (!valid(port, slot)) return false;
    // a DualShock 2 has pressure-sensitive buttons; it says so (the button mask) once it is in analog mode
    result(c, is_open(port, slot) && sync(port, slot).connected && ld8(buffer(port, slot) + kModeCurId) != kDigital ? 1 : 0);
    return true;
}

bool pad_enter_press_mode(Cpu &c) {
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0];
    if (!valid(port, slot)) return false;
    result(c, 0);
    if (!is_open(port, slot) || !sync(port, slot).connected) return true;
    const std::uint32_t buf = buffer(port, slot);
    if (ld8(buf + kModeCurId) != kDigital) {
        st8(buf + kModeCurId, kPressure);
        st8(buf + kPressMode, 1);
    }
    st8(buf + kReqState, 0);
    result(c, 1);
    return true;
}

// ---- the rest of libpad that is in the translation. Nothing in the program calls these (no call instruction and no pointer to any of
// them outside libpad itself, and 0 calls in every run), but each of them would send a request to PADMAN, which is not loaded when
// the pad is native: they are answered here so that no call can ever wait for a module that is not there.

bool pad_get_button_mask(Cpu &c) {  // 0x0038C5F8: answered from the buffer, as libpad does
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0];
    if (!valid(port, slot)) return false;
    result(c, 0);
    if (!is_open(port, slot) || !sync(port, slot).connected) return true;
    const std::uint32_t buf = buffer(port, slot);
    if (ld8(buf + kOk) != 1 || ld8(buf + kModeConfig) < 2 || ld8(buf + kModel) < 2) return true;
    result(c, static_cast<std::int32_t>(ld8(buf + kButtonMask) | ld8(buf + kButtonMask + 1u) << 8 | ld8(buf + kButtonMask + 2u) << 16 | ld8(buf + kButtonMask + 3u) << 24));
    return true;
}

bool pad_set_button_info(Cpu &c) {  // 0x0038C6B0: which buttons report their pressure; any at all is the pressure mode
    if (g_watch) return false;
    const std::uint32_t port = c.r[4].w[0], slot = c.r[5].w[0], info = c.r[6].w[0];
    if (!valid(port, slot)) return false;
    result(c, 0);
    if (!is_open(port, slot) || !sync(port, slot).connected) return true;
    const std::uint32_t buf = buffer(port, slot);
    if (ld8(buf + kModeCurId) != kDigital) {
        st8(buf + kModeCurId, info ? kPressure : kAnalog);
        st8(buf + kPressMode, info ? 1 : 0);
    }
    st8(buf + kReqState, 0);
    result(c, 1);
    return true;
}

bool pad_answer_one(Cpu &c) {  // 0x0038C870 (request 0x0B) and 0x0038CA78 (request 0x14): settings a host controller does not have
    if (g_watch) return false;
    result(c, 1);
    return true;
}

bool pad_get_port_max(Cpu &c) {
    if (g_watch) return false;
    result(c, 2);
    return true;
}

bool pad_get_slot_max(Cpu &c) {
    if (g_watch) return false;
    result(c, native::pad_index(static_cast<int>(c.r[4].w[0]), 1) >= 0 ? 4 : 1);  // four slots where a multitap is
    return true;
}

bool pad_get_mod_version(Cpu &c) {
    if (g_watch) return false;
    result(c, 0x0400);
    return true;
}

// ------------------------------------------------------------------------------------------------- save states

// A state that was saved while the pad was native has libpad set up (its flag is 1) without ever having reached PADMAN: libpad's
// RPC client was never bound, and PADMAN, if it is in the state at all, has no port open. The game's own libpad cannot go on from
// there (it would read buffers nobody fills: a dead controller). So the native pad goes on, whatever the switch says. This needs
// no section in the state, so it also holds for states of builds before this one.
constexpr std::uint32_t kRpcClient = 0x004A09C0u;  // libpad's client for server 0x80000100; +0x24 is the server it is bound to

void state_load(const std::uint8_t *, std::size_t) {
    if (native::active("pad") || ld32(kInitFlag) != 1 || ld32(kRpcClient + 0x24u) != 0) return;
    if (native::activate("pad"))
        std::fprintf(stderr, "[native] pad: the state was saved with the native pad (libpad never reached PADMAN in it): the native pad goes on (PS2_NATIVE has it off for a start from power-on)\n");
    else
        std::fprintf(stderr, "[native] pad: WARNING: this state was saved with the native pad and this run cannot switch it on: the controller will not answer. Start the run without PS2_NATIVE=-pad (or =0) to use this state.\n");
}

constexpr native::StateHooks kStateHooks = {"pad", nullptr, state_load, nullptr};
struct RegisterState {
    RegisterState() { native::add_state(kStateHooks); }
} g_register_state;

// ------------------------------------------------------------------------------------------------- watch mode

// The arguments of the call that is running (libpad's calls do not nest), kept where the function begins and
// printed with its result where it returns.
struct Running {
    std::uint32_t a[4] = {};
};
Running g_running[12];
std::int64_t g_last[12][2][4];
bool g_last_set = false;
std::uint8_t g_last_buf[2][4][128];

void note(Cpu &c, int which) {
    for (int i = 0; i < 4; ++i) g_running[which].a[i] = c.r[4 + i].w[0];
}

bool watch_returns(Cpu &c, int which, const char *name, int args) {
    if (!g_watch) return false;
    if (!g_last_set) {
        g_last_set = true;
        for (auto &f : g_last)
            for (auto &p : f)
                for (auto &s : p) s = INT64_MIN;
    }
    const Running &r = g_running[which];
    const std::uint32_t port = r.a[0] & 1u, slot = r.a[1] & 3u;
    const std::int32_t v0 = static_cast<std::int32_t>(c.r[2].w[0]);
    // a key of the arguments after port and slot, so InfoMode(1) and InfoMode(4) are told apart
    const std::int64_t key = (std::int64_t{v0} << 16) ^ (args > 2 ? std::int64_t{r.a[2] & 0xFFu} << 8 : 0) ^ (args > 3 ? std::int64_t{r.a[3] & 0xFFu} : 0);
    if (g_last[which][port][slot] != key) {
        g_last[which][port][slot] = key;
        std::fprintf(stderr, "[native] pad watch: frame %llu %s(", static_cast<unsigned long long>(frames_run()), name);
        for (int i = 0; i < args; ++i) std::fprintf(stderr, "%s%d", i ? ", " : "", static_cast<std::int32_t>(r.a[i]));
        std::fprintf(stderr, ") = %d\n", v0);
    }
    if (which == 2 && valid(r.a[0], r.a[1]) && is_open(r.a[0], r.a[1])) {  // scePadRead: the buffer behind it, when anything but the buttons changes
        const std::uint32_t table = buffer(port, slot);
        const std::uint32_t buf = table + (ld32(table + kFrame) < ld32(table + 128u + kFrame) ? 128u : 0u);
        std::uint8_t now[128];
        for (std::uint32_t i = 0; i < 128; ++i) now[i] = ld8(buf + i);
        std::uint8_t cmp[128];
        std::memcpy(cmp, now, 128);
        std::memset(cmp + 2, 0, 18);          // buttons, sticks, pressures
        std::memset(cmp + kFrame, 0, 8);      // the frame counter and the one after it
        if (std::memcmp(cmp, g_last_buf[port][slot], 128) != 0) {
            std::memcpy(g_last_buf[port][slot], cmp, 128);
            std::fprintf(stderr, "[native] pad watch: frame %llu buffer of port %u slot %u:", static_cast<unsigned long long>(frames_run()), port, slot);
            for (std::uint32_t i = 0; i < 128; ++i) std::fprintf(stderr, "%s%02X", i % 16 ? " " : "\n[native] pad watch:   ", now[i]);
            std::fputc('\n', stderr);
        }
    }
    return false;
}

// PS2_NATIVE_TRACE=pad, in every mode (so the game's own library can be compared): the bytes of each motor command that differs from the
// one before, and what the host's motors were set to when the game next reads the pads.
void trace_motors(Cpu &c, int which) {
    static const bool on = os::env("PS2_NATIVE_TRACE") == "pad";
    if (!on || (which != 2 && which != 8)) return;
    const std::uint32_t port = c.r[4].w[0] & 1u;
    static std::uint64_t sent[2] = {~0ull, ~0ull};
    static int host[2] = {-1, -1};
    if (which == 8) {
        std::uint64_t bytes = 0;
        for (std::uint32_t i = 0; i < 6; ++i) bytes = bytes << 8 | ld8(c.r[6].w[0] + i);
        if (sent[port] != bytes) std::fprintf(stderr, "[native] pad: frame %llu port %u motor command %012llX\n", static_cast<unsigned long long>(frames_run()), port, static_cast<unsigned long long>(bytes));
        sent[port] = bytes;
    } else if (const int now = pad_rumble(native::pad_index(static_cast<int>(port), static_cast<int>(c.r[5].w[0] & 3u))); host[port] != now) {
        host[port] = now;
        std::fprintf(stderr, "[native] pad: frame %llu port %u motors small %d large %d\n", static_cast<unsigned long long>(frames_run()), port, now & 0xFF, now >> 8);
    }
}

#define WATCHED(index, function, name, args)                                   \
    bool watch_##function(Cpu &c) {                                            \
        trace_motors(c, index);                                                \
        if (g_watch) note(c, index);                                           \
        return function(c);                                                    \
    }                                                                          \
    bool returns_##function(Cpu &c) { return watch_returns(c, index, name, args); }

WATCHED(0, pad_init, "scePadInit", 1)
WATCHED(1, pad_port_open, "scePadPortOpen", 3)
WATCHED(2, pad_read, "scePadRead", 2)
WATCHED(3, pad_get_state, "scePadGetState", 2)
WATCHED(4, pad_get_req_state, "scePadGetReqState", 2)
WATCHED(5, pad_info_act, "scePadInfoAct", 4)
WATCHED(6, pad_info_mode, "scePadInfoMode", 4)
WATCHED(7, pad_set_main_mode, "scePadSetMainMode", 4)
WATCHED(8, pad_set_act_direct, "scePadSetActDirect", 2)
WATCHED(9, pad_set_act_align, "scePadSetActAlign", 2)
WATCHED(10, pad_info_press_mode, "scePadInfoPressMode", 2)
WATCHED(11, pad_enter_press_mode, "scePadEnterPressMode", 2)

std::string upper_name(const std::string &path) {
    std::size_t start = path.find_last_of("\\/:");
    start = start == std::string::npos ? 0 : start + 1;
    std::string name = path.substr(start, path.find(';', start) - start);
    for (char &ch : name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return name;
}

bool g_native = false, g_filter_set = false;

bool start(const std::string &mode) {
    g_watch = mode == "watch";
    if (!mode.empty() && !g_watch) {
        std::fprintf(stderr, "[native] pad: PS2_NATIVE=pad=%s is not a mode (watch is)\n", mode.c_str());
        return false;
    }
    g_native = !g_watch;
    if (!g_filter_set) {
        g_filter_set = true;
        os::at_exit(rumble_report);
        sif::add_module_filter([](const std::string &path) {
            if (!g_native) return false;
            const std::string name = upper_name(path);
            if (name == "PADMAN.IRX") return true;
            // SIO2MAN drives the controller and memory card ports for PADMAN and MCMAN: it goes when neither of them is loaded
            return name == "SIO2MAN.IRX" && sd2::card_native();
        });
    }
    return true;
}

// libpad's code, 0x0038B748..0x0038CAE0, as it is in SLUS_206.86
constexpr native::Check kChecks[] = {
    {0x0038B748u, 0x00001398u, 0x359C4EB6E65EBBD1ull},
};

constexpr native::Hook kHooks[] = {
    {0x0038B860u, watch_pad_init, "scePadInit"},
    {0x0038BA40u, pad_end, "scePadEnd"},
    {0x0038BAC0u, watch_pad_port_open, "scePadPortOpen"},
    {0x0038BE10u, watch_pad_read, "scePadRead"},
    {0x0038BE90u, watch_pad_get_state, "scePadGetState"},
    {0x0038BFA8u, watch_pad_get_req_state, "scePadGetReqState"},
    {0x0038C030u, watch_pad_info_act, "scePadInfoAct"},
    {0x0038C270u, watch_pad_info_mode, "scePadInfoMode"},
    {0x0038C3A8u, watch_pad_set_main_mode, "scePadSetMainMode"},
    {0x0038C460u, watch_pad_set_act_direct, "scePadSetActDirect"},
    {0x0038C520u, watch_pad_set_act_align, "scePadSetActAlign"},
    {0x0038C760u, watch_pad_info_press_mode, "scePadInfoPressMode"},
    {0x0038C7C0u, watch_pad_enter_press_mode, "scePadEnterPressMode"},
    {0x0038C5F8u, pad_get_button_mask, "scePadGetButtonMask"},
    {0x0038C6B0u, pad_set_button_info, "scePadSetButtonInfo"},
    {0x0038C870u, pad_answer_one, "libpad request 0x0B"},
    {0x0038C940u, pad_get_port_max, "scePadGetPortMax"},
    {0x0038C9A8u, pad_get_slot_max, "scePadGetSlotMax"},
    {0x0038CA10u, pad_get_mod_version, "scePadGetModVersion"},
    {0x0038CA78u, pad_answer_one, "libpad request 0x14"},
    {0x0038B998u, returns_pad_init, "scePadInit.returns"},
    {0x0038BC9Cu, returns_pad_port_open, "scePadPortOpen.returns"},
    {0x0038BE84u, returns_pad_read, "scePadRead.returns"},
    {0x0038BF00u, returns_pad_get_state, "scePadGetState.returns"},
    {0x0038BFF0u, returns_pad_get_req_state, "scePadGetReqState.returns"},
    {0x0038C148u, returns_pad_info_act, "scePadInfoAct.returns"},
    {0x0038C3A0u, returns_pad_info_mode, "scePadInfoMode.returns"},
    {0x0038C454u, returns_pad_set_main_mode, "scePadSetMainMode.returns"},
    {0x0038C518u, returns_pad_set_act_direct, "scePadSetActDirect.returns"},
    {0x0038C5F0u, returns_pad_set_act_align, "scePadSetActAlign.returns"},
    {0x0038C7B4u, returns_pad_info_press_mode, "scePadInfoPressMode.returns"},
    {0x0038C80Cu, returns_pad_enter_press_mode, "scePadEnterPressMode.returns"},
};

constexpr native::Group kGroup = {"pad", "Splashdown: Rides Gone Wild, SLUS-20686", true, kChecks, std::size(kChecks), kHooks, std::size(kHooks), start};
const native::Register g_register(kGroup);

}
