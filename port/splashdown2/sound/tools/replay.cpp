// The offline player: replays a recorded command log (tools/probes2events.py) through the native sound engine and writes what
// it mixes to a WAV file (48000 Hz, 16 bit, stereo), to be compared with the emulated sound chip's output of the same run.
//
//   replay --iso disc.iso --log events.txt --out native.wav [options]
//     --t0 S            leave out the first S seconds (the chip's dump starts when the chip is first touched; probes2events prints it)
//     --chip-t0 CYCLES  the same moment in IOP cycles (36864000 a second), and the commands take effect as on the emulated chip, which
//                       makes 32 samples at a time: a register write is heard from the next batch on. For sample-exact comparison.
//     --writes FILE     the emulated driver's own register writes (probes2events writes them from a PS2_TRACE_SPU2=2 log; needs --chip-t0).
//                       Every write the native driver makes then takes effect in the batch the same write (register and value) took effect
//                       in on the chip, so what is left to differ is what is computed. Writes without a counterpart are counted.
//     --chip-registers  (with --writes) the mixer gets the recorded volume, pitch, key and echo writes themselves and not the native driver's:
//                       what differs then is the mixer's own doing (decoder, envelopes, volumes, echo), not when a ramp takes a step
//     --own-writes FILE  (without --writes) lists the register writes the native driver makes, in the form --writes reads
//     --end S           stop at S seconds of IOP time
//     --adma FILE       the film sound as the chip took it in (PS2_DUMP_ADMA of the same run), standing in for IOP memory
//     --service log|own when the driver's loop passes happen: at the recorded "*ServiceVoices" times (default when the log has
//                       them), or on the engine's own timing (sd2snd::Timing), as in the game
//     --streams log|model  when streams start: at the recorded "*PlayStream" times (default when the log has them), or after the
//                       modelled preload time
//     --rpc             send everything through Driver::rpc() as the EE would (normal calls and 17160 byte batches), not handler by handler
//     --solo C:V        mix only voice V of core C (may be given several times)
//     --replies FILE    write the reply of every normal call (to check against the recorded replies)
//     --verbose         print the driver's console lines and the stream notifications
#include "sd2snd/driver.hpp"

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace sd2snd;

