#include "sd2film/mpeg2.hpp"

#include "ipu/idct.hpp"
#include "ipu/tables.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>

namespace sd2film {

namespace {

namespace t = ps2::ipu::tables;

constexpr unsigned kIntra = 1, kPattern = 2, kBackward = 4, kForward = 8, kQuant = 16;  // the flags in the macroblock type tables
constexpr unsigned kStuffing = 0x22, kEscapeAddress = 0x23;

constexpr std::uint8_t kDefaultIntra[64] = {
    8,  16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
};
constexpr std::uint8_t kNonLinearScale[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  10, 12, 14, 16, 18, 20, 22,
                                              24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};

struct Code {
    std::uint8_t length = 0;
    std::uint16_t value = 0;
};
struct Coefficient {
    std::uint8_t length = 0, run = 0;
    std::int16_t level = 0;
};

template <unsigned Bits>
struct Lookup {
    static constexpr unsigned kBits = Bits;
    Code entries[1u << Bits];
    template <std::size_t N>
    explicit Lookup(const t::Vlc (&table)[N]) {
        for (const t::Vlc &e : table)
            for (std::uint32_t i = 0; i < (1u << (Bits - e.length)); ++i)
                entries[(std::uint32_t{e.code} << (Bits - e.length)) | i] = {e.length, static_cast<std::uint16_t>(e.value)};
    }
};
struct CoefficientLookup {
    std::vector<Coefficient> entries = std::vector<Coefficient>(1u << 16);
    template <std::size_t N>
    explicit CoefficientLookup(const t::Dct (&table)[N]) {
        for (const t::Dct &e : table)
            for (std::uint32_t i = 0; i < (1u << (16 - e.length)); ++i)
                entries[(std::uint32_t{e.code} << (16 - e.length)) | i] = {e.length, e.run, e.level};
    }
};

struct Tables {
    Lookup<11> address{t::kMbAddressIncrement}, motion{t::kMotionCode};
    Lookup<6> type_i{t::kMbTypeI}, type_p{t::kMbTypeP}, type_b{t::kMbTypeB};
    Lookup<9> luma{t::kDcSizeLuma}, pattern{t::kCodedBlockPattern};
    Lookup<10> chroma{t::kDcSizeChroma};
    CoefficientLookup zero{t::kDctTable0}, one{t::kDctTable1};
};
const Tables &tables() {
    static const Tables tables;
    return tables;
}

struct BadStream {
    const char *what;
};

bool slice_code(std::uint8_t c) { return c >= 0x01 && c <= 0xAF; }

// The next 00 00 01 xx at or after `at` with its fourth byte there; `size` when there is none.
std::size_t next_code(const std::uint8_t *d, std::size_t size, std::size_t at) {
    while (at + 3 < size) {
        const auto *one = static_cast<const std::uint8_t *>(std::memchr(d + at + 2, 1, size - 1 - (at + 2)));
        if (!one) return size;
        const std::size_t p = static_cast<std::size_t>(one - d);
        if (!d[p - 1] && !d[p - 2]) return p - 2;
        at = p - 1;
    }
    return size;
}

}

// The bits of one slice or header. Reads past the end give zeros; no code is all zeros, so a damaged slice ends by itself.
struct Mpeg2::Bits {
    const std::uint8_t *data;
    std::size_t size, at = 0;  // `at` in bits
    std::uint64_t window() const {  // at least 57 bits, the next one on top
        const std::size_t byte = at >> 3;
        std::uint64_t v = 0;
        if (byte + 8 <= size) [[likely]] {
            std::memcpy(&v, data + byte, 8);
            v = __builtin_bswap64(v);
        } else {
            for (std::size_t i = 0; i < 8; ++i) v = (v << 8) | (byte + i < size ? data[byte + i] : 0u);
        }
        return v << (at & 7u);
    }
    std::uint32_t peek(unsigned n) const { return static_cast<std::uint32_t>(window() >> (64 - n)); }
    std::uint32_t get(unsigned n) {
        const std::uint32_t v = peek(n);
        at += n;
        return v;
    }
    bool flag() { return get(1) != 0; }
    template <unsigned N>
    std::uint16_t code(const Lookup<N> &l) {
        const Code &e = l.entries[peek(N)];
        if (!e.length) throw BadStream{"a code that does not exist"};
        at += e.length;
        return e.value;
    }
};

struct Mpeg2::Motion {
    bool field = false;       // two vectors of 16 x 8, one for each field, instead of one of 16 x 16
    int vector[2][2][2] = {};  // [first, second][forward, backward][x, y], y in lines of what it points into
    int select[2][2] = {};     // the reference field of a field vector
};

void Mpeg2::reset() { *this = Mpeg2{}; }

void Mpeg2::fail(const char *what) {
    if (!errors_++) error_ = what;
}

std::size_t Mpeg2::picture_end(const std::uint8_t *data, std::size_t size, std::size_t &from) {
    // `from` is 0 until the first slice was seen, then where to look on
    std::size_t at = from & ~(std::size_t{1} << 63);
    bool slices = from >> 63;
    for (;;) {
        const std::size_t p = next_code(data, size, at);
        if (p == size) {
            from = std::max(at, size > 3 ? size - 3 : 0) | (std::size_t{slices} << 63);
            return 0;
        }
        const std::uint8_t c = data[p + 3];
        if (slice_code(c)) slices = true;
        else if (slices) return p;
        else if (c == 0xB7) return p + 4;
        at = p + 3;
    }
}

Mpeg2::Result Mpeg2::decode(const std::uint8_t *data, std::size_t size) {
    started_ = false;
    work_ = {};
    bool usable = false;
    std::size_t p = next_code(data, size, 0);
    while (p < size) {
        const std::size_t next = next_code(data, size, p + 3);
        const std::uint8_t c = data[p + 3];
        Bits b{data + p + 4, next - p - 4};
        try {
            if (c == 0xB7) return Result::end;
            if (c == 0xB3) sequence_header(b);
            else if (c == 0xB5) extension(b);
            else if (c == 0x00) {
                picture_header(b);
                usable = true;
            } else if (slice_code(c) && usable && mb_width_) {
                if (!started_) start_picture();
                if (started_) slice(b, c - 1);
                else usable = false;
            }
        } catch (const BadStream &e) {
            fail(e.what);
        }
        p = next;
    }
    if (!started_) return Result::none;
    if (type_ == 3) {
        shown_ = current_;
        return Result::shown;
    }
    // a reference picture: the one before it is shown now, this one when the next comes
    const bool show = waiting_;
    shown_ = newer_;
    older_ = newer_;
    newer_ = current_;
    waiting_ = true;
    return show ? Result::shown : Result::none;
}

bool Mpeg2::flush() {
    if (!waiting_) return false;
    waiting_ = false;
    shown_ = newer_;
    return true;
}

void Mpeg2::sequence_header(Bits &b) {
    const int width = static_cast<int>(b.get(12)), height = static_cast<int>(b.get(12));
    b.get(8);           // aspect, rate
    b.get(18), b.get(1);
    b.get(10), b.get(1);
    if (b.flag()) for (int k = 0; k < 64; ++k) intra_matrix_[t::kZigzag[k]] = static_cast<std::uint8_t>(b.get(8));
    else std::memcpy(intra_matrix_, kDefaultIntra, 64);
    if (b.flag()) for (int k = 0; k < 64; ++k) other_matrix_[t::kZigzag[k]] = static_cast<std::uint8_t>(b.get(8));
    else std::memset(other_matrix_, 16, 64);
    if (width == width_ && height == height_) return;
    if (width < 16 || height < 16 || width > 1920 || height > 1088) throw BadStream{"a picture size out of range"};
    width_ = width;
    height_ = height;
    mb_width_ = (width + 15) / 16;
    mb_height_ = (height + 15) / 16;
    for (Picture &p : pictures_) {
        const std::size_t n = static_cast<std::size_t>(mb_width_) * static_cast<std::size_t>(mb_height_);
        p.y.assign(n * 256, 16);
        p.cb.assign(n * 64, 128);
        p.cr.assign(n * 64, 128);
    }
    older_ = newer_ = -1;
    waiting_ = false;
}

void Mpeg2::extension(Bits &b) {
    switch (b.get(4)) {
    case 1:  // sequence
        b.get(8);
        b.get(1);  // progressive
        if (b.get(2) != 1) throw BadStream{"not 4:2:0"};
        break;
    case 3: {  // matrices
        std::uint8_t *both[2] = {intra_matrix_, other_matrix_};
        for (std::uint8_t *m : both)
            if (b.flag()) for (int k = 0; k < 64; ++k) m[t::kZigzag[k]] = static_cast<std::uint8_t>(b.get(8));
        break;
    }
    case 8:  // picture coding
        for (auto &s : f_code_)
            for (int &f : s) f = static_cast<int>(b.get(4));
        dc_precision_ = static_cast<int>(b.get(2));
        structure_ = static_cast<int>(b.get(2));
        b.get(1);  // top field first
        frame_only_ = b.flag();
        concealment_ = b.flag();
        scale_type_ = b.flag();
        vlc_one_ = b.flag();
        alternate_ = b.flag();
        break;
    default: break;
    }
}

void Mpeg2::picture_header(Bits &b) {
    b.get(10);
    type_ = static_cast<int>(b.get(3));
}

void Mpeg2::start_picture() {
    if (structure_ != 3) throw BadStream{"a picture coded as single fields"};
    if (type_ < 1 || type_ > 3) throw BadStream{"a picture type that does not exist"};
    if (type_ == 2 && newer_ < 0) throw BadStream{"a P picture without a reference"};
    if (type_ == 3 && older_ < 0) throw BadStream{"a B picture without two references"};
    current_ = 0;
    while (current_ == newer_ || (type_ == 3 ? current_ == older_ : false)) ++current_;
    // an I or P picture goes where the older reference or the last B picture was; the older reference is not needed for it
    started_ = true;
}

void Mpeg2::motion_vectors(Bits &b, int s, Motion &m) {
    const auto component = [&](int r, int axis, int shift) {
        const int size = f_code_[s][axis] - 1;
        if (size < 0 || size > 8) throw BadStream{"a vector range out of range"};
        const int code = static_cast<std::int16_t>(b.code(tables().motion));
        int delta = code;
        if (size && code) {
            delta = ((std::abs(code) - 1) << size) + static_cast<int>(b.get(static_cast<unsigned>(size))) + 1;
            if (code < 0) delta = -delta;
        }
        const int limit = 16 << size;
        int v = (pmv_[r][s][axis] >> shift) + delta;
        if (v < -limit) v += 2 * limit;
        else if (v >= limit) v -= 2 * limit;
        pmv_[r][s][axis] = v * (1 << shift);
        return v;
    };
    if (!m.field) {
        m.vector[0][s][0] = component(0, 0, 0);
        m.vector[0][s][1] = component(0, 1, 0);
        std::memcpy(pmv_[1][s], pmv_[0][s], sizeof pmv_[0][s]);
        return;
    }
    for (int r = 0; r < 2; ++r) {
        m.select[r][s] = static_cast<int>(b.get(1));
        m.vector[r][s][0] = component(r, 0, 0);
        m.vector[r][s][1] = component(r, 1, 1);
    }
}

namespace {

// w x h samples at (x, y) half samples of `src`, whose rows are `stride` apart; written, or averaged into what is there.
void copy_block(const std::uint8_t *src, std::ptrdiff_t stride, int width, int height, int x, int y, std::uint8_t *dst, std::ptrdiff_t dst_stride, int w, int h, bool average) {
    int px = x >> 1, py = y >> 1;
    const int hx = x & 1, hy = y & 1;
    std::uint8_t edge[17 * 17];
    if (px < 0 || py < 0 || px + w + hx > width || py + h + hy > height) [[unlikely]] {  // not in a correct film: the edge goes on
        for (int j = 0; j < h + hy; ++j)
            for (int i = 0; i < w + hx; ++i) edge[j * 17 + i] = src[std::clamp(py + j, 0, height - 1) * stride + std::clamp(px + i, 0, width - 1)];
        src = edge;
        stride = 17;
        px = py = 0;
    }
    const std::uint8_t *s = src + py * stride + px;
    const std::ptrdiff_t down = hy ? stride : 0;
    for (int j = 0; j < h; ++j, s += stride, dst += dst_stride) {
        std::uint8_t row[16];
        // Sony's libmpeg, which the game's own player uses, loses its rounding constant after the first row when it averages such a block
        // of luma into the forward prediction: 1 instead of 2 from then on. The standard says 2 (at most one step of 255 brighter). As the
        // game shows it, so that both players' pictures can be compared bit for bit.
        const int round = average && w == 16 && j ? 1 : 2;
        if (hx && hy) for (int i = 0; i < w; ++i) row[i] = static_cast<std::uint8_t>((s[i] + s[i + 1] + s[i + down] + s[i + down + 1] + round) >> 2);
        else if (hx) for (int i = 0; i < w; ++i) row[i] = static_cast<std::uint8_t>((s[i] + s[i + 1] + 1) >> 1);
        else if (hy) for (int i = 0; i < w; ++i) row[i] = static_cast<std::uint8_t>((s[i] + s[i + down] + 1) >> 1);
        else std::memcpy(row, s, static_cast<std::size_t>(w));
        if (average) for (int i = 0; i < w; ++i) dst[i] = static_cast<std::uint8_t>((dst[i] + row[i] + 1) >> 1);
        else std::memcpy(dst, row, static_cast<std::size_t>(w));
    }
}

}

void Mpeg2::predict(const Motion &m, unsigned directions, int mb_x, int mb_y) {
    Picture &to = pictures_[current_];
    const int w = mb_width_ * 16, h = mb_height_ * 16;
    bool average = false;
    for (int s = 0; s < 2; ++s) {
        if (!(directions & (s ? kBackward : kForward))) continue;
        const Picture &from = pictures_[s || type_ != 3 ? newer_ : older_];
        for (int r = 0; r < (m.field ? 2 : 1); ++r) {
            const int lines = m.field ? 2 : 1, select = m.field ? m.select[r][s] : 0;
            const int vx = m.vector[r][s][0], vy = m.vector[r][s][1];
            ++work_.predictions;
            work_.halves += (vx | vy) & 1;
            work_.quarters += vx & vy & 1;
            const std::ptrdiff_t stride = w * lines, half = w / 2 * lines;
            const int bw = 16, bh = 16 / lines;
            copy_block(from.y.data() + select * w, stride, w, h / lines, mb_x * 32 + vx, mb_y * 16 / lines * 2 + vy, to.y.data() + (mb_y * 16 + r) * w + mb_x * 16, stride, bw, bh, average);
            const int cx = mb_x * 16 + vx / 2, cy = mb_y * 8 / lines * 2 + vy / 2;
            for (const auto plane : {&Picture::cb, &Picture::cr})
                copy_block((from.*plane).data() + select * (w / 2), half, w / 2, h / 2 / lines, cx, cy, (to.*plane).data() + (mb_y * 8 + r) * (w / 2) + mb_x * 8, half, bw / 2, bh / 2, average);
        }
        average = true;
    }
}

void Mpeg2::block(Bits &b, int channel, bool intra, int scale, std::int16_t *out) {
    const std::uint8_t *scan = alternate_ ? t::kAlternate : t::kZigzag;
    const std::uint8_t *weights = intra ? intra_matrix_ : other_matrix_;
    const bool one = intra && vlc_one_;
    const Coefficient *table = (one ? tables().one : tables().zero).entries.data();
    alignas(32) int f[64] = {};
    int sum = 0, index = 0;
    const auto put = [&](int v) {
        if (index >= 64) throw BadStream{"more than 64 coefficients"};
        const int r = scan[index++];
        if (!v) return;
        const int x = std::clamp(intra ? (v * weights[r] * scale * 2) / 32 : ((2 * v + (v > 0 ? 1 : -1)) * weights[r] * scale) / 32, -2048, 2047);
        f[r] = x;
        sum += x;
    };
    if (intra) {
        const unsigned size = channel ? b.code(tables().chroma) : b.code(tables().luma);
        if (size) {
            const int v = static_cast<int>(b.get(size));
            dc_[channel] += v < (1 << (size - 1)) ? v + 1 - (1 << size) : v;
        }
        f[0] = std::clamp(dc_[channel] * (8 >> dc_precision_), -2048, 2047);
        sum = f[0];
        index = 1;
    } else if (b.peek(1)) {
        put(b.get(2) & 1 ? -1 : 1);
    }
    for (;;) {
        const std::uint64_t w = b.window();
        if (index && (one ? (w >> 60) == 6 : (w >> 62) == 2)) {
            b.at += one ? 4 : 2;
            break;
        }
        const Coefficient &e = table[w >> 48];
        if (!e.length) throw BadStream{"a coefficient code that does not exist"};
        if (e.run == t::kEscape) {
            index += static_cast<int>((w << e.length) >> 58);
            const int v = static_cast<int>((w << (e.length + 6)) >> 52);
            b.at += e.length + 18u;
            put(v & 0x800 ? v - 0x1000 : v);
        } else {
            index += e.run;
            b.at += e.length + 1u;
            put((w << e.length) >> 63 ? -e.level : e.level);
        }
    }
    if (!(sum & 1)) f[63] += f[63] & 1 ? -1 : 1;
    ps2::ipu::idct(f, out);
}

void Mpeg2::slice(Bits &b, int row) {
    if (row >= mb_height_) throw BadStream{"a slice below the picture"};
    const auto scale_of = [&](std::uint32_t code) { return scale_type_ ? kNonLinearScale[code] : static_cast<int>(code) * 2; };
    const auto reset_dc = [&] { dc_[0] = dc_[1] = dc_[2] = 128 << dc_precision_; };
    int scale = scale_of(b.get(5));
    ++work_.slices;
    if (b.peek(1)) {
        b.get(9);
        while (b.flag()) b.get(8);
        // the flag that ended the loop is the 0 before the first macroblock
    } else {
        b.get(1);
    }
    reset_dc();
    std::memset(pmv_, 0, sizeof pmv_);
    int x = -1;
    unsigned last_directions = 0;
    Picture &to = pictures_[current_];
    const int w = mb_width_ * 16;
    for (;;) {
        int step = 0;
        for (;;) {
            const unsigned v = b.code(tables().address);
            if (v == kStuffing) continue;
            if (v == kEscapeAddress) {
                step += 33;
                continue;
            }
            step += static_cast<int>(v);
            break;
        }
        // the first number of a slice says where it starts, a later one leaves macroblocks out
        for (int i = 1; i < step && x >= 0; ++i) {
            if (++x >= mb_width_) throw BadStream{"a slice past the right edge"};
            if (type_ == 1) throw BadStream{"a macroblock left out of an I picture"};
            Motion m;
            if (type_ == 2) {
                std::memset(pmv_, 0, sizeof pmv_);
                last_directions = kForward;
            } else {
                for (int s = 0; s < 2; ++s) std::memcpy(m.vector[0][s], pmv_[0][s], sizeof pmv_[0][s]);
            }
            reset_dc();
            predict(m, last_directions, x, row);
            ++work_.skipped;
        }
        x = x < 0 ? step - 1 : x + 1;
        if (x >= mb_width_) throw BadStream{"a slice past the right edge"};

        const unsigned type = type_ == 1 ? b.code(tables().type_i) : type_ == 2 ? b.code(tables().type_p) : b.code(tables().type_b);
        const bool intra = type & kIntra;
        ++work_.coded;
        work_.intra += intra;
        Motion m;
        if ((type & (kForward | kBackward)) && !frame_only_) {
            const unsigned kind = b.get(2);
            if (kind != 1 && kind != 2) throw BadStream{"dual prime prediction"};
            m.field = kind == 1;
        }
        const bool field_transform = !frame_only_ && (type & (kIntra | kPattern)) && b.flag();
        if (type & kQuant) scale = scale_of(b.get(5));
        if (intra) {
            if (concealment_) {
                motion_vectors(b, 0, m);
                b.get(1);
            } else {
                std::memset(pmv_, 0, sizeof pmv_);
            }
            last_directions = 0;
        } else {
            reset_dc();
            if (type & kForward) motion_vectors(b, 0, m);
            if (type & kBackward) motion_vectors(b, 1, m);
            last_directions = type & (kForward | kBackward);
            if (!last_directions) {  // only in a P picture: from the same place
                std::memset(pmv_, 0, sizeof pmv_);
                last_directions = kForward;
            }
            predict(m, last_directions, x, row);
        }
        const unsigned pattern = intra ? 0x3F : type & kPattern ? b.code(tables().pattern) : 0;
        for (int i = 0; i < 6; ++i) {
            if (!(pattern & (32u >> i))) continue;
            alignas(32) std::int16_t d[64];
            ++work_.blocks;
            block(b, i < 4 ? 0 : i - 3, intra, scale, d);
            std::uint8_t *at;
            std::ptrdiff_t stride;
            if (i < 4) {
                stride = field_transform ? w * 2 : w;
                at = to.y.data() + (row * 16 + (i & 2 ? (field_transform ? 1 : 8) : 0)) * w + x * 16 + (i & 1) * 8;
            } else {
                stride = w / 2;
                at = (i == 4 ? to.cb : to.cr).data() + row * 8 * stride + x * 8;
            }
            for (int j = 0; j < 8; ++j, at += stride)
                for (int k = 0; k < 8; ++k) at[k] = static_cast<std::uint8_t>(std::clamp((intra ? 0 : at[k]) + d[j * 8 + k], 0, 255));
        }
        if (b.at > b.size * 8) throw BadStream{"a slice that is cut off"};
        if (!b.peek(23)) return;  // the next start code follows
    }
}

void Mpeg2::rgba_columns(std::uint8_t *out) const {
    const Picture &p = pictures_[shown_];
    const int w = mb_width_ * 16;
    for (int mx = 0; mx < mb_width_; ++mx)
        for (int y = 0; y < mb_height_ * 16; ++y, out += 64) {
            const std::uint8_t *luma = p.y.data() + y * w + mx * 16;
            const std::uint8_t *cb_row = p.cb.data() + (y / 2) * (w / 2) + mx * 8, *cr_row = p.cr.data() + (y / 2) * (w / 2) + mx * 8;
            for (int x = 0; x < 16; ++x) {  // the decoder chip's own arithmetic (runtime/src/ipu, CSC)
                const int cb = cb_row[x / 2] - 128, cr = cr_row[x / 2] - 128, lum = 149 * std::max(0, luma[x] - 16);
                out[x * 4] = static_cast<std::uint8_t>(std::clamp((lum + 204 * cr + 64) >> 7, 0, 255));
                out[x * 4 + 1] = static_cast<std::uint8_t>(std::clamp((lum - 50 * cb - 104 * cr + 64) >> 7, 0, 255));
                out[x * 4 + 2] = static_cast<std::uint8_t>(std::clamp((lum + 258 * cb + 64) >> 7, 0, 255));
                out[x * 4 + 3] = 0x80;
            }
        }
}

namespace {

// Everything that has to be kept, in one order for both ways.
struct Writer {
    std::vector<std::uint8_t> &out;
    template <typename T>
    bool pod(const T &v) {
        const auto *p = reinterpret_cast<const std::uint8_t *>(&v);
        out.insert(out.end(), p, p + sizeof v);
        return true;
    }
    bool bytes(const std::vector<std::uint8_t> &v) {
        out.insert(out.end(), v.begin(), v.end());
        return true;
    }
};
struct Loader {
    const std::uint8_t *p, *end;
    template <typename T>
    bool pod(T &v) {
        if (static_cast<std::size_t>(end - p) < sizeof v) return false;
        std::memcpy(&v, p, sizeof v);
        p += sizeof v;
        return true;
    }
    bool bytes(std::vector<std::uint8_t> &v) {
        if (static_cast<std::size_t>(end - p) < v.size()) return false;
        std::memcpy(v.data(), p, v.size());
        p += v.size();
        return true;
    }
};

}

void Mpeg2::save(std::vector<std::uint8_t> &out) const {
    // Between two pictures only the size, the matrices and the reference pictures matter; the rest comes with the next headers.
    Writer w{out};
    const std::uint8_t kept[2] = {static_cast<std::uint8_t>(older_ + 1), static_cast<std::uint8_t>(newer_ + 1)};
    w.pod(width_), w.pod(height_), w.pod(intra_matrix_), w.pod(other_matrix_), w.pod(kept), w.pod(waiting_);
    if (older_ >= 0) w.bytes(pictures_[older_].y), w.bytes(pictures_[older_].cb), w.bytes(pictures_[older_].cr);
    if (newer_ >= 0) w.bytes(pictures_[newer_].y), w.bytes(pictures_[newer_].cb), w.bytes(pictures_[newer_].cr);
}

bool Mpeg2::load(const std::uint8_t *data, std::size_t size) {
    reset();
    Loader l{data, data + size};
    int width = 0, height = 0;
    std::uint8_t intra[64], other[64], kept[2];
    bool waiting = false;
    if (!l.pod(width) || !l.pod(height) || !l.pod(intra) || !l.pod(other) || !l.pod(kept) || !l.pod(waiting)) return false;
    if (kept[0] > 3 || kept[1] > 3 || width < 0 || height < 0 || width > 1920 || height > 1088) return false;
    std::memcpy(intra_matrix_, intra, 64);
    std::memcpy(other_matrix_, other, 64);
    if (!width) return l.p == l.end;
    width_ = width, height_ = height;
    mb_width_ = (width + 15) / 16, mb_height_ = (height + 15) / 16;
    for (Picture &p : pictures_) {
        const std::size_t n = static_cast<std::size_t>(mb_width_) * static_cast<std::size_t>(mb_height_);
        p.y.assign(n * 256, 16), p.cb.assign(n * 64, 128), p.cr.assign(n * 64, 128);
    }
    older_ = kept[0] - 1, newer_ = kept[1] - 1, waiting_ = waiting && newer_ >= 0;
    for (const int i : {older_, newer_})
        if (i >= 0 && !(l.bytes(pictures_[i].y) && l.bytes(pictures_[i].cb) && l.bytes(pictures_[i].cr))) return false;
    return l.p == l.end;
}

}
