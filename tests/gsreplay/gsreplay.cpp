// Replays a capture of the GS draw stream (runtime/src/gs/capture.hpp, PS2_GS_CAPTURE) into a renderer, without the game, and compares
// what two renderers made of it.
//
//   gsreplay run <capture> <out folder> [--no-snaps] [--repeat N]
//       PS2_GS picks the renderer: native (Splashdown's Direct3D 11 one), pcsx2, classic (the painter), cpu (the software renderer).
//       Writes <out>/pic_<frame>.gsi (the picture at each vertical blank), <out>/end.vram (graphics memory at the end),
//       <out>/read_<n>.bin (each download) and, unless --no-snaps, <out>/<n>_c_<bp>_<bw>_<psm>.gsi and <n>_z_... : the colour and depth
//       buffer the game drew into, each time it turns to another one. --repeat N replays N times and prints the time of one.
//   gsreplay compare <folder a> <folder b> <sheet.png> [threshold]
//       Per file both have: mean absolute error, share of pixels whose worst channel differs by more than the threshold (default 8), worst
//       difference; and contact sheets (a, b, difference times 8) as PNG.
#include "gs/backend.hpp"
#include "gs/capture.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "hw.hpp"
#ifdef PS2_GS_NATIVE
#include "gs/native/native_backend.hpp"
#endif
#ifdef PS2_GS_PCSX2
#include "gs/pcsx2/pcsx2_gs.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace {
using namespace ps2;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