namespace {

struct IsoDisc : DiscReader {
    std::FILE *file = nullptr;
    std::uint64_t sectors_read = 0;
    bool read(std::uint32_t lsn, std::uint32_t sectors, std::uint8_t *out) override {
        if (!file || _fseeki64(file, static_cast<long long>(lsn) * 2048, SEEK_SET) != 0) return false;
        sectors_read += sectors;
        return std::fread(out, 2048, sectors, file) == sectors;
    }
};

struct WavSink : AudioSink {
    std::FILE *file = nullptr;
    std::uint64_t frames = 0, skip = 0;
    bool open(const char *path) {
        file = std::fopen(path, "wb");
        if (!file) return false;
        const std::uint8_t header[44] = {};
        std::fwrite(header, 1, sizeof header, file);
        return true;
    }
    void push(const std::int16_t *data, std::size_t count) override {
        if (skip >= count) {
            skip -= count;
            return;
        }
        data += skip * 2;
        count -= skip;
        skip = 0;
        std::fwrite(data, 4, count, file);
        frames += count;
    }
    void close() {
        const std::uint32_t bytes = static_cast<std::uint32_t>(frames * 4);
        const std::uint32_t words[] = {0x46464952u, 36 + bytes, 0x45564157u, 0x20746D66u, 16, 0x00020001u, 48000, 48000 * 4, 0x00100004u, 0x61746164u, bytes};
        std::fseek(file, 0, SEEK_SET);
        std::fwrite(words, 4, sizeof words / 4, file);
        std::fclose(file);
    }
};

struct ReplayHost : Host {
    std::FILE *adma = nullptr;
    bool verbose = false;
    double *now = nullptr;
    unsigned notified = 0, pieces = 0, prints = 0;
    void write_ee32(std::uint32_t address, std::uint32_t value) override {
        ++notified;
        if (verbose) std::printf("%10.4f  EE word 0x%08X = %u (stream start)\n", *now, address, value);
    }
    std::uint32_t movie_buffer(std::uint32_t slot) override { return 0x00089500u + slot * 0x6000u; }  // where the recorded run had it
    bool read_iop(std::uint32_t, std::uint8_t *out, std::uint32_t bytes) override {
        ++pieces;
        return adma && std::fread(out, 1, bytes, adma) == bytes;
    }
    void print(const char *text) override {
        ++prints;
        if (verbose) std::printf("%10.4f  driver: %s\n", *now, text);
    }
};

struct Event {
    std::uint64_t cycles;
    std::string name;
    int command;  // -1 for the '*' lines
    std::uint32_t w[16];
};

std::vector<Event> load(const char *path) {
    std::vector<Event> events;
    std::FILE *f = std::fopen(path, "r");
    if (!f) return events;
    char line[1024];
    while (std::fgets(line, sizeof line, f)) {
        Event e{};
        char name[64];
        int used = 0;
        if (std::sscanf(line, "%" SCNu64 " %63s%n", &e.cycles, name, &used) < 2) continue;
        e.name = name;
        e.command = -1;
        if (name[0] != '*')
            if (const char *open = std::strchr(name, '(')) e.command = std::atoi(open + 1);
        const char *p = line + used;
        for (int i = 0; i < 16; ++i) {
            char *end = nullptr;
            e.w[i] = static_cast<std::uint32_t>(std::strtoul(p, &end, 16));
            if (end == p) break;
            p = end;
        }
        events.push_back(e);
    }
    std::fclose(f);
    return events;
}

// The recorded writes, by core and register in the order they came. A 24-bit mask (key on, key off, wet) is found by the half that says something.
struct Writes {
    struct Write {
        std::uint64_t batch;
        std::uint32_t value;
    };
    struct Due {
        std::uint64_t batch;
        int core;
        std::uint32_t offset, value;
    };
    std::map<std::uint32_t, std::deque<Write>> by_register;
    std::vector<Due> due;
    std::uint64_t matched = 0, late = 0, unmatched = 0;
    std::map<std::uint32_t, std::uint64_t> unmatched_at;
    std::vector<std::string> first;
    static constexpr std::uint64_t kWindow = 6;  // batches a write may come after its command's probe

    bool load(const char *path) {
        std::FILE *f = std::fopen(path, "r");
        if (!f) return false;
        unsigned long long batch;
        unsigned core, offset, value;
        while (std::fscanf(f, "%llu %u %x %x", &batch, &core, &offset, &value) == 4) by_register[core << 16 | offset].push_back({batch, value});
        std::fclose(f);
        return true;
    }
    // where the recorded driver made this write: true and the batch, or false
    bool find(std::uint64_t now, int core, std::uint32_t offset, std::uint32_t value, std::uint64_t &batch) {
        const bool mask = offset == 0x1A0 || offset == 0x1A4 || offset == 0x18C;
        if (mask && offset != 0x18C && !(value & 0xFFFFu)) offset += 2, value >>= 16;
        value &= 0xFFFFu;
        std::deque<Write> &q = by_register[static_cast<std::uint32_t>(core) << 16 | offset];
        while (!q.empty() && q.front().batch < now) q.pop_front();
        if (mask && offset < 0x1A8 && offset >= 0x1A0) {  // the recorded driver keys both sides of a stereo stream with one write
            for (std::size_t i = 0; i < q.size() && q[i].batch <= now + kWindow; ++i)
                if (value && (q[i].value & value) == value) {
                    batch = q[i].batch;
                    q[i].value &= ~value;
                    return true;
                }
            return false;
        }
        for (std::size_t i = 0; i < q.size() && q[i].batch <= now + kWindow; ++i)
            if (q[i].value == value) {
                batch = q[i].batch;
                q.erase(q.begin(), q.begin() + static_cast<std::ptrdiff_t>(i) + 1);
                return true;
            }
        return false;
    }
};

bool in_batch(int command) {  // how the EE sends it (sound.md 1.3); 2, 8 and 9 were only ever seen inside batches
    switch (command) {
    case 2: case 7: case 8: case 9: case 10: case 17: case 18: case 19: case 21: case 22: case 24: case 25: return true;
    default: return false;
    }
}

}

