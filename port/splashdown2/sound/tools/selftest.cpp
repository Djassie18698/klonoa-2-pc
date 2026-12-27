// Checks of the engine that need no recorded run: the commands the game's code can send but which no recorded run contained
// (10, 11, 17, 18, 19, 25), the two console quirks that are kept, and the replies. Prints PASS/FAIL lines; exit code 1 on a failure.
//
//   selftest disc.iso
#include "sd2snd/driver.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace sd2snd;

namespace {

struct IsoDisc : DiscReader {
    std::FILE *file = nullptr;
    bool read(std::uint32_t lsn, std::uint32_t sectors, std::uint8_t *out) override {
        return file && _fseeki64(file, static_cast<long long>(lsn) * 2048, SEEK_SET) == 0 && std::fread(out, 2048, sectors, file) == sectors;
    }
};
struct Capture : AudioSink {
    std::vector<std::int16_t> s;
    void push(const std::int16_t *frames, std::size_t count) override { s.insert(s.end(), frames, frames + count * 2); }
    double rms(std::size_t from, std::size_t n, int ch) const {
        double sum = 0;
        for (std::size_t i = from; i < from + n && i * 2 + 1 < s.size(); ++i) sum += static_cast<double>(s[i * 2 + ch]) * s[i * 2 + ch];
        return std::sqrt(sum / n);
    }
};
struct TestHost : Host {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> writes;
    std::string last;
    void write_ee32(std::uint32_t a, std::uint32_t v) override { writes.push_back({a, v}); }
    void print(const char *text) override { last = text; }
};

int failures = 0;
void check(bool ok, const char *what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}

struct Rig {
    IsoDisc disc;
    TestHost host;
    Capture out;
    Driver driver{disc, host};
    std::uint32_t call(std::uint32_t fn, std::initializer_list<std::uint32_t> words) {
        std::uint32_t w[16] = {}, reply[8];
        std::size_t i = 0;
        for (std::uint32_t x : words) w[i++] = x;
        return driver.rpc(kServerNormal, fn, w, 64, reply);
    }
    void batch(std::initializer_list<std::initializer_list<std::uint32_t>> commands) {  // each: command number, then its words
        std::vector<std::uint8_t> b(kBatchBytes, 0);
        std::uint32_t count = 0;
        for (const auto &c : commands) {
            std::uint32_t w[67] = {};
            std::size_t i = 0;
            for (std::uint32_t x : c) w[i++] = x;
            std::memcpy(b.data() + 8 + count * 268, w, 268);
            ++count;
        }
        std::memcpy(b.data(), &count, 4);
        std::uint32_t reply[8];
        driver.rpc(sent & 1 ? kServerBatch2 : kServerBatch1, sent & 1 ? kBatch2 : kBatch1, b.data(), b.size(), reply);
        ++sent;
    }
    void ms(unsigned n) { driver.run(n * 48u, out); }
    std::size_t at() const { return out.s.size() / 2; }
    double level(unsigned last_ms, int ch) const { return out.rms(at() - last_ms * 48u, last_ms * 48u, ch); }
    unsigned sent = 0;
};

}

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: selftest disc.iso\n");
        return 2;
    }
    Rig r;
    r.disc.file = std::fopen(argv[1], "rb");
    if (!r.disc.file) {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 1;
    }
    // the calls of the recorded boot: Init, ClearMemory, a looping engine sample and a UI sound (LSNs from a recorded run)
    check(r.call(kInit, {6}) == 0x302, "Init answers 0x302");
    check(r.call(kClearMemory, {5}) == 0, "ClearMemory answers 0");
    // AUDIO\UI\next_l.vag: id 5/6, group 2, stereo marker 1 (not 'S'), no loop
    check(r.call(kLoadSoundCD, {0x00050006, 0x00010200, 0x0009F6A9, 0x0009F6B5, 0x0009F6B1, 0x0009F6BD, 9, 9, 0x4450, 0x4450}) == 0, "LoadSoundCD answers 0");
    check(r.call(kGetSoundDuration, {0x00050006, 0}) == 1385, "GetSoundDuration of next_l.vag is 1385 ms (22050 Hz, 0x4420 bytes)");
    check(r.call(kGetSoundPitch, {0x00050006, 0}) == 0x759, "GetSoundPitch of next_l.vag is 0x759");
    check(r.call(kGetSoundDuration, {0x00060000, 0}) == 0, "the right half (id 6) was not loaded: the stereo marker 1 is not 'S' (console quirk kept)");
    check(r.call(kStopAllVoices, {}) == kUnknownCommand, "command 11 as a normal call answers -104 (console quirk kept)");
    check(r.call(kAreBatchesWaiting, {}) == 0, "AreBatchesWaiting is 0 with nothing sent");

    // play it on voice 0 of core 0 (handle 0x40), full volume both sides, at its own pitch
    r.batch({{kPlaySound, 0x00050006, 0, 0x40, 0x42, 100, 100, 0, 0x759}});
    check(r.call(kAreBatchesWaiting, {}) == 1, "AreBatchesWaiting is 1 until the next loop pass");
    r.ms(100);
    check(r.call(kAreBatchesWaiting, {}) == 0, "the batch was executed");
    check(r.call(kIsPlaying, {0x00400000, 0, 0, 0, 0}) == 1, "IsPlaying sees the voice");
    const double full = r.level(50, 0);
    check(full > 300 && std::fabs(r.level(50, 0) - r.level(50, 1)) < 1, "the sound is audible, the same on both sides");

    // 19 VolumeVoice: absolute 50 % at once -> the default slew brings it to half
    r.batch({{kVolumeVoice, 0x00400000, 0, 0, 50, 50}});
    r.ms(100);
    // 17 PanVoice: left 100 %, right 0 %
    r.batch({{kPanVoice, 0x00400000, 0, 0, 100, 0, 0}});
    r.ms(150);
    check(r.level(50, 0) > 300 && r.level(50, 1) < 2, "17 PanVoice: hard left after the slew");
    // 10 PauseVoice: w8 = 1 freezes the voice (pitch 0: the chip holds one interpolated value), 0 lets it go on
    r.batch({{kPauseVoice, 0x00400000, 0, 0, 0, 0, 0, 0, 0, 1}});
    r.ms(60);
    const std::size_t frozen = r.at();
    bool flat = true;
    for (std::size_t i = frozen - 1000; i + 1 < frozen; ++i) flat &= r.out.s[i * 2] == r.out.s[i * 2 + 2];
    check(flat, "10 PauseVoice(1): the output stands still");
    r.batch({{kPauseVoice, 0x00400000, 0, 0, 0, 0, 0, 0, 0, 0}});
    r.ms(60);
    check(r.level(50, 0) > 300, "10 PauseVoice(0): it plays on");
    // 18 PitchVoice: an octave down at once; then a ramp back up over 100 ms
    r.batch({{kPitchVoice, 0x00400000, 0, 0, 0, 0, 0, 0, 0, 0x3AC}});
    r.ms(20);
    r.batch({{kPitchVoice, 0x00400000, 0, 0, 0, 0, 0, 0, 100, 0x759}});
    r.ms(200);
    check(r.call(kIsPlaying, {0x00400000, 0, 0, 0, 0}) == 1, "18 PitchVoice: still playing after a set and a ramp");
    // 19 VolumeVoice with a ramp to 0 over 50 ms: on a sound that does not loop the voice stays (console: "stop when silent" needs a loop)
    r.batch({{kVolumeVoice, 0x00400000, 0, 50, 0, 0}});
    r.ms(200);
    check(r.level(50, 0) < 2 && r.level(50, 1) < 2, "19 VolumeVoice ramp to 0: silent");
    // 9 StopVoice as a normal call
    check(r.call(kStopVoice, {0x00400000}) == 0, "StopVoice (normal) answers 0");
    check(r.call(kIsPlaying, {0x00400000, 0, 0, 0, 0}) == 0, "the voice is free");

    // 25 ReverbGroup: the group's voices are sent to the effect unit from then on
    r.batch({{kReverbGroup, 2, 0, 1}, {kPlaySound, 0x00050006, 0, 0x80, 0x82, 100, 100, 0, 0x759}});
    r.ms(20);
    check((r.driver.mixer().wet(0) & 1u) != 0, "25 ReverbGroup(2, on): a voice started in group 2 is routed to the reverb");
    r.batch({{kReverbGroup, 2, 0, 0}});
    r.ms(20);
    check((r.driver.mixer().wet(0) & 1u) == 0, "25 ReverbGroup(2, off): and taken out again while it plays");
    // 23 PauseGroup / 24 StopGroup
    r.call(kPauseGroup, {2, 0, 1});
    r.ms(30);
    const std::size_t paused = r.at();
    flat = true;
    for (std::size_t i = paused - 1000; i + 1 < paused; ++i) flat &= r.out.s[i * 2] == r.out.s[i * 2 + 2];
    check(flat, "23 PauseGroup(2, 1): the group's voice stands still");
    r.batch({{kStopGroup, 2}});
    r.ms(20);
    check(r.call(kIsPlaying, {0x00800000, 0, 0, 0, 0}) == 0, "24 StopGroup(2): the voice is stopped");
    r.call(kPauseGroup, {2, 0, 0});

    // a stream: audio\uitune03.vig (stereo, looping) in slots 3/4 on voices 23/22 of core 1; the EE is told when it starts
    r.batch({{kLoadStreamCD, 0x00030004, 0x01010001, 0x000A2871, 0, 0x000A34C0, 0, 0x00000C50, 0, 0x00627820},
             {kPlaySound, 0x00030004, 1, 0x6F, 0x6D, 100, 100, 0, 0xEB3, 0x006AC0F0, 0x006AC0E0}});
    r.ms(40);
    check(r.host.writes.empty(), "stream: not started 40 ms after LoadStreamCD (the preload takes 65 ms)");
    r.ms(60);
    check(r.host.writes.size() == 2 && r.host.writes[0] == std::make_pair(0x006AC0F0u, 1u) && r.host.writes[1] == std::make_pair(0x006AC0E0u, 1u),
          "stream: both start words written to the EE (value 1)");
    check(r.call(kGetSoundPitch, {0x00030000, 1}) == 0xEB3, "stream: GetSoundPitch is 0xEB3 (44100 Hz)");
    check(r.call(kGetSoundDuration, {0x00030000, 1}) == 128001, "stream: GetSoundDuration is 128001 ms");
    r.ms(3000);
    check(r.level(1000, 0) > 100 && r.level(1000, 1) > 100, "stream: music on both sides");
    // save states: with the music stream and a sound playing and a batch still waiting, the state goes into a second engine, and
    // both then make the same samples; the first engine also takes its own state back in place (run-ahead does that every frame)
    {
        r.batch({{kPlaySound, 0x00050006, 0, 0x80, 0x82, 100, 60, 0, 0x759}});
        r.ms(100);
        r.batch({{kSettingsVoice, 0x00800082, 0, 0, 40, 90, 0, 0, 0, 0x600}});
        std::vector<std::uint8_t> bytes;
        Archive save(bytes, true);
        check(r.driver.state(save) && !bytes.empty(), "state: saved");
        Rig other;
        other.disc.file = std::fopen(argv[1], "rb");
        Archive load(bytes, false);
        check(other.driver.state(load), "state: loaded into a new engine");
        const std::size_t from = r.out.s.size();
        r.ms(700);
        other.ms(700);
        check(other.out.s.size() == r.out.s.size() - from && std::memcmp(other.out.s.data(), r.out.s.data() + from, other.out.s.size() * 2) == 0,
              "state: the new engine makes the same 700 ms, sample for sample");
        check(other.call(kIsPlaying, {0x006F0000, 0, 0, 0, 0}) == 1 && other.call(kGetSoundDuration, {0x00050006, 0}) == 1385, "state: its voices and sounds are the driver's");
        Archive back(bytes, false);
        check(r.driver.state(back), "state: loaded back into the engine it came from");
        const std::size_t again = r.out.s.size();
        r.ms(700);
        check(std::memcmp(r.out.s.data() + again, r.out.s.data() + from, (r.out.s.size() - again) * 2) == 0, "state: and it repeats the same 700 ms");
        std::vector<std::uint8_t> small;
        std::shared_ptr<std::vector<std::uint8_t>> memory;
        Archive keep(small, true);
        keep.memory = &memory;
        check(r.driver.state(keep) && small.size() + 0x20000 < bytes.size(), "checkpoint: the sound memory is not among its bytes");
        std::printf("      (a checkpoint is %zu bytes)\n", small.size());
        const std::size_t first = r.out.s.size();
        r.ms(700);
        Archive put(small, false);
        put.memory = &memory;
        check(r.driver.state(put), "checkpoint: put back");
        const std::size_t second = r.out.s.size();
        r.ms(700);
        check(std::memcmp(r.out.s.data() + second, r.out.s.data() + first, (r.out.s.size() - second) * 2) == 0, "checkpoint: the same 700 ms again, though the stream has written to the memory");
        std::vector<std::uint8_t> cut(bytes.begin(), bytes.begin() + bytes.size() / 2);
        Archive broken(cut, false);
        Rig third;
        check(!third.driver.state(broken) && !third.driver.initialised(), "state: half a state is refused and leaves an empty engine");
        std::printf("      (a state is %zu bytes)\n", bytes.size());
        r.batch({{kStopVoice, 0x00800000}});
        r.ms(20);
    }
    check(r.call(kStopVoice, {0x006F0000}) == 0, "stream: StopVoice");
    r.ms(50);
    check(r.level(20, 0) < 1 && r.call(kIsPlaying, {0x006F0000, 0, 0, 0, 0}) == 0, "stream: stopped by the stream thread, silent");

    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