std::vector<u8> read_file(const std::string &name) {
    std::vector<u8> bytes;
    if (std::FILE *f = std::fopen(name.c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        const long n = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        bytes.resize(static_cast<std::size_t>(std::max(n, 0L)));
        if (n > 0 && std::fread(bytes.data(), 1, bytes.size(), f) != bytes.size()) bytes.clear();
        std::fclose(f);
    }
    return bytes;
}

// .gsi: "GSI1", width, height, kind (0 colour as RGBA, 1 depth as a number), then the pixels, 32 bits each
void write_gsi(const std::string &name, const std::vector<u32> &pixels, u32 w, u32 h, u32 kind) {
    if (std::FILE *f = std::fopen(name.c_str(), "wb")) {
        const u32 head[4] = {0x31495347u, w, h, kind};
        std::fwrite(head, 4, 4, f);
        std::fwrite(pixels.data(), 4, pixels.size(), f);
        std::fclose(f);
    }
}

struct Image {
    u32 w = 0, h = 0, kind = 0;
    std::vector<u32> px;
};
bool read_gsi(const std::string &name, Image &img) {
    const std::vector<u8> b = read_file(name);
    if (b.size() < 16) return false;
    u32 head[4];
    std::memcpy(head, b.data(), 16);
    if (head[0] != 0x31495347u || b.size() != 16 + static_cast<std::size_t>(head[1]) * head[2] * 4) return false;
    img.w = head[1], img.h = head[2], img.kind = head[3];
    img.px.resize(static_cast<std::size_t>(img.w) * img.h);
    std::memcpy(img.px.data(), b.data() + 16, img.px.size() * 4);
    return true;
}

void snapshot(const std::string &out, u32 index, bool depth, u32 bp, u32 bw, u32 psm, u32 h) {
    const u32 w = std::max(bw, 1u) * 64;
    std::vector<u32> px(static_cast<std::size_t>(w) * h);
    for (u32 y = 0; y < h; ++y)
        for (u32 x = 0; x < w; ++x) {
            u32 c = gs::read_pixel(psm, bp, bw, x, y);
            if (!depth) {
                if (psm == gs::PSMCT16 || psm == gs::PSMCT16S) c = ((c & 0x1Fu) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9) | ((c & 0x8000u) ? 0x80000000u : 0u);
                else if (psm == gs::PSMCT24) c &= 0xFFFFFFu;
            }
            px[static_cast<std::size_t>(y) * w + x] = c;
        }
    char name[96];
    std::snprintf(name, sizeof name, "/%05u_%c_%04X_%u_%02X.gsi", index, depth ? 'z' : 'c', bp, bw, psm);
    write_gsi(out + name, px, w, h, depth ? 1 : 0);
}

// Our own look at the packets, only to see where the game turns to another buffer.
struct Scan {
    struct Path {
        bool active = false;
        u32 nloop = 0, loop = 0, nreg = 0, reg = 0, flg = 0;
        u64 regs = 0;
    } path[4];
    u64 frame[2] = {~0ull, ~0ull}, zbuf[2] = {}, scissor[2] = {};
    // what the phase that is open drew into
    bool open = false;
    u32 fbp = 0, fbw = 0, fpsm = 0, zbp = 0, zpsm = 0, height = 0;
    bool zwrite = false;
    u64 kicks = 0;
};

int run(int argc, char **argv) {
    if (argc < 4) return 2;
    const std::string file = argv[2], out = argv[3];
    bool snaps = true;
    int repeat = 1;
    for (int i = 4; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--no-snaps")) snaps = false;
        else if (!std::strcmp(argv[i], "--repeat") && i + 1 < argc) repeat = std::max(1, std::atoi(argv[++i]));
    }
    std::filesystem::create_directories(out);
    const std::vector<u8> bytes = read_file(file);
    if (bytes.size() < 8 + sizeof(gs::capture::Record) || std::memcmp(bytes.data(), gs::capture::kMagic, 8)) {
        std::fprintf(stderr, "gsreplay: %s is not a capture\n", file.c_str());
        return 1;
    }
    const char *chosen = std::getenv("PS2_GS");
    const std::string renderer = chosen ? chosen : "";
#ifdef PS2_GS_NATIVE
    if (renderer == "native") gs::offer(gs::native::backend());
#endif
#ifdef PS2_GS_PCSX2
    if (renderer == "pcsx2") gs::offer(gs::pcsx2::backend());
#endif
    gs::init();
    if ((renderer == "native" || renderer == "pcsx2") && !gs::backend()) {
        std::fprintf(stderr, "gsreplay: the renderer %s is not in this program or did not open\n", renderer.c_str());
        return 1;
    }
    double best_ms = 1e30, total_ms = 0;
    u32 frames = 0;
    for (int pass = 0; pass < repeat; ++pass) {
        const bool last = pass == repeat - 1;
        Scan scan;
        std::size_t at = 8;
        u32 index = 0, reads = 0, snap_count = 0;
        u64 read_bytes = 0, read_differ = 0;
        frames = 0;
        const auto close_phase = [&](u32 idx) {
            if (!scan.open || !scan.kicks || !snaps || !last) {
                scan.open = false, scan.kicks = 0;
                return;
            }
            gs::capture::replay_fetch();
            const u32 h = std::clamp(scan.height, 32u, 1024u);
            snapshot(out, idx, false, scan.fbp, scan.fbw, scan.fpsm, h);
            if (scan.zwrite) snapshot(out, idx, true, scan.zbp, scan.fbw, scan.zpsm, h);
            ++snap_count;
            scan.open = false, scan.kicks = 0, scan.zwrite = false, scan.height = 0;
        };
        const auto t0 = std::chrono::steady_clock::now();
        while (at + sizeof(gs::capture::Record) <= bytes.size()) {
            gs::capture::Record r;
            std::memcpy(&r, bytes.data() + at, sizeof r);
            at += sizeof r;
            const u8 *data = bytes.data() + at;
            at += (r.bytes + 7u) & ~7u;
            if (at > bytes.size()) break;
#ifdef PS2_GS_NATIVE
            gs::native::g_record = index;
#endif
            switch (r.type) {
            case gs::capture::kState: {
                gs::capture::Start start;
                std::memcpy(&start, data, sizeof start);
                gs::capture::replay_load(start, data + sizeof start);
                scan = Scan{};
                scan.frame[0] = start.state.ctx[0].frame, scan.frame[1] = start.state.ctx[1].frame;
                scan.zbuf[0] = start.state.ctx[0].zbuf, scan.zbuf[1] = start.state.ctx[1].zbuf;
                scan.scissor[0] = start.state.ctx[0].scissor, scan.scissor[1] = start.state.ctx[1].scissor;
                for (int p = 1; p < 4; ++p) {
                    const u64 tag = start.paths[p].tag[0];
                    Scan::Path &sp = scan.path[p];
                    sp.nloop = static_cast<u32>(tag) & 0x7FFFu;
                    sp.active = sp.nloop != 0;
                    sp.flg = static_cast<u32>(tag >> 58) & 3u, sp.nreg = static_cast<u32>(tag >> 60) & 0xFu;
                    if (!sp.nreg) sp.nreg = 16;
                    sp.regs = start.paths[p].tag[1], sp.reg = start.paths[p].reg;
                }
                break;
            }
            case gs::capture::kTransfer: {
                // fed in pieces, cut where a FRAME write turns to another buffer, so that the buffer before can be looked at
                Scan::Path &p = scan.path[r.arg0 & 3];
                u32 fed = 0;
                const auto feed = [&](u32 upto) {
                    if (upto > fed) gif::render(static_cast<int>(r.arg0), data + static_cast<std::size_t>(fed) * 16, upto - fed);
                    fed = upto;
                };
                const auto reg_write = [&](u32 reg, u64 value, u32 i) {
                    if (reg == 0x4C || reg == 0x4D) {
                        const u32 c = reg - 0x4C;
                        if (((scan.frame[c] ^ value) & 0x3F3F01FFull) && scan.open) {
                            feed(i);
                            close_phase(index);
                        }
                        scan.frame[c] = value;
                    } else if (reg == 0x4E || reg == 0x4F) {
                        if (((scan.zbuf[reg - 0x4E] ^ value) & 0x0F0001FFull) && scan.open) {
                            feed(i);
                            close_phase(index);
                        }
                        scan.zbuf[reg - 0x4E] = value;
                    } else if (reg == 0x40 || reg == 0x41) scan.scissor[reg - 0x40] = value;
                    else if (reg == 0x04 || reg == 0x05) {
                        // a vertex kick: this is a guess at which context draws (the game uses the first), good enough to name the buffer
                        const u32 c = 0;
                        if (!scan.open) {
                            scan.open = true;
                            scan.fbp = (static_cast<u32>(scan.frame[c]) & 0x1FFu) * 32, scan.fbw = static_cast<u32>(scan.frame[c] >> 16) & 0x3Fu, scan.fpsm = static_cast<u32>(scan.frame[c] >> 24) & 0x3Fu;
                            scan.zbp = (static_cast<u32>(scan.zbuf[c]) & 0x1FFu) * 32, scan.zpsm = 0x30u | (static_cast<u32>(scan.zbuf[c] >> 24) & 0xFu);
                        }
                        if (!((scan.zbuf[c] >> 32) & 1u)) scan.zwrite = true;
                        scan.height = std::max(scan.height, static_cast<u32>((scan.scissor[c] >> 48) & 0x7FFu) + 1);
                        ++scan.kicks;
                    }
                };
                for (u32 i = 0; i < r.arg1; ++i) {
                    u64 d[2];
                    std::memcpy(d, data + static_cast<std::size_t>(i) * 16, 16);
                    if (!p.active) {
                        p.nloop = static_cast<u32>(d[0]) & 0x7FFFu, p.flg = static_cast<u32>(d[0] >> 58) & 3u, p.nreg = static_cast<u32>(d[0] >> 60) & 0xFu;
                        if (!p.nreg) p.nreg = 16;
                        p.regs = d[1], p.loop = p.reg = 0;
                        p.active = p.nloop != 0;
                        continue;
                    }
                    if (p.flg == 0) {
                        const u32 reg = static_cast<u32>(p.regs >> (p.reg * 4)) & 0xFu;
                        if (reg == 0xE) reg_write(static_cast<u32>(d[1]) & 0xFFu, d[0], i);
                        else if ((reg == 4 || reg == 5) && !((d[1] >> 47) & 1u)) reg_write(reg, 0, i);
                        if (++p.reg >= p.nreg) {
                            p.reg = 0;
                            if (++p.loop >= p.nloop) p.active = false;
                        }
                    } else if (p.flg == 1) {
                        for (int half = 0; half < 2 && p.active; ++half) {
                            const u32 reg = static_cast<u32>(p.regs >> (p.reg * 4)) & 0xFu;
                            if (reg == 4 || reg == 5) reg_write(reg, 0, i);
                            if (++p.reg >= p.nreg) {
                                p.reg = 0;
                                if (++p.loop >= p.nloop) p.active = false;
                            }
                        }
                    } else {
                        const u32 n = std::min(r.arg1 - i, p.nloop - p.loop);
                        p.loop += n, i += n - 1;
                        if (p.loop >= p.nloop) p.active = false;
                    }
                }
                feed(r.arg1);
                break;
            }
            case gs::capture::kEndPacket:
                gif::render(static_cast<int>(r.arg0) | 0x100, nullptr, r.arg1);
                scan.path[r.arg0 & 3] = Scan::Path{};
                break;
            case gs::capture::kGifReset:
                gif::render_reset();
                for (auto &p : scan.path) p = Scan::Path{};
                break;
            case gs::capture::kReset: gs::capture::replay_reset(r.arg0 != 0); break;
            case gs::capture::kVsync: {
                gs::PrivRegs regs;
                std::memcpy(&regs, data, sizeof regs);
                // A capture does not say which video mode SetGsCrt chose. Without interlacing a TV picture has at most 288 lines: a taller
                // one is 480p, which gs.cpp must not cut to the TV's height.
                const u64 disp = (regs.pmode & 2u) ? regs.display2 : regs.display1;
                const u32 mode = !(regs.smode2 & 1u) && ((disp >> 44) & 0x7FFu) + 1 > 288 ? 0x50u : 0u;
                if (mode != hw::crt_mode()) hw::gs_set_crt(static_cast<u32>(regs.smode2) & 1u, mode, static_cast<u32>(regs.smode2 >> 1) & 1u);
                close_phase(index);
                gs::capture::replay_vsync(regs);
                ++frames;
                if (last) {
                    std::vector<u32> rgba;
                    u32 w = 0, h = 0;
                    if (gs::capture::replay_picture(regs, rgba, w, h)) {
                        char name[64];
                        std::snprintf(name, sizeof name, "/pic_%u.gsi", r.arg0);
                        write_gsi(out + name, rgba, w, h, 0);
                    }
                }
                break;
            }
            case gs::capture::kRead: {
                std::vector<u8> got(static_cast<std::size_t>(r.arg0) * 16);
                gs::capture::replay_read(got.data(), r.arg0);
                for (std::size_t i = 0; i < got.size() && i < r.bytes; ++i) read_differ += got[i] != data[i];
                read_bytes += got.size();
                if (last) {
                    char name[64];
                    std::snprintf(name, sizeof name, "/read_%u.bin", reads);
                    if (std::FILE *f = std::fopen((out + name).c_str(), "wb")) {
                        std::fwrite(got.data(), 1, got.size(), f);
                        std::fclose(f);
                    }
                }
                ++reads;
                break;
            }
            default: break;
            }
            ++index;
        }
        gs::capture::replay_fetch();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        best_ms = std::min(best_ms, ms), total_ms += ms;
        if (last) {
            if (std::FILE *f = std::fopen((out + "/end.vram").c_str(), "wb")) {
                std::fwrite(gs::memory(), 1, gs::kMemorySize, f);
                std::fclose(f);
            }
            std::printf("renderer %s: %u records, %u vertical blanks, %u buffers written, %u downloads (%llu bytes, %llu differ from the capture's)\n", renderer.empty() ? "classic" : renderer.c_str(),
                        index, frames, snap_count, reads, static_cast<unsigned long long>(read_bytes), static_cast<unsigned long long>(read_differ));
            const std::vector<u8> vram = read_file(file + ".vram");
            if (vram.size() == gs::kMemorySize) {
                std::size_t differ = 0;
                for (std::size_t i = 0; i < vram.size(); ++i) differ += vram[i] != gs::memory()[i];
                std::printf("graphics memory at the end: %zu of %u bytes differ from the capture's own\n", differ, gs::kMemorySize);
            }
        }
    }
    if (repeat > 1) std::printf("time: best %.2f ms, mean %.2f ms for the capture (%u blanks), %d replays, snapshots %s\n", best_ms, total_ms / repeat, frames, repeat, snaps ? "in the last" : "off");
    gs::close_backend();
    return 0;
}

// ---- PNG without compression
u32 crc32(const u8 *p, std::size_t n, u32 crc = 0) {
    static u32 table[256];
    if (!table[1])
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    crc = ~crc;
    for (std::size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 255] ^ (crc >> 8);
    return ~crc;
}

void write_png(const std::string &name, const std::vector<u8> &rgb, u32 w, u32 h) {
    std::vector<u8> raw;
    raw.reserve(static_cast<std::size_t>(h) * (w * 3 + 1));
    for (u32 y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb.begin() + static_cast<std::ptrdiff_t>(y) * w * 3, rgb.begin() + static_cast<std::ptrdiff_t>(y + 1) * w * 3);
    }
    std::vector<u8> z = {0x78, 0x01};
    u32 a = 1, b = 0;
    for (const u8 v : raw) a = (a + v) % 65521, b = (b + a) % 65521;
    for (std::size_t at = 0; at < raw.size();) {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size());
        z.push_back(static_cast<u8>(n)), z.push_back(static_cast<u8>(n >> 8)), z.push_back(static_cast<u8>(~n)), z.push_back(static_cast<u8>(~n >> 8));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(at), raw.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
    }
    const u32 adler = (b << 16) | a;
    for (int s = 24; s >= 0; s -= 8) z.push_back(static_cast<u8>(adler >> s));
    std::FILE *f = std::fopen(name.c_str(), "wb");
    if (!f) return;
    const auto chunk = [&](const char *type, const std::vector<u8> &body) {
        std::vector<u8> c(type, type + 4);
        c.insert(c.end(), body.begin(), body.end());
        const u32 n = static_cast<u32>(body.size()), crc = crc32(c.data(), c.size());
        const u8 len[4] = {static_cast<u8>(n >> 24), static_cast<u8>(n >> 16), static_cast<u8>(n >> 8), static_cast<u8>(n)};
        const u8 sum[4] = {static_cast<u8>(crc >> 24), static_cast<u8>(crc >> 16), static_cast<u8>(crc >> 8), static_cast<u8>(crc)};
        std::fwrite(len, 1, 4, f), std::fwrite(c.data(), 1, c.size(), f), std::fwrite(sum, 1, 4, f);
    };
    std::fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    chunk("IHDR", {static_cast<u8>(w >> 24), static_cast<u8>(w >> 16), static_cast<u8>(w >> 8), static_cast<u8>(w), static_cast<u8>(h >> 24), static_cast<u8>(h >> 16), static_cast<u8>(h >> 8),
                   static_cast<u8>(h), 8, 2, 0, 0, 0});
    chunk("IDAT", z);
    chunk("IEND", {});
    std::fclose(f);
}

