// Native code in place of VU1 microprograms: the registry, the switch and the comparison (ps2/vu1_native.hpp).
#include "ps2/vu1_native.hpp"

#include "gs/gif.hpp"
#include "ps2/os.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

namespace ps2::vu1native {
namespace {

struct Entry {
    Module module;
    bool on = false, verify = false, shadow = false, strict = false, present = false;
    std::string mode;
    // verify: what must come out equal, from Module::vf_checked and ::live. The first set counts wherever the program stops, the others
    // (for one place each) on top of it.
    struct Live {
        std::uint32_t pc = ~0u;
        std::uint32_t lanes[32] = {};  // of each VF register (bit n = lane n)
        std::uint32_t integers = 0;  // bit 16: the clip flag
    };
    std::vector<Live> live;
    std::uint32_t lanes(std::uint32_t pc, unsigned reg) const {
        std::uint32_t bits = live[0].lanes[reg];
        for (const Live &l : live)
            if (l.pc == pc) bits |= l.lanes[reg];
        return bits;
    }
    std::uint32_t integers(std::uint32_t pc) const {
        std::uint32_t bits = live[0].integers;
        for (const Live &l : live)
            if (l.pc == pc) bits |= l.integers;
        return bits;
    }
    std::vector<std::uint8_t> code;     // the module's code, once it has been seen
    std::vector<std::uint64_t> others;  // and what lay at its address and was something else
    // verify and shadow, where one of the two sides sends nothing: the time of the handler (verify) and of the program (shadow) alone
    unsigned long long native_ticks = 0, program_ticks = 0;
    unsigned long long calls = 0, handled = 0, refused = 0, compared = 0, differed = 0;
    std::map<std::uint32_t, unsigned long long> compared_at;  // by the place the program was started at
};

std::vector<Entry> &entries() {
    static std::vector<Entry> list;
    return list;
}

bool g_ready = false, g_any = false, g_stats = false;
std::uint32_t g_inner = ~0u;  // where the module with `inner` lies (one is enough so far), if it is on
// PS2_VU1_NATIVE_DUMP=<folder>: the state every program starts from, for writing a module: the first PS2_VU1_NATIVE_DUMP_N (4) starts
// of each (module at 0x1580, start address) as <hash of the first 64 bytes at 0x1580>_<pc>_<n>.bin: data memory (16 KiB), the 32 vector
// registers, the 16 integer registers, then pc, top, itop as 32-bit words.
std::string g_dump;
unsigned g_dump_n = 4;
std::uint32_t g_generation = 0;
bool g_dry = false;  // verify: nothing is sent
bool g_program_dry = false;  // shadow: the handler's packets went out, the program's must not
// verify: what the handler left, to compare with what the program leaves
Entry *g_pending = nullptr;
Vu0Regs g_before, g_native;
std::vector<std::uint8_t> g_before_mem, g_native_mem;
std::uint32_t g_pending_pc = 0, g_pending_top = 0;
// verify: the packets each side sends, in order
struct Packet {
    std::uint32_t address;
    std::vector<std::uint8_t> bytes;
    bool operator==(const Packet &) const = default;
};
std::vector<Packet> g_native_packets, g_program_packets;
bool g_recording = false;
// statistics: starts no handler took, by address: these ran as the translation of the program
std::map<std::uint32_t, unsigned long long> g_left;
unsigned long long g_starts = 0;
void record(std::vector<Packet> &to, const std::uint8_t *mem, std::uint32_t address, std::uint32_t start, std::uint32_t count, bool first) {
    if (first || to.empty()) to.push_back({address, {}});
    auto &bytes = to.back().bytes;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t *const q = mem + ((start + i) & (kQwords - 1)) * 16;
        bytes.insert(bytes.end(), q, q + 16);
    }
}

bool g_report = false;  // the counts were asked for
unsigned long long g_program_start = 0, g_kick_ticks = 0;
unsigned long long ticks() {
#if defined(__x86_64__)
    return __builtin_ia32_rdtsc();
#else
    return 0;
#endif
}

struct KickTime {
    unsigned long long start = g_stats ? ticks() : 0;
    ~KickTime() {
        if (g_stats) g_kick_ticks += ticks() - start;
    }
};

// A handler calculates as the vector unit does (rounding toward zero, no denormals) and may send a packet in the middle of that. What takes the
// packet, the renderer on a run with one thread, must not calculate like that: it gets the caller's mode, as from a program's XGKICK
// (vu_ops.hpp, vkick). No comparison with the program shows a mistake here, since nothing is sent while the handler is compared.
struct SenderFloat {
#if defined(__x86_64__)
    unsigned old = __builtin_ia32_stmxcsr();
    SenderFloat() { __builtin_ia32_ldmxcsr(old & ~0xE040u); }
    ~SenderFloat() { __builtin_ia32_ldmxcsr(old); }
#else
    SenderFloat() {}
    ~SenderFloat() {}
#endif
    SenderFloat(const SenderFloat &) = delete;
    SenderFloat &operator=(const SenderFloat &) = delete;
};

std::uint64_t fnv(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

void report() {
    static bool done = false;
    if (done) return;
    done = true;
    if (g_stats) {
        unsigned long long left = 0;
        for (const auto &[pc, count] : g_left) left += count;
        std::fprintf(stderr, "[vu1-native] %llu starts, %llu without native code", g_starts, left);
        for (const auto &[pc, count] : g_left) std::fprintf(stderr, " %04X: %llu", pc, count);
        std::fprintf(stderr, "\n");
    }
    for (const Entry &e : entries()) {
        if (!e.on && !e.calls) continue;
        std::fprintf(stderr, "[vu1-native] %s%s%s: %llu calls, %llu handled, %llu refused", e.module.name, e.strict ? " (strict)" : e.verify ? " (verify)" : "", e.mode.empty() ? "" : (" (" + e.mode + ")").c_str(),
                     e.calls, e.handled, e.refused);
        if (e.verify) std::fprintf(stderr, ", %llu compared, %llu differed", e.compared, e.differed);
        for (const auto &[pc, count] : e.compared_at) std::fprintf(stderr, " %s%04X: %llu%s", pc == e.compared_at.begin()->first ? "(" : "", pc, count, pc == e.compared_at.rbegin()->first ? ")" : ",");
        if (!e.shadow && e.handled) std::fprintf(stderr, ", the handler %.0f ticks a call without its kicks", static_cast<double>(e.native_ticks) / static_cast<double>(e.handled));
        if (e.shadow && e.compared) std::fprintf(stderr, ", the program %.0f ticks a call", static_cast<double>(e.program_ticks) / static_cast<double>(e.compared));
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
            if (word != e.module.name && word != "all") continue;
            found = true;
            if (off || mode == "0" || mode == "off") {
                e.on = false;
            } else {
                e.on = true;
                e.shadow = mode == "shadow";
                e.strict = mode == "strict";
                e.verify = mode == "verify" || e.shadow || e.strict;
                e.mode = e.verify || mode == "1" || mode == "on" ? "" : mode;
            }
        }
        if (!found) std::fprintf(stderr, "[vu1-native] PS2_VU1_NATIVE names \"%s\", which is no module here\n", word.c_str());
    }
    for (const Entry &e : list) {
        g_any = g_any || e.on;
        if (e.on && e.module.inner) g_inner = e.module.address;
        if (e.on) std::fprintf(stderr, "[vu1-native] %s (%s) on%s%s\n", e.module.name, e.module.game, e.verify ? ", verify" : "", e.mode.empty() ? "" : (", " + e.mode).c_str());
    }
    g_stats = !os::env("PS2_VU1_NATIVE_STATS").empty();
    g_dump = os::env("PS2_VU1_NATIVE_DUMP");
    if (const std::string n = os::env("PS2_VU1_NATIVE_DUMP_N"); !n.empty()) g_dump_n = static_cast<unsigned>(std::strtoul(n.c_str(), nullptr, 10));
    g_any = g_any || !g_dump.empty();
    if (g_any && (g_stats || !text.empty())) os::at_exit(report), g_report = true;
}

}

