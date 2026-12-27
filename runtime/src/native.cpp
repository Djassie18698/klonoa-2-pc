// Native hooks (ps2/native.hpp): the table of handlers that translated code asks, and the switch.
//
// PS2_NATIVE (environment or switches.txt), a list separated by commas, read from left to right, starting from every
// group's own default:
//   0, off, none     every group off: the game runs its own code everywhere, as a build without hooks does
//   1, on, all       every group on
//   name             the group `name` on            name=mode   on, and the group is told `mode` (files=compare)
//   -name, name=0    the group `name` off
//   -0x002677D0      the hook at that address off   -hookname   the same by the hook's name
// PS2_NATIVE_TRACE=1 (or a group's name) prints every call that reaches a hook.

#include "ps2/native.hpp"

#include "iop/iop.hpp"
#include "iop/sif.hpp"
#include "iop/sio2.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace ps2 {

namespace native {

namespace {

// Open addressing, the address's word number as the hash: a lookup is one or two compares.
constexpr std::uint32_t kSlots = 1024;
struct Slot {
    std::uint32_t address = 0;
    Handler handler = nullptr;
    std::uint32_t hook = 0;  // index into g_live, for the counters and the trace
};
Slot g_slots[kSlots];
bool g_any = false;

struct Live {
    const Group *group;
    const Hook *hook;
    std::uint64_t calls = 0, handled = 0;
    bool trace = false;
};
std::vector<Live> g_live;

struct Known {
    const Group *group;
    bool active = false;
    std::string mode;
};
std::vector<Known> &groups() {
    static std::vector<Known> list;  // filled by constructors of static objects, so made on first use
    return list;
}
std::vector<std::uint32_t> g_compiled;
bool g_compiled_known = false;
bool g_report_set = false;

std::uint32_t slot_of(std::uint32_t address) { return (address >> 2) & (kSlots - 1); }

std::string lower(std::string text) {
    for (char &ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}

struct Switch {
    std::vector<std::pair<std::string, std::string>> items;  // word, mode ("" when none); in order
};

Switch read_switch() {
    Switch s;
    std::string text = os::env("PS2_NATIVE");
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t end = std::min(text.find(',', at), text.size());
        std::string item = text.substr(at, end - at);
        at = end + 1;
        while (!item.empty() && item.back() == ' ') item.pop_back();
        while (!item.empty() && item.front() == ' ') item.erase(item.begin());
        if (item.empty()) continue;
        const std::size_t eq = item.find('=');
        if (eq == std::string::npos) s.items.emplace_back(lower(item), "");
        else s.items.emplace_back(lower(item.substr(0, eq)), item.substr(eq + 1));
    }
    return s;
}

bool is_off(const std::string &mode) { return mode == "0" || lower(mode) == "off"; }

// The hook `h` of group `g`: does a word of the switch take it out?
bool hook_off(const Switch &s, const Hook &h) {
    char address[16];
    std::snprintf(address, sizeof address, "-0x%08x", h.address);
    for (const auto &[word, mode] : s.items) {
        if (word.empty() || word[0] != '-') continue;
        if (word == address || (h.name && word.substr(1) == lower(h.name))) return true;
        // -2677d0 and -0x2677D0 as well
        char *end = nullptr;
        const unsigned long long value = std::strtoull(word.c_str() + 1, &end, 16);
        if (end && !*end && end != word.c_str() + 1 && value == h.address) return true;
    }
    return false;
}

void report() {
    for (const Live &l : g_live)
        if (l.calls)
            std::fprintf(stderr, "[native] %s %s (0x%08X): %llu calls, %llu handled natively\n", l.group->name, l.hook->name ? l.hook->name : "", l.hook->address,
                         static_cast<unsigned long long>(l.calls), static_cast<unsigned long long>(l.handled));
}

}

void add(const Group &group) { groups().push_back({&group, false, {}}); }

namespace {
std::vector<const StateHooks *> &state_parts() {
    static std::vector<const StateHooks *> list;
    return list;
}
constexpr char kPortSection[] = "port";
}

void add_state(const StateHooks &hooks) { state_parts().push_back(&hooks); }

// A section in a state file: the tag "port", the part's name (8 bytes), the length, the bytes. Any number of them, then the file goes on.
void state(ps2::state::Stream &s) {
    if (s.transient()) {
        for (const StateHooks *part : state_parts())
            if (part->checkpoint) part->checkpoint(s.saving());
        return;
    }
    if (s.saving()) {
        for (const StateHooks *part : state_parts()) {
            std::vector<std::uint8_t> bytes;
            if (part->save) part->save(bytes);
            if (bytes.empty()) continue;
            char name[8] = {};
            std::strncpy(name, part->name, sizeof name - 1);
            s.tag(kPortSection);
            s.bytes(name, sizeof name);
            s.vec(bytes);
        }
        return;
    }
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> found;
    while (s.next_is(kPortSection)) {
        char name[8];
        std::vector<std::uint8_t> bytes;
        s.tag(kPortSection);
        s.bytes(name, sizeof name);
        name[sizeof name - 1] = 0;
        s.vec(bytes);
        found.emplace_back(name, std::move(bytes));
    }
    for (const StateHooks *part : state_parts()) {
        if (!part->load) continue;
        const std::vector<std::uint8_t> *bytes = nullptr;
        for (const auto &[name, data] : found)
            if (name == part->name) bytes = &data;
        part->load(bytes ? bytes->data() : nullptr, bytes ? bytes->size() : 0);
    }
    for (const auto &[name, data] : found) {
        bool known = false;
        for (const StateHooks *part : state_parts()) known = known || name == part->name;
        if (!known) std::fprintf(stderr, "[native] the state holds %zu bytes of \"%s\", which this build has no native code for: left out\n", data.size(), name.c_str());
    }
}

void compiled(const std::uint32_t *addresses, std::size_t count) {
    g_compiled.assign(addresses, addresses + count);
    std::sort(g_compiled.begin(), g_compiled.end());
    g_compiled_known = true;
}

std::uint64_t hash(std::uint32_t address, std::uint32_t size) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::uint32_t i = 0; i < size; ++i) h = (h ^ g_ram[(address + i) & (kRamSize - 1)]) * 0x100000001B3ull;
    return h;
}

