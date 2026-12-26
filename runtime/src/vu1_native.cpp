// Native code in place of VU1 microprograms: the registry, the switch and the comparison (ps2/vu1_native.hpp).
#include "ps2/vu1_native.hpp"

#include "gs/gif.hpp"
#include "ps2/os.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace ps2::vu1native {
namespace {

struct Entry {
    Module module;
    bool on = false, verify = false, shadow = false, present = false;
    std::string mode;
    unsigned long long calls = 0, handled = 0, refused = 0, compared = 0, differed = 0;
};

std::vector<Entry> &entries() {
    static std::vector<Entry> list;
    return list;
}

bool g_ready = false, g_any = false, g_stats = false;
std::uint32_t g_generation = 0;
bool g_dry = false;  // verify: nothing is sent
bool g_program_dry = false;  // shadow: the handler's packets went out, the program's must not
// verify: what the handler left, to compare with what the program leaves
Entry *g_pending = nullptr;
Vu0Regs g_before, g_native;
std::vector<std::uint8_t> g_before_mem, g_native_mem;
std::uint32_t g_pending_pc = 0;

std::uint64_t fnv(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

void report() {
    for (const Entry &e : entries()) {
        if (!e.on && !e.calls) continue;
        std::fprintf(stderr, "[vu1-native] %s%s%s: %llu calls, %llu handled, %llu refused", e.module.name, e.verify ? " (verify)" : "", e.mode.empty() ? "" : (" (" + e.mode + ")").c_str(),
                     e.calls, e.handled, e.refused);
        if (e.verify) std::fprintf(stderr, ", %llu compared, %llu differed", e.compared, e.differed);
        std::fprintf(stderr, "\n");
    }
}

void setup() {
    g_ready = true;
    auto &list = entries();
    for (Entry &e : list) e.on = e.module.on_by_default;
    const std::string text = os::env("PS2_VU1_NATIVE");
    std::size_t at = 0;
    while (at <= text.size() && !text.empty()) {
        std::size_t end = text.find(',', at);
        if (end == std::string::npos) end = text.size();
        std::string word = text.substr(at, end - at);
        at = end + 1;
        if (word.empty()) continue;
        if (word == "0" || word == "off" || word == "none") {
            for (Entry &e : list) e.on = false;
            continue;
        }
        if (word == "1" || word == "on" || word == "all") {
            for (Entry &e : list) e.on = true;
            continue;
        }
        bool off = false;
        if (word[0] == '-') off = true, word.erase(0, 1);
        std::string mode;
        if (const auto eq = word.find('='); eq != std::string::npos) mode = word.substr(eq + 1), word.erase(eq);
        bool found = false;
        for (Entry &e : list) {
            if (word != e.module.name) continue;
            found = true;
            if (off || mode == "0" || mode == "off") {
                e.on = false;
            } else {
                e.on = true;
                e.shadow = mode == "shadow";
                e.verify = mode == "verify" || e.shadow;
                e.mode = e.verify || mode == "1" || mode == "on" ? "" : mode;
            }
        }
        if (!found) std::fprintf(stderr, "[vu1-native] PS2_VU1_NATIVE names \"%s\", which is no module here\n", word.c_str());
    }
    for (const Entry &e : list) {
        g_any = g_any || e.on;
        if (e.on) std::fprintf(stderr, "[vu1-native] %s (%s) on%s%s\n", e.module.name, e.module.game, e.verify ? ", verify" : "", e.mode.empty() ? "" : (", " + e.mode).c_str());
    }
    g_stats = !os::env("PS2_VU1_NATIVE_STATS").empty();
    if (g_any && (g_stats || !text.empty())) os::at_exit(report);
}

}

Register::Register(const Module &module) {
    Entry e;
    e.module = module;
    entries().push_back(e);
}

bool any() {
    if (!g_ready) setup();
    return g_any;
}

// As the vector unit's XGKICK reads a packet (vu_micro.cpp, xgkick): tag after tag from `address` until one has EOP; a "tag" whose data
// is more than the memory holds ends it too, and a packet without an end is closed for the GIF.
void kick(Call &c, std::uint32_t address) {
    if (g_dry) return;
    const std::uint32_t first = address & (kQwords - 1);
    std::uint32_t end = 0;
    bool eop = false;
    while (!eop && end < kQwords) {
        std::uint64_t tag;
        std::memcpy(&tag, c.mem + ((first + end) & (kQwords - 1)) * 16, 8);
        const std::uint32_t nloop = static_cast<std::uint32_t>(tag) & 0x7FFFu, flg = static_cast<std::uint32_t>(tag >> 58) & 3u;
        std::uint32_t nreg = static_cast<std::uint32_t>(tag >> 60) & 0xFu;
        if (!nreg) nreg = 16;
        const std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        if (body >= kQwords - end) break;
        end += 1 + body;
        eop = (tag >> 15) & 1u;
    }
    end = std::min(end, kQwords);
    if (end) {
        if (first + end <= kQwords) {
            gif::transfer(1, c.mem + first * 16, end);
        } else {
            std::vector<std::uint8_t> whole(static_cast<std::size_t>(end) * 16);
            const std::uint32_t head = kQwords - first;
            std::memcpy(whole.data(), c.mem + first * 16, head * 16);
            std::memcpy(whole.data() + head * 16, c.mem, (end - head) * 16);
            gif::transfer(1, whole.data(), end);
        }
    }
    if (!eop) gif::end_runaway_kick(first);
}

void send(Call &, const void *packet, std::uint32_t count) {
    if (g_dry || !count) return;
    gif::transfer(1, static_cast<const std::uint8_t *>(packet), count);
}

bool verifying() { return g_pending != nullptr; }
bool program_dry() { return g_program_dry; }

bool dispatch(Vu0Regs &r, std::uint8_t *mem, const std::uint8_t *code, std::uint32_t generation, std::uint32_t pc, std::uint32_t top, std::uint32_t itop) {
    auto &list = entries();
    if (generation != g_generation) {
        g_generation = generation;
        for (Entry &e : list) e.present = e.on && fnv(code + e.module.address, e.module.size) == e.module.hash;
    }
    for (Entry &e : list) {
        if (!e.present || pc < e.module.address || pc >= e.module.address + e.module.size) continue;
        ++e.calls;
        Call call{r, mem, pc, top, itop, e.mode};
        if (!e.verify) {
            if (e.module.run(call)) {
                ++e.handled;
                return true;
            }
            ++e.refused;
            return false;
        }
        g_before = r;
        g_before_mem.assign(mem, mem + kQwords * 16);
        g_dry = !e.shadow;
        const bool done = e.module.run(call);
        g_dry = false;
        g_program_dry = e.shadow && done;
        if (done) {
            ++e.handled;
            g_native = r;
            g_native_mem.assign(mem, mem + kQwords * 16);
            g_pending = &e;
            g_pending_pc = pc;
        } else {
            ++e.refused;
        }
        r = g_before;
        std::memcpy(mem, g_before_mem.data(), kQwords * 16);
        return false;
    }
    return false;
}

void compare(Vu0Regs &r, std::uint8_t *mem) {
    Entry &e = *g_pending;
    g_pending = nullptr;
    g_program_dry = false;
    ++e.compared;
    const bool same_mem = std::memcmp(mem, g_native_mem.data(), kQwords * 16) == 0;
    std::uint32_t vf = 0;
    for (unsigned i = 0; i < 32; ++i)
        if ((e.module.vf_checked >> i & 1u) && std::memcmp(&r.vf[i], &g_native.vf[i], 16) != 0) vf |= 1u << i;
    if (same_mem && !vf && r.tpc == g_native.tpc) return;
    if (++e.differed > 8) return;
    std::fprintf(stderr, "[vu1-native] %s differs from the program started at 0x%04X: tpc 0x%04X (program) 0x%04X (native), vf mask %08X", e.module.name, g_pending_pc, r.tpc, g_native.tpc, vf);
    if (!same_mem) {
        unsigned shown = 0, total = 0;
        for (std::uint32_t q = 0; q < kQwords; ++q) {
            if (std::memcmp(mem + q * 16, g_native_mem.data() + q * 16, 16) == 0) continue;
            ++total;
            if (shown++ >= 4) continue;
            std::uint32_t a[4], b[4];
            std::memcpy(a, mem + q * 16, 16), std::memcpy(b, g_native_mem.data() + q * 16, 16);
            std::fprintf(stderr, "\n    qword 0x%03X: program %08X %08X %08X %08X, native %08X %08X %08X %08X", q, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
        }
        std::fprintf(stderr, "\n    %u quadwords of data memory differ", total);
    }
    std::fprintf(stderr, "\n");
}

}