int main(int argc, char **argv) {
    const char *iso = nullptr, *log = nullptr, *out = nullptr, *adma = nullptr, *service = nullptr, *streams = nullptr, *replies = nullptr, *written = nullptr, *own_writes = nullptr;
    double t0 = 0, end = 0;
    bool rpc = false, verbose = false, chip_registers = false;
    std::uint64_t chip_t0 = 0;
    std::uint64_t solo = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto value = [&]() { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--iso") iso = value();
        else if (a == "--log") log = value();
        else if (a == "--out") out = value();
        else if (a == "--adma") adma = value();
        else if (a == "--service") service = value();
        else if (a == "--streams") streams = value();
        else if (a == "--replies") replies = value();
        else if (a == "--writes") written = value();
        else if (a == "--own-writes") own_writes = value();
        else if (a == "--chip-registers") chip_registers = true;
        else if (a == "--t0") t0 = std::atof(value());
        else if (a == "--chip-t0") chip_t0 = std::strtoull(value(), nullptr, 10);
        else if (a == "--end") end = std::atof(value());
        else if (a == "--rpc") rpc = true;
        else if (a == "--verbose") verbose = true;
        else if (a == "--solo") {
            int c = 0, v = 0;
            if (std::sscanf(value(), "%d:%d", &c, &v) == 2) solo |= 1ull << (c * 24 + v);
        } else {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            return 2;
        }
    }
    if (!iso || !log || !out) {
        std::fprintf(stderr, "usage: replay --iso disc.iso --log events.txt --out native.wav [--t0 S] [--end S] [--adma FILE] [--service log|own]\n"
                             "              [--streams log|model] [--rpc] [--solo C:V] [--replies FILE] [--verbose]\n");
        return 2;
    }
    IsoDisc disc;
    disc.file = std::fopen(iso, "rb");
    if (!disc.file) {
        std::fprintf(stderr, "cannot open %s\n", iso);
        return 1;
    }
    const std::vector<Event> events = load(log);
    if (events.empty()) {
        std::fprintf(stderr, "no events in %s\n", log);
        return 1;
    }
    bool has_passes = false, has_starts = false, has_clocks = false;
    for (const Event &e : events) {
        has_passes |= e.name == "*ServiceVoices";
        has_clocks |= e.name == "*StreamClock";
        has_starts |= e.name == "*PlayStream" && e.w[0] < 64;
    }
    // the first logs (evidence/probes.py) wrote the stream's IOP address behind *PlayStream, not its slot: those cannot be used
    const bool passes_from_log = !rpc && (service ? std::strcmp(service, "log") == 0 : has_passes) && has_passes;
    const bool starts_from_log = !rpc && (streams ? std::strcmp(streams, "log") == 0 : has_starts) && has_starts;

    double now = 0;
    ReplayHost host;
    host.verbose = verbose;
    host.now = &now;
    if (adma) host.adma = std::fopen(adma, "rb");
    WavSink sink;
    if (!sink.open(out)) {
        std::fprintf(stderr, "cannot write %s\n", out);
        return 1;
    }
    sink.skip = chip_t0 ? chip_t0 / 768 : static_cast<std::uint64_t>(t0 * 48000.0 + 0.5);
    std::FILE *reply_file = replies ? std::fopen(replies, "w") : nullptr;

    Driver driver(disc, host);
    driver.mixer().set_solo(solo);
    if (chip_t0) {  // the emulated chip's input ring stands at (IOP cycles / 24576 % 16) * 32
        const std::uint64_t at_t0 = chip_t0 / 24576 % 16 * 32, skip = chip_t0 / 768;
        driver.mixer().set_input_phase(static_cast<unsigned>((at_t0 + 512 - skip % 512) % 512));
    }
    driver.set_manual_service(passes_from_log);
    driver.set_recorded_stream_starts(starts_from_log);
    driver.set_recorded_clocks(has_clocks && passes_from_log);

    std::vector<std::pair<double, std::int32_t>> stops, recorded_stops;  // when the driver freed a voice: here, and in the recorded run
    driver.on_voice_stop = [&](std::int32_t handle) { stops.push_back({now, handle}); };
    std::uint64_t frames = 0, counts[40] = {}, batches = 0;
    Writes writes;
    const bool follow = written && chip_t0 && writes.load(written);
    const auto batch_now = [&] { return (frames - std::min(frames, chip_t0 / 768)) / 32; };
    if (follow && chip_registers) {
        std::uint32_t wet[2] = {0xFFFFFF, 0xFFFFFF};
        std::vector<std::pair<Writes::Due, std::uint32_t>> all;  // in the order of the batches, and of the registers within one: key on comes last
        for (const auto &[at, queue] : writes.by_register) {
            const std::uint32_t offset = at & 0xFFFFu;
            if (offset >= 0x180 ? offset != 0x18C && offset != 0x18E && (offset < 0x1A0 || offset > 0x1A6) && (offset < 0x1000 || offset > 0x1004) : (offset & 0xFu) > 4) continue;
            const std::uint32_t order = offset == 0x1A0 || offset == 0x1A2 ? 2 : offset == 0x1A4 || offset == 0x1A6 ? 0 : 1;
            for (const Writes::Write &w : queue) all.push_back({{w.batch, static_cast<int>(at >> 16), offset, w.value}, order});
        }
        std::stable_sort(all.begin(), all.end(), [](const auto &a, const auto &b) { return a.first.batch != b.first.batch ? a.first.batch < b.first.batch : a.second < b.second; });
        for (auto &[w, order] : all) {
            if (w.offset == 0x1A2 || w.offset == 0x1A6) w.offset -= 2, w.value <<= 16;
            if (w.offset == 0x18C || w.offset == 0x18E) {
                std::uint32_t &bits = wet[w.core];
                bits = w.offset == 0x18C ? (bits & 0xFF0000u) | w.value : (bits & 0xFFFFu) | (w.value & 0xFFu) << 16;
                w.offset = 0x18C;
                w.value = bits;
            }
            writes.due.push_back(w);
        }
        std::reverse(writes.due.begin(), writes.due.end());
        driver.mixer().tap = [](int, std::uint32_t, std::uint32_t) { return true; };
    } else if (follow)
        driver.mixer().tap = [&](int core, std::uint32_t offset, std::uint32_t value) {
            std::uint64_t batch = 0;
            if (!writes.find(batch_now(), core, offset, value, batch)) {
                ++writes.unmatched;
                ++writes.unmatched_at[offset < 0x180 ? offset & 0xFu : offset];
                char text[96];
                std::snprintf(text, sizeof text, "%.4f s core %d register 0x%X = 0x%X", now, core, offset, value);
                if (writes.first.size() < (verbose ? 100000u : 12u)) writes.first.push_back(text);
                return false;
            }
            ++writes.matched;
            if (batch <= batch_now()) return false;
            ++writes.late;
            writes.due.push_back({batch, core, offset, value});
            return true;
        };
    std::FILE *own = own_writes && chip_t0 && !follow ? std::fopen(own_writes, "w") : nullptr;
    if (own)
        driver.mixer().tap = [&](int core, std::uint32_t offset, std::uint32_t value) {
            std::fprintf(own, "%" PRIu64 " %d %X %X\n", batch_now(), core, offset, value);
            return false;
        };
    const auto advance = [&](std::uint64_t cycles) {
        std::uint64_t target = cycles / 768;
        if (chip_t0 && cycles > chip_t0) target = chip_t0 / 768 + (cycles - chip_t0 + 24575) / 24576 * 32;
        while (!writes.due.empty()) {  // (never more than a few)
            const auto next = chip_registers ? writes.due.end() - 1 : std::min_element(writes.due.begin(), writes.due.end(), [](const Writes::Due &a, const Writes::Due &b) { return a.batch < b.batch; });
            const std::uint64_t at = chip_t0 / 768 + next->batch * 32;
            if (chip_registers ? at >= target : at > target) break;  // the recorded ones wait for the commands of their batch
            if (at > frames) driver.run(at - frames, sink), frames = at;
            const Writes::Due w = *next;
            writes.due.erase(next);
            driver.mixer().apply(w.core, w.offset, w.value);
        }
        if (target > frames) {
            driver.run(target - frames, sink);
            frames = target;
        }
        now = static_cast<double>(cycles) / 36864000.0;
    };
    const std::uint64_t last = end > 0 ? static_cast<std::uint64_t>(end * 36864000.0) : events.back().cycles + 36864000ull / 2;
    bool pass_waits = false;
    const auto usec = [](std::uint64_t cycles) { return cycles * 1000 / 36864; };
    std::uint64_t pass_at = 0;
    std::size_t clocks_taken = 0;
    for (std::size_t i = 0; i < events.size(); ++i) {
        const Event &e = events[i];
        if (e.cycles > last) break;
        // A pass takes the waiting batch first and slews the volumes after it; its probe is at its start, before those of the batch's commands.
        if (pass_waits && (e.command < 0 ? e.name != "*PrivateStopVoice" : !in_batch(e.command))) driver.service(usec(pass_at)), pass_waits = false;
        advance(e.cycles);
        if (e.command < 0) {
            if (e.name == "*ServiceVoices" && passes_from_log) pass_waits = true, pass_at = e.cycles;
            else if (e.name == "*StreamClock" && passes_from_log && i >= clocks_taken) {  // the stream thread's pass: every ramping voice reads the clock; 1 ms and more to the next pass
                std::vector<std::uint64_t> clocks{usec(e.cycles)};
                std::uint64_t before = e.cycles;
                clocks_taken = i + 1;
                for (std::size_t j = i + 1; j < events.size() && events[j].cycles < before + 36000; ++j) {
                    if (events[j].name != "*StreamClock") continue;
                    clocks.push_back(usec(before = events[j].cycles));
                    clocks_taken = j + 1;
                }
                driver.service_streams_at(std::move(clocks));
            }
            else if (e.name == "*PlayStream" && starts_from_log) driver.force_stream_start(e.w[0]);
            else if (e.name == "*PrivateStopVoice") recorded_stops.push_back({now, static_cast<std::int32_t>(e.w[0])});
            continue;
        }
        if (e.command < 40) ++counts[e.command];
        if (!rpc) {
            driver.exec(static_cast<std::uint32_t>(e.command), e.w);
            if (reply_file && !in_batch(e.command)) std::fprintf(reply_file, "%" PRIu64 " %d %08X\n", e.cycles, e.command, driver.result());
            continue;
        }
        std::uint32_t reply[8];
        if (!in_batch(e.command)) {
            driver.rpc(kServerNormal, static_cast<std::uint32_t>(e.command), e.w, 48, reply);
            if (reply_file) std::fprintf(reply_file, "%" PRIu64 " %d %08X\n", e.cycles, e.command, reply[0]);
            continue;
        }
        // the batched commands the recorded driver executed in one loop pass go into one batch, on the two servers in turn
        std::vector<std::uint8_t> batch(kBatchBytes, 0);
        std::uint32_t count = 0;
        std::size_t j = i;
        for (; j < events.size() && count < 64; ++j) {
            const Event &b = events[j];
            if (b.command < 0) {
                if (b.name == "*ServiceVoices") break;  // the recorded driver executed what follows in its next pass
                continue;
            }
            if (!in_batch(b.command)) break;
            const std::uint32_t command = static_cast<std::uint32_t>(b.command);
            std::memcpy(batch.data() + 8 + count * 268, &command, 4);
            std::memcpy(batch.data() + 8 + count * 268 + 4, b.w, 64);
            ++count;
            if (j != i && b.command < 40) ++counts[b.command];
        }
        const std::uint32_t sequence = static_cast<std::uint32_t>(batches / 2);
        std::memcpy(batch.data(), &count, 4);
        std::memcpy(batch.data() + 4, &sequence, 4);
        driver.rpc(batches & 1 ? kServerBatch2 : kServerBatch1, batches & 1 ? kBatch2 : kBatch1, batch.data(), batch.size(), reply);
        ++batches;
        i = j - 1;
    }
    advance(last);
    sink.close();
    if (own) std::fclose(own);
    if (reply_file) std::fclose(reply_file);

    const Driver::Stats &s = driver.stats;
    std::printf("replayed %zu log lines up to %.2f s: %s, %s%s\n", events.size(), static_cast<double>(last) / 36864000.0,
                passes_from_log ? "loop passes at the recorded times" : "loop passes on the driver's own timer",
                starts_from_log ? "stream starts at the recorded times" : "stream starts after the modelled preload",
                rpc ? ", through rpc() with real batches" : "");
    std::printf("wrote %" PRIu64 " frames (%.2f s) to %s\n", sink.frames, static_cast<double>(sink.frames) / 48000.0, out);
    std::printf("driver: %" PRIu64 " passes, %" PRIu64 " sounds loaded (%" PRIu64 " bytes, %" PRIu64 " refused), %" PRIu64 " sound voices started, %" PRIu64
                " streams started, %" PRIu64 " streams ended by themselves, %" PRIu64 " voice stops, %" PRIu64 " unknown normal commands\n",
                s.passes, s.sounds_loaded, s.bytes_loaded, s.load_failures, s.voices_started, s.streams_started, s.streams_ended, s.voices_ended, s.unknown);
    std::printf("host: %u stream-start words written to the EE, %u film pieces read, %u driver console lines, %" PRIu64 " disc sectors read, %" PRIu64 " batches sent\n",
                host.notified, host.pieces, host.prints, disc.sectors_read, batches);
    if (follow && !chip_registers) {
        std::printf("register writes: %" PRIu64 " made as the recorded driver made them (%" PRIu64 " of those heard later than their command's batch), %" PRIu64 " without a counterpart\n", writes.matched,
                    writes.late, writes.unmatched);
        for (const auto &[offset, count] : writes.unmatched_at) std::printf("  register 0x%X: %" PRIu64 "\n", offset, count);
        for (const std::string &text : writes.first) std::printf("  %s\n", text.c_str());
    }
    if (!recorded_stops.empty()) {
        // every voice stop of the recorded driver against the nearest stop of the same voice here
        unsigned same = 0, late = 0, missing = 0;
        double worst = 0;
        std::vector<bool> used(stops.size(), false);
        for (const auto &r : recorded_stops) {
            int best = -1;
            for (std::size_t i = 0; i < stops.size(); ++i)
                if (!used[i] && (stops[i].second & 0x3F) == (r.second & 0x3F) && (best < 0 || std::fabs(stops[i].first - r.first) < std::fabs(stops[static_cast<std::size_t>(best)].first - r.first)))
                    best = static_cast<int>(i);
            const double d = best < 0 ? 1e9 : stops[static_cast<std::size_t>(best)].first - r.first;
            if (best < 0 || std::fabs(d) > 0.25) {
                ++missing;
                if (verbose || missing <= 5) std::printf("  recorded voice stop at %.4f s (handle 0x%X) has no stop here\n", r.first, r.second);
                continue;
            }
            used[static_cast<std::size_t>(best)] = true;
            if (std::fabs(d) < 0.0015) ++same;
            else {
                ++late;
                if (verbose || late <= 8) std::printf("  voice stop of handle 0x%X: recorded %.4f s, here %+.1f ms\n", r.second, r.first, d * 1000.0);
            }
            worst = std::max(worst, std::fabs(d));
        }
        unsigned extra = 0;
        for (std::size_t i = 0; i < stops.size(); ++i) extra += !used[i];
        std::printf("voice stops: %zu recorded, %zu here: %u within 1.5 ms, %u further off (worst %.1f ms), %u missing here, %u only here\n", recorded_stops.size(), stops.size(),
                    same, late, worst * 1000.0, missing, extra);
    }
    std::printf("commands:");
    for (int c = 0; c < 40; ++c)
        if (counts[c]) std::printf(" %d:%" PRIu64, c, counts[c]);
    std::printf("\n");
    return 0;
}