bool active(const char *group) {
    for (const Known &k : groups())
        if (k.active && std::strcmp(k.group->name, group) == 0) return true;
    return false;
}

// Checks the group against the program in memory, asks its start() and puts its hooks into the table.
bool switch_on(Known &k, const Switch &sw, const std::string &trace) {
    const Group &g = *k.group;
    // Is this the program the group was written for?
    bool fits = true;
    for (std::size_t i = 0; i < g.check_count; ++i) {
        const Check &c = g.checks[i];
        const std::uint64_t found = std::uint64_t{c.address} + c.size <= kRamSize ? hash(c.address, c.size) : 0;
        if (found == c.hash) continue;
        std::fprintf(stderr, "[native] %s: off, this is not the program it is for (%s): the %u bytes at 0x%08X hash to 0x%016llX, not 0x%016llX\n", g.name,
                     g.game ? g.game : "?", c.size, c.address, static_cast<unsigned long long>(found), static_cast<unsigned long long>(c.hash));
        fits = false;
        break;
    }
    if (!fits) return false;
    if (g.start && !g.start(k.mode)) {
        std::fprintf(stderr, "[native] %s: off, it could not start\n", g.name);
        return false;
    }
    k.active = true;
    std::size_t placed = 0, missing = 0, off = 0;
    for (std::size_t i = 0; i < g.hook_count; ++i) {
        const Hook &h = g.hooks[i];
        if (hook_off(sw, h)) { ++off; continue; }
        if (g_compiled_known && !std::binary_search(g_compiled.begin(), g_compiled.end(), h.address)) {
            std::fprintf(stderr, "[native] %s: the hook %s at 0x%08X is not in this build's translation (add the address to the game's natives.txt and build again)\n",
                         g.name, h.name ? h.name : "", h.address);
            ++missing;
            continue;
        }
        std::uint32_t s = slot_of(h.address);
        std::uint32_t tries = 0;
        while (g_slots[s].handler && g_slots[s].address != h.address && ++tries < kSlots) s = (s + 1) & (kSlots - 1);
        if (tries >= kSlots) break;
        g_slots[s] = {h.address, h.handler, static_cast<std::uint32_t>(g_live.size())};
        g_live.push_back({&g, &h, 0, 0, trace == "1" || trace == "all" || trace == g.name});
        ++placed;
    }
    g_any = g_any || placed != 0;
    std::fprintf(stderr, "[native] %s: on%s%s", g.name, k.mode.empty() ? "" : " as ", k.mode.c_str());
    if (g.hook_count) std::fprintf(stderr, ", %zu hooks", placed);  // a group without any does its work from start()
    if (off) std::fprintf(stderr, ", %zu switched off", off);
    if (missing) std::fprintf(stderr, ", %zu not in the translation", missing);
    std::fprintf(stderr, " (%s)\n", g.game ? g.game : "?");
    return true;
}

namespace {
// One line at the end of every run of a build that has a port, whatever the switch: what the second processor had to do.
bool g_iop_report_set = false;
void iop_report() {
    std::fprintf(stderr, "[iop] this run: the game asked for %u modules, %u were not loaded (native code stands in), %u were loaded; the IOP processor ran %llu cycles of module code\n",
                 sif::modules_asked(), sif::modules_stood_in(), sif::modules_asked() - sif::modules_stood_in(), static_cast<unsigned long long>(iop::executed_cycles()));
}
}

