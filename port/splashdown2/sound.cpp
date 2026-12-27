// Splashdown: Rides Gone Wild (SLUS-20686): the game's sound driver, natively.
//
// The game's sound driver is its own IOP module, MODULES/PS2SOUND.IRX, on top of LIBSD.IRX and the sound chip (SPU2). The EE talks to it
// over three SIF RPC servers: 0x34567 (one command, answered), 0x12346 and 0x23456 (batches of up to 64 commands). The engine in
// port/splashdown2/sound (sd2snd) takes the same calls and makes the same sound without the IOP and without the chip. This file puts
// it into the game:
//   - the two modules are not loaded (sif::set_module_filter), so none of their code runs and nobody touches the chip;
//   - the three servers are HLE servers that hand each call to sd2snd::Driver::submit. The engine takes it in the next pass of its loop, as
//     the module did, and a single command is answered after the time the module took for it (sd2snd::Timing), so loading a menu or a
//     course takes the same time either way;
//   - the engine's mix takes the chip's place in the chip's own batch of 32 samples (spu2::set_source), so it goes the same way out:
//     the host's sound queue, PS2_DUMP_AUDIO, PS2_AUDIO_DUMP, and it stays tied to emulated time;
//   - film sound: the EE's film player copies PCM into an IOP buffer whose address command 27 gives it; that buffer is real IOP
//     memory here too, and the engine's block-transfer input reads it;
//   - save states and run-ahead: the engine's state is a section of its own in a state file (native::StateHooks).
//
// PS2_NATIVE=sound / -sound switches it (the group "sound"). A state file says by itself which driver it was saved with, and the run
// follows it: a state saved with the game's own driver goes on with that driver (it is in the state's IOP memory), one saved with the
// native engine goes on with the native engine, whatever the switch says. The switch decides at power-on and at an IOP reboot.
// PS2_NATIVE_TRACE=sound prints every call (sound+: also the SettingsVoice commands inside the batches).

#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/sif.hpp"
#include "iop/spu2.hpp"
#include "ps2/disc.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/system.hpp"
#include "sd2snd/driver.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace ps2;

constexpr std::uint32_t kStateVersion = 2;  // 1: without g_batch_at
constexpr std::uint32_t kMovieSlots = 6, kMovieSlotBytes = 0x6000;  // the driver's stream slots (Init is sent 6), 0x6000 bytes each

struct Disc final : sd2snd::DiscReader {
    bool read(std::uint32_t lsn, std::uint32_t sectors, std::uint8_t *out) override { return disc::read(lsn, sectors, out); }
};

std::uint64_t g_batch_at = 0;    // the IOP's clock at the chip's last batch: the engine is then 32 frames further (Driver::run)
std::uint32_t g_movie_base = 0;  // IOP address of the film buffers, 0 until the game asks for one
bool g_trace = false;

struct HostSide final : sd2snd::Host {
    // the driver did this with sceSifSetDma: one word into EE memory ("the stream has started")
    void write_ee32(std::uint32_t address, std::uint32_t value) override {
        const std::uint32_t at = address & 0x1FFFFFFFu;
        if (at > kRamSize - 4) return;
        std::memcpy(g_ram + at, &value, 4);
        watch_span(at, 4, "sd2snd:notify");
        if (g_trace) std::fprintf(stderr, "[sd2snd] frame %llu: EE word 0x%08X = %u\n", static_cast<unsigned long long>(frames_run()), address, value);
    }
    std::uint32_t movie_buffer(std::uint32_t slot) override {
        if (!g_movie_base) {
            g_movie_base = iop::kernel::alloc(kMovieSlots * kMovieSlotBytes);
            if (!g_movie_base) std::fprintf(stderr, "[sd2snd] no IOP memory for the film sound buffers: films are silent\n");
            else std::memset(iop::ram_ptr(g_movie_base), 0, kMovieSlots * kMovieSlotBytes);
        }
        return g_movie_base ? g_movie_base + (slot < kMovieSlots ? slot : 0) * kMovieSlotBytes : 0;
    }
    bool read_iop(std::uint32_t address, std::uint8_t *out, std::uint32_t bytes) override {
        const std::uint32_t at = iop::phys(address);
        if (!address || at >= iop::kRamSize || bytes > iop::kRamSize - at) return false;
        std::memcpy(out, iop::ram_ptr(address), bytes);
        return true;
    }
    void answered(std::uint32_t ret, std::uint32_t ret_size, const std::uint32_t *reply, std::uint64_t at_us) override;
    void print(const char *text) override {
        if (!snapshot::speculating()) std::fprintf(stderr, "[sd2snd] driver: %s\n", text);
    }
};

