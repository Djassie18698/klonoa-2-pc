#pragma once

// A small MPEG-2 video decoder (ISO/IEC 13818-2, main profile as films use it): I, P and B pictures coded as whole frames, 4:2:0, with frame
// or field prediction and frame or field transform. It takes one picture's bytes at a time and gives the pictures in the order they are
// shown. The code tables and the 8 x 8 transform are the ones of the emulated decoder chip (runtime/src/ipu), so both make the same
// pixels. Not in it, because no film here has them: pictures coded as single fields, dual prime prediction, MPEG-1.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sd2film {

struct Picture {
    std::vector<std::uint8_t> y, cb, cr;  // whole macroblocks: width x height, half of both for the colours
};

class Mpeg2 {
public:
    void reset();  // as new: no size, no pictures

    // Where the picture that starts at `data` ends: the offset of the first start code after its slices. 0: not all of it is there yet.
    // `from` is a scratch value for the caller to keep between calls that only add bytes (0 for a new picture).
    static std::size_t picture_end(const std::uint8_t *data, std::size_t size, std::size_t &from);

    enum class Result { shown, none, end };
    // One piece as picture_end cuts it (headers, then one picture's slices), or the last one of a film. shown: picture() is the next picture
    // to show. none: nothing to show yet. end: the sequence end code came first; the last picture may still be waiting, see flush().
    Result decode(const std::uint8_t *data, std::size_t size);
    bool flush();  // the reference picture that was still waiting to be shown, if there is one

    const Picture &picture() const { return pictures_[shown_]; }
    // What the last picture took, for the time the game's own decoder needs for it.
    struct Work {
        std::uint32_t slices = 0, coded = 0, intra = 0, skipped = 0, blocks = 0, predictions = 0, halves = 0, quarters = 0;
    };
    const Work &work() const { return work_; }
    int type() const { return type_; }  // of the last picture that was decoded: 1 I, 2 P, 3 B
    int width() const { return mb_width_ * 16; }
    int height() const { return mb_height_ * 16; }
    std::uint64_t errors() const { return errors_; }
    const std::string &error() const { return error_; }

    // The shown picture as RGBA, alpha 0x80, in the order the decoder chip writes it: 16 x 16 blocks, down each column, then the next column.
    void rgba_columns(std::uint8_t *out) const;

    // everything the decoder remembers, for save states
    void save(std::vector<std::uint8_t> &out) const;
    bool load(const std::uint8_t *data, std::size_t size);

private:
    struct Bits;
    struct Motion;

    void sequence_header(Bits &b);
    void extension(Bits &b);
    void picture_header(Bits &b);
    void start_picture();
    void slice(Bits &b, int row);
    void motion_vectors(Bits &b, int s, Motion &m);
    void predict(const Motion &m, unsigned directions, int mb_x, int mb_y);
    void block(Bits &b, int channel, bool intra, int scale, std::int16_t *out);
    void fail(const char *what);

    // sequence
    int width_ = 0, height_ = 0, mb_width_ = 0, mb_height_ = 0;
    std::uint8_t intra_matrix_[64] = {}, other_matrix_[64] = {};
    // picture
    int type_ = 0;
    Work work_;
    int f_code_[2][2] = {};
    int dc_precision_ = 0, structure_ = 3;
    bool frame_only_ = true, concealment_ = false, scale_type_ = false, vlc_one_ = false, alternate_ = false;
    bool started_ = false;
    // pictures: two references and the one being made
    Picture pictures_[3];
    int older_ = -1, newer_ = -1, current_ = 0, shown_ = 0;
    bool waiting_ = false;  // newer_ has not been shown yet
    // slice
    int dc_[3] = {};
    int pmv_[2][2][2] = {};
    std::uint64_t errors_ = 0;
    std::string error_;
};

}