Register::Register(const Module &module) {
    Entry e;
    e.module = module;
    e.live.emplace_back();
    for (unsigned i = 0; i < 32; ++i) e.live[0].lanes[i] = module.vf_checked >> i & 1u ? 15u : 0u;
    for (const char *p = module.live; p && *p;) {
        while (*p == ' ') ++p;
        char *end = nullptr;
        if (p[0] == '@') {
            e.live.emplace_back();
            e.live.back().pc = static_cast<std::uint32_t>(std::strtoul(p + 1, &end, 16));
            p = end;
            continue;
        }
        if (std::strncmp(p, "clip", 4) == 0) {
            e.live.back().integers |= 1u << 16;
            p += 4;
            continue;
        }
        if (p[0] != 'v') break;
        const bool vector = p[1] == 'f';
        const unsigned long n = std::strtoul(p + 2, &end, 10) & 31u;
        p = end;
        Entry::Live &to = e.live.back();
        if (!vector) {
            to.integers |= 1u << n;
        } else if (*p == '.') {
            for (++p; *p && *p != ' '; ++p) to.lanes[n] |= 1u << (*p == 'w' ? 3 : *p - 'x');
        } else {
            to.lanes[n] = 15u;
        }
    }
    entries().push_back(e);
}

bool any() {
    if (!g_ready) setup();
    return g_any;
}