Disc g_disc;
HostSide g_host;
std::unique_ptr<sd2snd::Driver> g_driver;
bool g_wanted = false;     // the group is on: the engine takes the game's sound from power-on
bool g_attached = false;   // the engine answers the game now (the servers are its own, the chip's output is its mix)
bool g_installed = false;  // the callbacks below are registered with the runtime

// what the run did, for the line at exit
struct Counts {
    std::uint64_t normal = 0, batches = 0, frames = 0, loud_frames = 0, modules = 0, attaches = 0;
    std::int32_t peak = 0;
} g_counts;

struct Out final : sd2snd::AudioSink {
    std::int16_t *to;
    explicit Out(std::int16_t *out) : to(out) {}
    void push(const std::int16_t *frames, std::size_t count) override {
        std::memcpy(to, frames, count * 2 * sizeof(std::int16_t));
        to += count * 2;
    }
};

// the chip's batch: `frames` stereo frames of emulated time
void render(std::int16_t *out, std::size_t frames) {
    if (!g_driver) return;
    g_batch_at = iop::kernel::now();
    Out sink(out);
    g_driver->run(frames, sink);
    std::int32_t peak = 0;
    for (std::size_t i = 0; i < frames * 2; ++i) peak = std::max(peak, std::abs(static_cast<std::int32_t>(out[i])));
    g_counts.frames += frames;
    if (peak > 16) g_counts.loud_frames += frames;
    g_counts.peak = std::max(g_counts.peak, peak);
}

constexpr std::uint64_t kBatchUs = 32ull * 1000000 / 48000;

// The answer to a single command: the game waits for it. PS2_NATIVE_SOUND_WAIT=0 answers at once.
bool g_answer_now = false;
void HostSide::answered(std::uint32_t ret, std::uint32_t ret_size, const std::uint32_t *reply, std::uint64_t at_us) {
    const std::uint32_t back = std::min<std::uint32_t>({ret_size, 32u, kRamSize - ret});
    if (back) {
        std::memcpy(g_ram + ret, reply, back);
        watch_span(ret, back, "sd2snd:reply");
    }
    if (g_answer_now) return;
    const std::uint64_t begin = g_driver->now_us() - std::min(g_driver->now_us(), kBatchUs);
    const std::uint64_t at = g_batch_at + iop::kernel::usec_to_cycles(at_us - std::min(at_us, begin));
    sif::complete_call_at(std::max(at, iop::kernel::now() + 1), sd2snd::kServerNormal);
    if (g_trace && !snapshot::speculating()) std::fprintf(stderr, "[sd2snd] frame %llu: answered %08X\n", static_cast<unsigned long long>(frames_run()), reply[0]);
}

bool serve(std::uint32_t server, std::uint32_t method, std::uint32_t args, std::uint32_t args_size, std::uint32_t ret, std::uint32_t ret_size) {
    if (!g_driver) return true;
    iop::spu2::start_ticks();  // the engine's time (nothing to do when the chip's batches run already)
    // the bytes the EE sent, as they are in its memory now (a batch is sent without waiting: the EE may reuse the buffer after the call)
    static std::vector<std::uint8_t> sent;
    const std::uint32_t from = args & (kRamSize - 1);
    const std::size_t size = std::min<std::size_t>({args_size, sd2snd::kBatchBytes, kRamSize - from});
    sent.assign(g_ram + from, g_ram + from + size);
    // The call's time on the engine's clock. A single command is answered when the engine's loop has taken it and done it; the calls that come
    // meanwhile wait for that, as they did for the module's one thread.
    static const bool wait = os::env("PS2_NATIVE_SOUND_WAIT") != "0";
    bool answered = server != sd2snd::kServerNormal;
    if (answered || wait) {
        const std::uint64_t begin = g_driver->now_us() - std::min(g_driver->now_us(), kBatchUs), since = iop::kernel::now() - std::min(iop::kernel::now(), g_batch_at);
        g_driver->submit(server, method, sent.data(), sent.size(), ret, ret_size, begin + std::min<std::uint64_t>(since * 1000 / 36864, kBatchUs));
    } else {
        std::uint32_t reply[8] = {};
        g_driver->rpc(server, method, sent.data(), sent.size(), reply);
        g_answer_now = true;
        g_host.answered(ret, ret_size, reply, 0);
        g_answer_now = false;
        answered = true;
    }
    if (snapshot::speculating()) return answered;
    if (server == sd2snd::kServerNormal) ++g_counts.normal;
    else ++g_counts.batches;
    if (g_trace) {
        std::uint32_t w[4] = {};
        std::memcpy(w, sent.data(), std::min<std::size_t>(sent.size(), sizeof w));
        if (server == sd2snd::kServerNormal)
            std::fprintf(stderr, "[sd2snd] frame %llu: command %u (%08X %08X %08X %08X, %u bytes)\n", static_cast<unsigned long long>(frames_run()), method, w[0],
                         w[1], w[2], w[3], args_size);
        else
            std::fprintf(stderr, "[sd2snd] frame %llu: batch on 0x%05X, %u commands, sequence %u\n", static_cast<unsigned long long>(frames_run()), server, w[0], w[1]);
        if (server != sd2snd::kServerNormal)
            for (std::uint32_t i = 0; i < w[0] && i < 64 && 8 + (i + 1) * 268 <= sent.size(); ++i) {
                std::uint32_t c[10];
                std::memcpy(c, sent.data() + 8 + i * 268, sizeof c);
                if (c[0] == sd2snd::kSettingsVoice && os::env("PS2_NATIVE_TRACE") != "sound+") continue;  // about 8 a frame in a race
                std::fprintf(stderr, "[sd2snd]   batched command %u (%08X %08X %08X %08X %08X %08X %08X %08X %08X)\n", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9]);
            }
    }
    return answered;
}

