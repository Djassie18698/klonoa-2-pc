#pragma once

#include "backend.hpp"
#include "gs.hpp"

#include <cstdint>
#include <vector>

// The draw stream of a few frames, written to a file and replayed without the game (tests/gsreplay).
// PS2_GS_CAPTURE=<file>,<frame>[,<count>] writes what reaches the drawing side from the vertical blank that begins <frame> for
// <count> frames (default 1): the renderer's state at that blank (registers, the 4 MB of graphics memory), then every GIF transfer,
// reset, vertical blank and download in order. At the end the graphics memory is written to <file>.vram. Works with every renderer.
namespace ps2::gs::capture {

inline constexpr char kMagic[8] = {'G', 'S', 'C', 'A', 'P', '0', '1', 0};
enum Type : std::uint32_t { kState = 1, kTransfer, kEndPacket, kGifReset, kReset, kVsync, kRead, kEnd };
struct Record {
    std::uint32_t type, arg0, arg1, bytes;  // then `bytes` bytes, padded to a multiple of 8
};
struct Start {  // the payload of kState, followed by kMemorySize bytes
    State state;
    Extras extras;
    PathState paths[4];
    PrivRegs regs;
    std::uint64_t frame;
};

extern bool g_on;    // a capture is being written
extern bool g_armed; // PS2_GS_CAPTURE is set and its frames are not over
inline bool on() { return g_on; }
void arm();  // reads PS2_GS_CAPTURE once
void frame(std::uint64_t frame);  // at each vertical blank, on the drawing side
void transfer(int path, const std::uint8_t *data, std::uint32_t qwc);
void end_packet(int path, std::uint32_t address);
void gif_reset();
void reset(bool power);
void read(const std::uint8_t *data, std::uint32_t qwords);

// Replay, one thread and no game: the renderer PS2_GS names (an offered one, else the classic one).
void replay_load(const Start &start, const std::uint8_t *memory);
void replay_reset(bool power);
void replay_vsync(const PrivRegs &regs);
void replay_fetch();  // what was drawn so far into memory()
bool replay_picture(const PrivRegs &regs, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
void replay_read(std::uint8_t *data, std::uint32_t qwords);

}