// As the vector unit's XGKICK reads a packet (vu_micro.cpp, xgkick): tag after tag from `address` until one has EOP; a "tag" whose data
// is more than the memory holds ends it too, and a packet without an end is closed for the GIF.
void kick(Call &c, std::uint32_t address) {
    if (g_dry && !g_recording) return;
    const KickTime time;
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
    if (g_recording) {
        if (end) record(g_native_packets, c.mem, first, first, end, true);
        if (g_dry) return;
    }
    const SenderFloat normal;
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
    const KickTime time;
    const SenderFloat normal;
    gif::transfer(1, static_cast<const std::uint8_t *>(packet), count);
}

void program_packet(const std::uint8_t *mem, std::uint32_t address, std::uint32_t start, std::uint32_t count, bool first) { record(g_program_packets, mem, address, start, count, first); }

<<<<<<< HEAD
bool comparing() { return g_recording; }
bool verifying() { return g_pending != nullptr; }
=======
// (true for the module while it runs, too: it is not pending before it is done)
bool verifying() { return g_pending != nullptr || g_recording; }
>>>>>>> sd2-native-vu1
bool program_dry() { return g_program_dry; }

namespace {
void write_state(const std::string &name, const Vu0Regs &r, const std::uint8_t *mem, const std::uint32_t (&tail)[3]) {
    std::FILE *const f = std::fopen(name.c_str(), "wb");
    if (!f) return;
    std::fwrite(mem, 1, kQwords * 16, f);
    std::fwrite(r.vf, 1, sizeof r.vf, f);
    std::fwrite(r.vi, 1, sizeof r.vi, f);
    std::fwrite(tail, 1, sizeof tail, f);
    std::fclose(f);
}

void dump(const Vu0Regs &r, const std::uint8_t *mem, const std::uint8_t *code, std::uint32_t pc, std::uint32_t top, std::uint32_t itop) {
    static std::map<std::pair<std::uint64_t, std::uint32_t>, unsigned> seen;
    const std::uint64_t key = fnv(code + 0x1580, 64);
    unsigned &n = seen[{key, pc}];
    if (n >= g_dump_n) return;
    char name[64];
    std::snprintf(name, sizeof name, "/%016llX_%04X_%u.bin", static_cast<unsigned long long>(key), pc, n++);
    const std::uint32_t tail[3] = {pc, top, itop};
    write_state(g_dump + name, r, mem, tail);
}
}