// The engine takes the game's sound: its servers under the three ids, its mix in the chip's place. `fresh`: with an engine as after
// power-on (the IOP has started anew, so the game will load its driver, that is send Init, again).
void attach(bool fresh) {
    if (fresh || !g_driver) {
        g_driver = std::make_unique<sd2snd::Driver>(g_disc, g_host);
        g_movie_base = 0;
    }
    // one thread for all three, as the module's: calls are taken in the order the EE sent them. Not in save states (see state_load).
    for (const std::uint32_t id : {sd2snd::kServerNormal, sd2snd::kServerBatch1, sd2snd::kServerBatch2})
        sif::register_hle_server(id, [id](std::uint32_t method, std::uint32_t args, std::uint32_t args_size, std::uint32_t ret, std::uint32_t ret_size) {
            return serve(id, method, args, args_size, ret, ret_size);
        }, sd2snd::kServerNormal, false);
    iop::spu2::set_source(render);
    if (!g_attached) ++g_counts.attaches;
    g_attached = true;
}

// The game's own driver has the sound (a state that was saved with it): the chip's mix goes out again. The servers are the module's
// already, the state brought them.
void detach() {
    iop::spu2::set_source({});
    g_attached = false;
}

std::string upper_name(const std::string &path) {
    std::size_t start = path.find_last_of("\\/:");
    start = start == std::string::npos ? 0 : start + 1;
    std::string name = path.substr(start, path.find(';', start) - start);
    for (char &ch : name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return name;
}

void report() {
    if (!g_counts.attaches) return;
    std::fprintf(stderr, "[sd2snd] native sound: %llu commands and %llu batches from the game, %llu modules not loaded, %.1f s of sound made (%.1f s not silent, peak %d)\n",
                 static_cast<unsigned long long>(g_counts.normal), static_cast<unsigned long long>(g_counts.batches), static_cast<unsigned long long>(g_counts.modules),
                 static_cast<double>(g_counts.frames) / 48000.0, static_cast<double>(g_counts.loud_frames) / 48000.0, g_counts.peak);
    if (!g_driver) return;
    const sd2snd::Driver::Stats &s = g_driver->stats;
    std::fprintf(stderr, "[sd2snd] engine: %llu sounds loaded (%llu bytes), %llu voices and %llu streams started, %llu voices and %llu streams ended, %llu passes, %llu unknown commands, %llu failed loads\n",
                 static_cast<unsigned long long>(s.sounds_loaded), static_cast<unsigned long long>(s.bytes_loaded), static_cast<unsigned long long>(s.voices_started),
                 static_cast<unsigned long long>(s.streams_started), static_cast<unsigned long long>(s.voices_ended), static_cast<unsigned long long>(s.streams_ended),
                 static_cast<unsigned long long>(s.passes), static_cast<unsigned long long>(s.unknown), static_cast<unsigned long long>(s.load_failures));
}

void install() {
    if (g_installed) return;
    g_installed = true;
    const std::string trace = os::env("PS2_NATIVE_TRACE");
    g_trace = trace == "sound" || trace == "sound+" || trace == "1" || trace == "all";  // sound+: with the SettingsVoice commands
    // The IOP has started (power-on, or the reboot the game asks for with its IOPRP image): the runtime's servers are new, ours go in
    // again, and the engine starts over like the module the game is about to load.
    sif::on_iop_start([] {
        if (g_attached) attach(true);
    });
    // The game loads LIBSD.IRX and then PS2SOUND.IRX. Neither is loaded while the engine has the sound. The chip's batches start here,
    // where the game's driver would have started them with its first register write.
    sif::set_module_filter([](const std::string &path) {
        if (!g_attached) return false;
        const std::string name = upper_name(path);
        if (name != "LIBSD.IRX" && name != "PS2SOUND.IRX") return false;
        ++g_counts.modules;
        iop::spu2::start_ticks();
        return true;
    });
    os::at_exit(report);
}

bool start(const std::string &) {
    install();
    g_wanted = true;
    attach(true);
    std::fprintf(stderr, "[sd2snd] native sound engine on: LIBSD.IRX and PS2SOUND.IRX are not loaded, RPC servers 0x34567, 0x12346 and 0x23456 are native\n");
    return true;
}

// ---- save states ----

void state_save(std::vector<std::uint8_t> &out) {
    if (!g_attached || !g_driver) return;  // the game's own driver has the sound: it is in the machine's state, nothing to add
    sd2snd::Archive a(out, true);
    std::uint32_t version = kStateVersion;
    a.pod(version);
    a.pod(g_movie_base);
    a.pod(g_batch_at);
    g_driver->state(a);
}

void state_load(const std::uint8_t *data, std::size_t size) {
    if (size) {
        // saved with the native engine: it goes on, also in a run that was started with the game's own driver
        install();
        std::vector<std::uint8_t> bytes(data, data + size);
        sd2snd::Archive a(bytes, false);
        std::uint32_t version = 0, movie_base = 0;
        a.pod(version);
        a.pod(movie_base);
        attach(true);
        g_movie_base = movie_base;
        g_batch_at = iop::kernel::now();
        if (version == 2) a.pod(g_batch_at);
        if (version < 1 || version > kStateVersion || !g_driver->state(a)) {
            g_movie_base = 0;
            std::fprintf(stderr, "[sd2snd] the state's sound section is not one this build reads (version %u): the engine starts empty, sounds come back as the game loads them again\n", version);
        } else {
            std::fprintf(stderr, "[sd2snd] the state was saved with the native sound engine: it goes on%s\n", g_wanted ? "" : " (PS2_NATIVE has it off for a start from power-on)");
        }
        iop::spu2::start_ticks();
        return;
    }
    // No section. A state whose three servers belong to an IOP module was saved with the game's own driver, which goes on (its code,
    // its threads and the chip are all in the state). Otherwise the driver was not loaded yet when it was saved.
    if (sif::server_kind(sd2snd::kServerNormal) == 2) {
        if (g_attached) {
            detach();
            std::fprintf(stderr, "[sd2snd] the state was saved with the game's own sound driver: that driver goes on, the native engine is off until the IOP starts again\n");
        }
        return;
    }
    if (g_wanted) attach(true);
}

// run-ahead: the engine as it was when the prediction started
std::vector<std::uint8_t> g_checkpoint;
std::shared_ptr<std::vector<std::uint8_t>> g_checkpoint_memory;
std::uint32_t g_checkpoint_movie_base = 0;
std::uint64_t g_checkpoint_batch_at = 0;
bool g_checkpoint_held = false;

void state_checkpoint(bool save) {
    if (save) {
        g_checkpoint.clear();
        g_checkpoint_held = g_attached && g_driver;
        if (!g_checkpoint_held) return;
        sd2snd::Archive a(g_checkpoint, true);
        a.memory = &g_checkpoint_memory;
        g_driver->state(a);
        g_checkpoint_movie_base = g_movie_base;
        g_checkpoint_batch_at = g_batch_at;
    } else if (g_checkpoint_held && g_driver) {
        sd2snd::Archive a(g_checkpoint, false);
        a.memory = &g_checkpoint_memory;
        g_driver->state(a);
        g_movie_base = g_checkpoint_movie_base;
        g_batch_at = g_checkpoint_batch_at;
    }
}

// The EE code that sends the commands (the normal call at 0x001F1180, the batch flush at 0x001F23F0) and the film player's sound calls
// (0x001C6830..0x001C6EFC): the driver's arguments and replies are what this build of the game expects.
constexpr native::Check kChecks[] = {
    {0x001F1180u, 0x00001480u, 0x81D9474AA2A6271Cull},
    {0x001C6830u, 0x000006D0u, 0xE88D1B926ADD478Eull},
};

constexpr native::Group kGroup = {"sound", "Splashdown: Rides Gone Wild, SLUS-20686", true, kChecks, std::size(kChecks), nullptr, 0, start};
const native::Register g_register(kGroup);

constexpr native::StateHooks kState = {"sd2snd", state_save, state_load, state_checkpoint};
struct RegisterState {
    RegisterState() { native::add_state(kState); }
} g_register_state;

}