// digits and A-F, 3 by 5
const std::uint16_t kFont[16] = {0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF, 0x7BED, 0x6BAE, 0x7927, 0x6B6E, 0x79A7, 0x79A4};
void put_text(std::vector<u8> &rgb, u32 W, u32 H, u32 x, u32 y, const char *text) {
    for (; *text; ++text, x += 8) {
        const char ch = *text;
        const int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
        if (d < 0) continue;
        for (u32 r = 0; r < 5; ++r)
            for (u32 c = 0; c < 3; ++c)
                if ((kFont[d] >> (14 - (r * 3 + c))) & 1)
                    for (u32 dy = 0; dy < 2; ++dy)
                        for (u32 dx = 0; dx < 2; ++dx) {
                            const u32 px = x + c * 2 + dx, py = y + r * 2 + dy;
                            if (px < W && py < H) rgb[(static_cast<std::size_t>(py) * W + px) * 3] = 255, rgb[(static_cast<std::size_t>(py) * W + px) * 3 + 1] = 255, rgb[(static_cast<std::size_t>(py) * W + px) * 3 + 2] = 0;
                        }
    }
}

u32 shade(const Image &img, u32 v) {
    if (!img.kind) return v;
    const u32 g = v >= (1u << 24) ? v >> 24 : v >= (1u << 16) ? v >> 16 : v >> 8;
    return (g & 255u) * 0x010101u;
}