void program_loaded() {
    if (!groups().empty() && !g_iop_report_set) {
        g_iop_report_set = true;
        os::at_exit(iop_report);
    }
    for (Slot &s : g_slots) s = Slot{};
    g_live.clear();
    g_any = false;
    if (groups().empty()) return;
    const Switch sw = read_switch();
    const std::string trace = lower(os::env("PS2_NATIVE_TRACE"));
    for (Known &k : groups()) {
        const Group &g = *k.group;
        k.active = false;
        k.mode.clear();
        bool on = g.on_by_default;
        for (const auto &[word, mode] : sw.items) {
            if (word == "0" || word == "off" || word == "none") on = false;
            else if (word == "1" || word == "on" || word == "all") { on = true; k.mode.clear(); }
            else if (word == g.name) { on = !is_off(mode); k.mode = on ? mode : std::string(); }
            else if (word == std::string("-") + g.name) on = false;
        }
        if (!on) {
            const std::string how = sw.items.empty() ? " (PS2_NATIVE=" + std::string(g.name) + " turns it on)" : std::string(" (PS2_NATIVE)");
            std::fprintf(stderr, "[native] %s: off%s\n", g.name, how.c_str());
            continue;
        }
        switch_on(k, sw, trace);
    }
    if (g_any && !g_report_set) {
        g_report_set = true;
        os::at_exit(report);
    }
}

bool activate(const char *group, const std::string &mode) {
    for (Known &k : groups()) {
        if (std::strcmp(k.group->name, group) != 0) continue;
        if (k.active) return true;
        k.mode = mode;
        if (!switch_on(k, read_switch(), lower(os::env("PS2_NATIVE_TRACE")))) return false;
        if (g_any && !g_report_set) {
            g_report_set = true;
            os::at_exit(report);
        }
        return true;
    }
    return false;
}

Pad pad(int index) {
    Pad p;
    const iop::sio2::HostPad h = iop::sio2::host_pad_state(index);
    p.connected = h.connected;
    p.buttons = h.buttons;
    std::memcpy(p.axes, h.axes, 4);
    for (int i = 0; i < 16; ++i) p.pressure[i] = (h.buttons >> i) & 1u ? h.pressure[i] : 0;
    return p;
}

int pad_index(int port, int slot) {
    if (port < 0 || port > 1 || slot < 0 || slot > 3) return -1;
    if (iop::sio2::multitap_enabled()) return port == 0 ? slot : slot == 0 ? 1 : -1;
    return slot == 0 ? port : -1;
}

Pad pad_at(int port, int slot) { return pad(pad_index(port, slot)); }

void set_rumble(int index, bool small_motor, std::uint8_t large) {
    if (!snapshot::speculating()) iop::sio2::set_host_rumble(index, static_cast<std::uint16_t>((small_motor ? 1u : 0u) | (std::uint32_t{large} << 8)));
}

std::string game_dir() { return g_options.game_dir; }

std::string disc_dir() {
    std::error_code error;
    if (g_options.disc_path.empty() || !std::filesystem::is_directory(os::path(g_options.disc_path), error)) return {};
    return g_options.disc_path;
}

}

bool native_call(Cpu &c, std::uint32_t pc) {
    using namespace native;
    if (!g_any) return false;
    std::uint32_t s = slot_of(pc);
    while (g_slots[s].address != pc) {
        if (!g_slots[s].handler) return false;
        s = (s + 1) & (kSlots - 1);
    }
    Live &l = g_live[g_slots[s].hook];
    ++l.calls;
    if (l.trace) [[unlikely]] {
        const std::uint32_t a0 = c.r[4].w[0], a1 = c.r[5].w[0], a2 = c.r[6].w[0], a3 = c.r[7].w[0], v0 = c.r[2].w[0], ra = c.r[31].w[0];
        const bool handled = g_slots[s].handler(c);
        l.handled += handled;
        std::fprintf(stderr, "[native] frame %llu %s %s 0x%08X(%08X, %08X, %08X, %08X) v0 %08X ra %08X: %s", static_cast<unsigned long long>(frames_run()),
                     l.group->name, l.hook->name ? l.hook->name : "", pc, a0, a1, a2, a3, v0, ra, handled ? "native" : "game");
        if (handled) std::fprintf(stderr, ", v0 = %08X", c.r[2].w[0]);
        std::fputc('\n', stderr);
        return handled;
    }
    const bool handled = g_slots[s].handler(c);
    l.handled += handled;
    return handled;
}

}
