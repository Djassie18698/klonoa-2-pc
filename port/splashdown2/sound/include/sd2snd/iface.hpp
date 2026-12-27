// The three things the sound engine needs from whoever hosts it. Offline (tools/replay.cpp) they are an ISO file, a WAV file and
// a recorded film-sound dump; in the game's runtime they are the runtime's disc reader, its sound sink and guest memory.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace sd2snd {

// The engine's state as a flat run of bytes (Driver::state, Mixer::state): written when saving, read back in the same order when
// loading. Reading past the end gives zeros and makes ok() false.
class Archive {
public:
    Archive(std::vector<std::uint8_t> &bytes, bool saving) : bytes_(bytes), saving_(saving) {}
    bool saving() const { return saving_; }
    bool loading() const { return !saving_; }
    bool ok() const { return ok_; }
    void fail() { ok_ = false; }
    void raw(void *data, std::size_t size) {
        if (saving_) {
            const auto *p = static_cast<const std::uint8_t *>(data);
            bytes_.insert(bytes_.end(), p, p + size);
        } else if (bytes_.size() - at_ < size) {
            std::memset(data, 0, size);
            at_ = bytes_.size();
            ok_ = false;
        } else {
            std::memcpy(data, bytes_.data() + at_, size);
            at_ += size;
        }
    }
    template <typename T>
    void pod(T &value) { raw(&value, sizeof value); }

    std::uint32_t version = 0;  // of the state's layout, set by Driver::state
    // For a state that only this process reads, soon (run-ahead): the sound memory is kept here as it is instead of being copied into the bytes.
    std::shared_ptr<std::vector<std::uint8_t>> *memory = nullptr;

private:
    std::vector<std::uint8_t> &bytes_;
    std::size_t at_ = 0;
    bool saving_, ok_ = true;
};

// Disc data by sector number, as the driver's commands give it (LoadSoundCD / LoadStreamCD carry absolute LSNs of files inside
// AUDIO/AUDIO.RES; the driver itself called sceCdRead with them). 2048 bytes a sector.
struct DiscReader {
    virtual ~DiscReader() = default;
    virtual bool read(std::uint32_t lsn, std::uint32_t sectors, std::uint8_t *out) = 0;
};

// Mixed sound: 48000 Hz, 16 bit, interleaved left/right.
struct AudioSink {
    virtual ~AudioSink() = default;
    virtual void push(const std::int16_t *frames, std::size_t count) = 0;
};

// Guest memory the driver touched besides its RPC buffers.
struct Host {
    virtual ~Host() = default;
    // PlayStream reported "the stream has started" by writing 1 (or 99: could not be read) into a word of EE memory (sceSifSetDma).
    virtual void write_ee32(std::uint32_t /*address*/, std::uint32_t /*value*/) {}
    // GetMovieSoundBuffer: the IOP address of stream slot `slot`'s 0x6000 byte buffer, which the EE's film player fills with
    // sceSifSetDma. The host owns that memory (it must be real IOP RAM in the runtime).
    virtual std::uint32_t movie_buffer(std::uint32_t /*slot*/) { return 0; }
    // 1024 bytes of that buffer (512 bytes left then 512 bytes right, 256 frames) as the chip's block transfer took them.
    virtual bool read_iop(std::uint32_t /*address*/, std::uint8_t * /*out*/, std::uint32_t /*bytes*/) { return false; }
    // A command given with Driver::submit was executed: `reply` is its answer, which the EE has at `at_us` of the driver's time.
    virtual void answered(std::uint32_t /*ret*/, std::uint32_t /*ret_size*/, const std::uint32_t * /*reply*/, std::uint64_t /*at_us*/) {}
    // The driver's printf lines (IOP console).
    virtual void print(const char * /*text*/) {}
};

}
