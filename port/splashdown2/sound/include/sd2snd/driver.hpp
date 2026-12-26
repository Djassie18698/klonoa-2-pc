// The native stand-in for MODULES/PS2SOUND.IRX ("sound_driver", Rainbow Studios) of Splashdown: Rides Gone Wild.
// It takes the same RPC calls on the same three servers, with the same argument layouts and the same replies, and plays through
// a Mixer instead of the SPU2. Each handler is a port of the function of the same name in evidence/PS2SOUND_decompiled.c and
// keeps its integer arithmetic; the field comments give the offsets in the IRX's structs.
//
// No dependency on the PS2 runtime: disc data and guest memory come through iface.hpp.
#pragma once

#include "sd2snd/iface.hpp"
#include "sd2snd/mixer.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

namespace sd2snd {

enum : std::uint32_t { kServerBatch1 = 0x12346, kServerBatch2 = 0x23456, kServerNormal = 0x34567 };

enum Command : std::uint32_t {
    kInit = 1, kSetMasterReverb = 2, kSetMasterVolume = 3, kLoadSound = 4, kLoadSoundCD = 5, kLoadStream = 6, kLoadStreamCD = 7,
    kPlaySound = 8, kStopVoice = 9, kPauseVoice = 10, kStopAllVoices = 11, kFadeOutAllVoices = 12, kReverbSound = 14,
    kGetSoundDuration = 15, kGetSoundPitch = 16, kPanVoice = 17, kPitchVoice = 18, kVolumeVoice = 19, kReverbVoice = 20,
    kSettingsVoice = 21, kVolumeGroup = 22, kPauseGroup = 23, kStopGroup = 24, kReverbGroup = 25, kInitMovieSound = 26,
    kGetMovieSoundBuffer = 27, kStartMovieSound = 28, kPauseMovieSound = 29, kStopMovieSound = 30, kGetMovieStatus = 31,
    kBatch1 = 32, kBatch2 = 33, kClearMemory = 35, kShowMemoryUsed = 36, kIsPlaying = 37, kAreBatchesWaiting = 38,
};

constexpr std::uint32_t kUnknownCommand = 0xFFFFFF98u;  // -104, what the driver answers to a number it does not know
constexpr std::size_t kBatchBytes = 8 + 64 * 268;        // u32 count, u32 sequence, 64 x { u32 command; u8 args[264]; }

struct Timing {
    // The driver's main loop: one pass, then DelayThread(1000). Measured on the emulated IOP: 1.10 ms a pass (97 % of 102950).
    std::uint32_t service_us = 1104;
    // From LoadStreamCD to the key on of the stream's voice (the stream thread reads the first sectors and uploads them first).
    // Measured on the emulated IOP: stereo .VIG 65 ms, mono .VAG 16 ms, a mono .VAG under 0x6000 bytes 10 ms.
    std::uint32_t preload_stereo_us = 65000, preload_mono_us = 16000, preload_short_us = 10000;
};

class Driver {
public:
    Driver(DiscReader &disc, Host &host);
    ~Driver();

    // One RPC call as the EE made it: server id, function number, the bytes sent. Fills the 32 bytes the EE asked back
    // (word 0 is the result, the rest is zero) and returns word 0. Batches (functions 32/33) are executed at the next pass of
    // the driver's loop, as on the console; normal calls at once.
    std::uint32_t rpc(std::uint32_t server, std::uint32_t function, const void *send, std::size_t send_size, std::uint32_t reply[8]);

    // Emulated time moves: `frames` samples at 48000 Hz are mixed into `sink`, with the driver's loop passes in between.
    void run(std::size_t frames, AudioSink &sink);

    // Save states: everything the engine holds, written to or read from `a`. Sound data is not in it: a loaded sound is named by where
    // it came from on the disc and read again when the state is loaded (kept as it is when the engine already holds that sound).
    // False when loading and the bytes are not a state of this version; the engine is then as after its constructor.
    bool state(Archive &a);
    bool initialised() const { return init_done_; }

    // -- for tools that follow a recorded run (tools/replay.cpp) --
    void exec(std::uint32_t command, const std::uint32_t *args);  // one command (16 argument words), without the RPC wrapping
    std::uint32_t result() const { return return_; }
    void set_manual_service(bool manual) { manual_service_ = manual; }  // passes only when service() is called
    void service();                                                     // one pass of both of the driver's threads
    // The log says when the recorded driver's stream thread started each stream: streams then start only through
    // force_stream_start(), not after the modelled preload time.
    std::function<void(std::int32_t handle)> on_voice_stop;  // for tools: the driver freed this voice (PrivateStopVoice)
    void set_recorded_stream_starts(bool on) { recorded_starts_ = on; }
    void force_stream_start(unsigned slot);
    Timing timing;
    Mixer &mixer() { return mixer_; }
    struct Stats {
        std::uint64_t commands[40] = {}, unknown = 0, sounds_loaded = 0, bytes_loaded = 0, voices_started = 0, streams_started = 0,
                      streams_ended = 0, voices_ended = 0, passes = 0, load_failures = 0;
    } stats;

private:
    struct Sound;
    struct Stream;
    struct Voice;