int compare(int argc, char **argv) {
    if (argc < 5) return 2;
    const std::string a = argv[2], b = argv[3], sheet = argv[4];
    const int threshold = argc > 5 ? std::atoi(argv[5]) : 8;
    std::vector<std::string> names;
    for (const auto &e : std::filesystem::directory_iterator(a))
        if (e.path().extension() == ".gsi" && std::filesystem::exists(b + "/" + e.path().filename().string())) names.push_back(e.path().filename().string());
    std::sort(names.begin(), names.end());
    constexpr u32 kTile = 256, kTileH = 240, kPerRow = 2, kRows = 4;
    const u32 W = kTile * 3 * kPerRow, H = kTileH * kRows;
    std::vector<u8> rgb;
    u32 on_sheet = 0, sheets = 0;
    const auto flush = [&] {
        if (!on_sheet) return;
        char tail[32];
        std::snprintf(tail, sizeof tail, "_%02u.png", sheets++);
        write_png(sheet + tail, rgb, W, H);
        on_sheet = 0;
    };
    std::printf("%-28s %9s %9s %9s %7s %5s   (threshold %d; colour: RGB, alpha apart; depth: the number)\n", "buffer", "size", "MAE rgb", ">thr %", "MAE a", "max", threshold);
    double worst_share = 0;
    for (const std::string &name : names) {
        Image ia, ib;
        if (!read_gsi(a + "/" + name, ia) || !read_gsi(b + "/" + name, ib) || ia.w != ib.w || ia.h != ib.h) {
            std::printf("%-28s sizes differ or unreadable\n", name.c_str());
            continue;
        }
        const std::size_t n = ia.px.size();
        double sum = 0, sum_a = 0;
        std::size_t over = 0;
        u32 worst = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const u32 p = ia.px[i], q = ib.px[i];
            if (ia.kind) {
                const double d = std::abs(static_cast<double>(p) - static_cast<double>(q));
                sum += d;
                if (p != q) ++over;
                worst = std::max(worst, static_cast<u32>(std::min(d, 4294967295.0)));
            } else {
                u32 m = 0;
                for (int s = 0; s < 24; s += 8) {
                    const u32 d = static_cast<u32>(std::abs(static_cast<int>((p >> s) & 255) - static_cast<int>((q >> s) & 255)));
                    sum += d, m = std::max(m, d);
                }
                const u32 da = static_cast<u32>(std::abs(static_cast<int>(p >> 24) - static_cast<int>(q >> 24)));
                sum_a += da;
                if (m > static_cast<u32>(threshold) || da > static_cast<u32>(threshold)) ++over;
                worst = std::max({worst, m, da});
            }
        }
        const double share = 100.0 * static_cast<double>(over) / static_cast<double>(n);
        worst_share = std::max(worst_share, share);
        char size[24];
        std::snprintf(size, sizeof size, "%ux%u", ia.w, ia.h);
        if (ia.kind) std::printf("%-28s %9s %9.1f %9.3f %7s %5u\n", name.c_str(), size, sum / static_cast<double>(n), share, "-", worst);
        else std::printf("%-28s %9s %9.4f %9.3f %7.4f %5u\n", name.c_str(), size, sum / static_cast<double>(n) / 3.0, share, sum_a / static_cast<double>(n), worst);
        // the tile: a, b, difference
        if (!on_sheet) rgb.assign(static_cast<std::size_t>(W) * H * 3, 24);
        const u32 ox = (on_sheet % kPerRow) * kTile * 3, oy = (on_sheet / kPerRow) * kTileH;
        const bool full = name.rfind("pic_", 0) == 0;
        const u32 th = kTileH - 14;
        const double step = std::max({static_cast<double>(ia.w) / kTile, static_cast<double>(ia.h) / th, full ? 0.0 : 1.0});
        for (u32 y = 0; y < th; ++y)
            for (u32 x = 0; x < kTile; ++x) {
                const u32 sx = static_cast<u32>(x * step), sy = static_cast<u32>(y * step);
                if (sx >= ia.w || sy >= ia.h) continue;
                const u32 p = shade(ia, ia.px[static_cast<std::size_t>(sy) * ia.w + sx]), q = shade(ib, ib.px[static_cast<std::size_t>(sy) * ia.w + sx]);
                for (u32 k = 0; k < 3; ++k) {
                    const u32 pa = (p >> (k * 8)) & 255, qb = (q >> (k * 8)) & 255;
                    const std::size_t at = (static_cast<std::size_t>(oy + 14 + y) * W + ox + x) * 3 + k;
                    rgb[at] = static_cast<u8>(pa);
                    rgb[at + kTile * 3] = static_cast<u8>(qb);
                    rgb[at + kTile * 6] = static_cast<u8>(std::min<u32>(255, static_cast<u32>(std::abs(static_cast<int>(pa) - static_cast<int>(qb))) * 8));
                }
            }
        std::string label;
        for (const char ch : name) label += (ch >= 'a' && ch <= 'f') ? static_cast<char>(ch - 32) : ch;
        put_text(rgb, W, H, ox + 2, oy + 2, label.c_str());
        if (++on_sheet == kPerRow * kRows) flush();
    }
    flush();
    // the downloads and the memory at the end
    for (int i = 0;; ++i) {
        char name[32];
        std::snprintf(name, sizeof name, "/read_%d.bin", i);
        const std::vector<u8> ra = read_file(a + name), rb = read_file(b + name);
        if (ra.empty() || rb.empty()) break;
        std::size_t differ = 0;
        double sum = 0;
        for (std::size_t k = 0; k < std::min(ra.size(), rb.size()); ++k) differ += ra[k] != rb[k], sum += std::abs(static_cast<int>(ra[k]) - static_cast<int>(rb[k]));
        std::printf("download %d: %zu bytes, %zu differ (%.3f%%), mean byte error %.4f\n", i, ra.size(), differ, 100.0 * static_cast<double>(differ) / static_cast<double>(ra.size()), sum / static_cast<double>(ra.size()));
    }
    const std::vector<u8> va = read_file(a + "/end.vram"), vb = read_file(b + "/end.vram");
    if (va.size() == vb.size() && !va.empty()) {
        std::size_t differ = 0;
        for (std::size_t k = 0; k < va.size(); ++k) differ += va[k] != vb[k];
        std::printf("graphics memory at the end: %zu of %zu bytes differ (%.3f%%)\n", differ, va.size(), 100.0 * static_cast<double>(differ) / static_cast<double>(va.size()));
    }
    std::printf("%zu buffers compared, %u sheets; worst share over the threshold %.3f%%\n", names.size(), sheets, worst_share);
    return 0;
}

}

int main(int argc, char **argv) {
    int result = 2;
    if (argc >= 2 && !std::strcmp(argv[1], "run")) result = run(argc, argv);
    else if (argc >= 2 && !std::strcmp(argv[1], "compare")) result = compare(argc, argv);
    if (result == 2) std::fprintf(stderr, "gsreplay run <capture> <out folder> [--no-snaps] [--repeat N]\ngsreplay compare <folder a> <folder b> <sheet> [threshold]\n");
    return result;
}