namespace {
// Which modules lie in micro memory. A game loads another one many times a frame, so the hash is worked out only for code that has not been
// looked at yet: a module that was found once is known by its bytes, code that was none by a quicker hash (a mistake there could only
// leave the program to itself). Two modules at one address exclude each other.
void find_modules(const std::uint8_t *code) {
    auto &list = entries();
    for (Entry &e : list) e.present = e.on && !e.code.empty() && std::memcmp(code + e.module.address, e.code.data(), e.code.size()) == 0;
    for (Entry &e : list) {
        if (!e.on || !e.code.empty()) continue;
        if (std::any_of(list.begin(), list.end(), [&](const Entry &o) { return o.present && o.module.address == e.module.address; })) continue;
        const std::uint8_t *const p = code + e.module.address;
        std::uint64_t quick = 0;
        for (std::size_t i = 0; i + 8 <= e.module.size; i += 8) {
            std::uint64_t v;
            std::memcpy(&v, p + i, 8);
            quick = ((quick ^ v) * 0x9E3779B97F4A7C15ull);
            quick ^= quick >> 29;
        }
        if (std::find(e.others.begin(), e.others.end(), quick) != e.others.end()) continue;
        if (fnv(p, e.module.size) == e.module.hash) {
            e.present = true;
            e.code.assign(p, p + e.module.size);
        } else if (e.others.size() < 256) {
            e.others.push_back(quick);
        }
    }
}
}

namespace {
bool offer(Vu0Regs &r, std::uint8_t *mem, const std::uint8_t *code, std::uint32_t generation, std::uint32_t pc, std::uint32_t top, std::uint32_t itop, bool inner) {
    auto &list = entries();
    if (generation != g_generation) {
        g_generation = generation;
        find_modules(code);
    }
    for (Entry &e : list) {
        if (!e.present || e.module.inner != inner || ((pc < e.module.address || pc >= e.module.address + e.module.size) && (!e.module.entry || pc != e.module.entry))) continue;
        ++e.calls;
        Call call{r, mem, pc, top, itop, e.mode};
        if (!e.verify) {
            const unsigned long long start = g_stats ? ticks() : 0, kicks = g_kick_ticks;
            if (e.module.run(call)) {
                ++e.handled;
                if (g_stats) e.native_ticks += ticks() - start - (g_kick_ticks - kicks);
                return true;
            }
            ++e.refused;
            return false;
        }
        g_before = r;
        g_before_mem.assign(mem, mem + kQwords * 16);
        // strict: what the module does not name as living across the resume is spoiled. If it mattered to the program, the program goes
        // wrong; if the handler looks at it, the handler does (it gets other numbers than the program, so the two cannot agree by chance)
        const auto spoil = [&](std::uint32_t vf, std::uint16_t vi) {
            for (std::uint32_t at = e.module.scratch * 16; at < e.module.scratch_end * 16; at += 4) std::memcpy(mem + at, &vf, 4);
            for (unsigned i = 1; i < 32; ++i)
                for (unsigned k = 0; k < 4; ++k)
                    if (!(e.lanes(pc, i) >> k & 1u)) r.vf[i].w[k] = vf;
            for (unsigned i = 1; i < 16; ++i)
                if (!(e.integers(pc) >> i & 1u)) r.vi[i] = vi;
        };
        if (e.strict) spoil(0x42F6E979u, 0x2351u);
        g_dry = !e.shadow;
        g_native_packets.clear(), g_program_packets.clear();
        g_recording = true;
        const unsigned long long start = ticks();
        const bool done = e.module.run(call);
        g_program_start = ticks();
        if (done) e.native_ticks += g_program_start - start;
        g_dry = g_recording = false;
        g_program_dry = e.shadow && done;
        if (done) {
            ++e.handled;
            g_native = r;
            g_native_mem.assign(mem, mem + kQwords * 16);
            g_pending = &e;
            g_pending_pc = pc, g_pending_top = top;
        } else {
            ++e.refused;
        }
        r = g_before;
        std::memcpy(mem, g_before_mem.data(), kQwords * 16);
        if (e.strict && done) spoil(0xC2F6E979u, 0x1235u);
        g_program_start = ticks();
        return false;
    }
    return false;
}
}