    std::uint32_t normal(std::uint32_t fn, const std::uint32_t *w);
    void batched(std::uint32_t cmd, const std::uint32_t *w);
    void process_batch(const std::vector<std::uint8_t> &batch);
    void service_voices(std::int16_t elapsed);
    void service_streams();

    Voice *voice(std::int32_t handle);
    Voice *voice(unsigned core, unsigned number);
    int group_of(const Voice &v) const;
    std::uint32_t scaled(std::int32_t percent, int group) const;
    static void ramp_volume(Voice &v, std::int16_t step, int left, int right, int mode);
    void write_volumes(unsigned core, unsigned number, const Voice &v);
    void write_pitch(unsigned core, unsigned number, std::uint16_t pitch);
    void set_reverb_bit(unsigned core, unsigned number, bool on);
    void init_voice(unsigned core, unsigned number);
    void init_stream(Stream &s, unsigned slot, bool stop_requested);
    void init_sound_for_playing(Voice &v, Sound &s, unsigned core, unsigned number, std::int32_t left, std::int32_t right, std::uint32_t pitch);
    void init_stream_for_playing(Stream &s, unsigned core, unsigned number);
    void private_stop_voice(std::int32_t handle);
    void release_stream(Voice &v);
    void end_stream_voice(Voice &v, unsigned core, unsigned number);
    void play_stream(Stream &s);
    void stop_stream(Stream &s);
    bool preload(Stream &s);
    void notify(std::uint32_t address, std::uint32_t value);
    std::function<bool(std::uint8_t *)> movie_pull();
    void clear();

    // the commands, by the IRX's names
    std::uint32_t Init(const std::uint32_t *w);
    void SetMasterReverb(const std::uint32_t *w);
    void SetMasterVolume(const std::uint32_t *w);
    std::uint32_t LoadSoundCD(const std::uint32_t *w);
    std::int32_t LoadCDFile(unsigned id, std::uint32_t lsn, std::uint32_t sectors, std::uint32_t bytes, std::uint8_t group, std::uint8_t loop);
    void LoadStreamCD(const std::uint32_t *w);
    void PlaySound(const std::uint32_t *w);
    void StopVoice(const std::uint32_t *w);
    void PauseVoice(const std::uint32_t *w);
    void StopAllVoices();
    void FadeOutAllVoices();
    void ReverbSound(const std::uint32_t *w);
    void PanVoice(const std::uint32_t *w);
    void PitchVoice(std::uint32_t *w);
    void VolumeVoice(const std::uint32_t *w);
    void ReverbVoice(const std::uint32_t *w);
    void SettingsVoice(std::uint32_t *w);
    void VolumeGroup(const std::uint32_t *w);
    void PauseGroup(const std::uint32_t *w);
    void StopGroup(const std::uint32_t *w);
    void ReverbGroup(const std::uint32_t *w);
    std::uint32_t IsPlaying(const std::uint32_t *w);
    std::uint32_t ClearMemory(const std::uint32_t *w);

    DiscReader &disc_;
    Host &host_;
    Mixer mixer_;

    std::unique_ptr<Sound[]> sounds_;      // gSounds[200]
    std::vector<Stream> streams_;          // gStreams[gMaxStreams]
    std::unique_ptr<Voice[]> voices_;      // gVoices[2][24]
    std::int32_t group_volume_[25];        // gGroupVolume
    std::uint8_t group_pause_[25] = {}, group_reverb_[25] = {};
    std::uint32_t next_vag_address_ = 0;   // gNextVagAddress (only kept for the "out of sound memory" refusal and ShowMemoryUsed)
    std::uint32_t return_ = 0;             // gReturn
    std::int16_t reverb_ = 0;              // gReverb
    std::int32_t volume_ = 0x3FFF;         // gVolume
    std::uint32_t reverbed_[2] = {0xFFFFFF, 0xFFFFFF};  // gReverbedVoicesCore0/1
    bool init_done_ = false;

    std::deque<std::vector<std::uint8_t>> batches_[2];  // sent, not yet executed (gBatchWaiting1/2 and the SIF queue behind them)

    // film sound
    std::uint32_t movie_buffer_ = 0, movie_position_ = 0, movie_stop_address_ = 0;
    bool movie_started_ = false, movie_paused_ = false;

    // time
    bool manual_service_ = false, recorded_starts_ = false;
    std::uint64_t frames_ = 0, next_service_frame_ = 0, service_us_due_ = 0, now_us_ = 0, previous_us_ = 0;
    std::uint64_t stream_thread_free_at_us_ = 0;  // the stream thread is inside a preload until then
    int preloading_ = -1;
};

}
