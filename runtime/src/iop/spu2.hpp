#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace ps2::state {
class Stream;
}

namespace ps2::iop::spu2 {

void state(ps2::state::Stream &s);

void reset();
// The IOP queue that held the next sound tick was emptied (an IOP reset): the next register access schedules a new one.
void restart_ticks();
std::uint16_t *ram();
std::uint32_t read(std::uint32_t a, unsigned size);
void write(std::uint32_t a, std::uint32_t v, unsigned size);
void dma(int core, std::uint32_t madr, std::uint32_t words, bool to_spu, int channel);
void dma_stop(int core);
bool first_stream_runs();  // the first auto-DMA block since the sound chip's reset is still going in (see dma())
void dump_audio(const char *path);
void dump_voices();
// The sound lines of the F9 problem report: voices started, sound data loaded, the stream, volumes, loudness, and a
// one-line reading. Safe to call from any thread; it only reads counters the emulation thread keeps (not part of a save state).
std::string summary();
void set_sink(std::function<void(const std::int16_t *samples, std::size_t frames)> sink);
// A native sound engine in the chip's place (a game's port, port/<game>): while a source is set, every batch of sound (`frames` stereo
// frames at 48000 Hz, once per batch of emulated time) comes from it instead of from the two cores' mix, and goes the chip's way: the
// sink, PS2_DUMP_AUDIO, PS2_AUDIO_DUMP. The chip's own tick goes on as before. An empty function gives the output back to the chip.
// Not called for predicted frames (run-ahead).
void set_source(std::function<void(std::int16_t *samples, std::size_t frames)> source);
// Batches are only made once something has touched the chip. A source that needs them without that (no driver ever writes a register)
// starts them here, at the moment the game's own driver would have; no effect when they run already.
void start_ticks();

}