bool dispatch(Vu0Regs &r, std::uint8_t *mem, const std::uint8_t *code, std::uint32_t generation, std::uint32_t pc, std::uint32_t top, std::uint32_t itop) {
    if (!g_dump.empty()) [[unlikely]] dump(r, mem, code, pc, top, itop);
    const bool done = offer(r, mem, code, generation, pc, top, itop, false);
    if (g_stats) [[unlikely]] {
        ++g_starts;
        if (!done && !g_pending) ++g_left[pc];
    }
    return done;
}

bool inner(std::uint32_t pc) { return pc == g_inner; }
std::uint32_t returns_to() { return g_native.tpc; }
// Not while the program around it is being compared: its own code is what counts there.
bool dispatch_inner(Vu0Regs &r, std::uint8_t *mem, const std::uint8_t *code, std::uint32_t generation, std::uint32_t pc, std::uint32_t top, std::uint32_t itop) {
    return !g_pending && offer(r, mem, code, generation, pc, top, itop, true);
}

void compare(Vu0Regs &r, std::uint8_t *mem) {
    Entry &e = *g_pending;
    e.program_ticks += ticks() - g_program_start;
    g_pending = nullptr;
    g_program_dry = false;
    ++e.compared, ++e.compared_at[g_pending_pc];
    const std::uint32_t scratch = e.module.scratch * 16, scratch_end = e.module.scratch_end * 16;
    if (scratch_end) std::memcpy(g_native_mem.data() + scratch, mem + scratch, scratch_end - scratch);
    const bool same_mem = std::memcmp(mem, g_native_mem.data(), kQwords * 16) == 0;
    std::uint32_t vf = 0;
    for (unsigned i = 0; i < 32; ++i)
        for (unsigned k = 0; k < 4; ++k)
            if ((e.lanes(r.tpc, i) >> k & 1u) && r.vf[i].w[k] != g_native.vf[i].w[k]) vf |= 1u << i;
    std::uint32_t vi = 0;
    for (unsigned i = 0; i < 16; ++i)
        if ((e.integers(r.tpc) >> i & 1u) && r.vi[i] != g_native.vi[i]) vi |= 1u << i;
    if ((e.integers(r.tpc) >> 16 & 1u) && r.clip != g_native.clip) vi |= 1u << 16;
    const bool same_packets = g_native_packets == g_program_packets;
    if (same_mem && same_packets && !vf && !vi && r.tpc == g_native.tpc) return;
    if (++e.differed > 8) return;
    std::fprintf(stderr, "[vu1-native] %s differs from the program started at 0x%04X: tpc 0x%04X (program) 0x%04X (native), vf mask %08X, vi mask %04X", e.module.name, g_pending_pc, r.tpc, g_native.tpc, vf, vi);
    if (!same_packets) {
        std::fprintf(stderr, "\n    %zu packets (program) %zu (native)", g_program_packets.size(), g_native_packets.size());
        for (std::size_t i = 0; i < std::min(g_program_packets.size(), g_native_packets.size()); ++i) {
            const Packet &a = g_program_packets[i], &b = g_native_packets[i];
            if (a == b) continue;
            std::size_t at = 0;
            while (at < std::min(a.bytes.size(), b.bytes.size()) && a.bytes[at] == b.bytes[at]) ++at;
            std::fprintf(stderr, "; packet %zu: 0x%03X, %zu quadwords (program) 0x%03X, %zu (native), the same up to quadword %zu", i, a.address, a.bytes.size() / 16, b.address, b.bytes.size() / 16, at / 16);
            break;
        }
    }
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
        if (!g_dump.empty()) {
            const std::string name = g_dump + "/differs_" + e.module.name + "_" + std::to_string(e.differed);
            const std::uint32_t tail[3] = {g_pending_pc, g_pending_top, 0};
            write_state(name + ".bin", g_before, g_before_mem.data(), tail);
            write_state(name + "_program.bin", r, mem, tail);
        }
    }
    std::fprintf(stderr, "\n");
}

namespace {
void end_of_run() {
    if (g_report) report();
}
const Hook kHook{any, dispatch, verifying, program_dry, compare, program_packet, inner, returns_to, dispatch_inner, end_of_run};
const struct HookSetter { HookSetter() { set_hook(&kHook); } } g_hook_setter;
}

}
