// Texture packs for the native renderer (texture_pack.hpp).
#include "texture_pack.hpp"

#include "../gpu/pcsx2tex.hpp"
#include "../gpu/xxh3.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>

namespace ps2::gs::native::pack {
namespace {

namespace fs = std::filesystem;
using u8 = std::uint8_t;

constexpr u32 kMostTimes = 16, kMostSide = 8192;

std::unordered_map<u64, std::unique_ptr<File>> g_files;
std::vector<File *> g_order;
std::mutex g_lock;
std::condition_variable g_wake, g_idle;
std::deque<File *> g_first, g_later;  // what a drawn texture waits for; the rest of the pack
std::vector<std::thread> g_readers;
bool g_stop = false, g_opened = false;
std::atomic<u64> g_bytes{0};  // decoded pictures in memory
u64 g_most_bytes = 0;
u32 g_reading = 0;
u64 g_read_files = 0, g_read_bytes = 0;
int g_said = 0;
std::chrono::steady_clock::time_point g_start;

void complain(const std::string &path, const std::string &why) {
    std::lock_guard lock(g_lock);
    if (++g_said <= 200) std::fprintf(stderr, "[textures] %s: %s; the game's own is used\n", gpu::pcsx2tex::pack_log_name(path).c_str(), why.c_str());
    else if (g_said == 201) std::fprintf(stderr, "[textures] more files cannot be used; no further lines about them\n");
}

// "<16 hex digits>_<width>x<height>[_anything]": the file's name without its ending. The part "a255" tells a texture whose alpha is not halved.
bool read_name(const std::string &stem, u64 &hash, u32 &w, u32 &h, bool &full) {
    if (stem.size() < 20 || stem[16] != '_') return false;
    hash = 0;
    for (int i = 0; i < 16; ++i) {
        const int c = std::tolower(static_cast<u8>(stem[i]));
        if (!std::isxdigit(c)) return false;
        hash = hash << 4 | static_cast<u64>(c <= '9' ? c - '0' : c - 'a' + 10);
    }
    int used = 0;
    if (std::sscanf(stem.c_str() + 17, "%4ux%4u%n", &w, &h, &used) != 2 || !w || !h || w > 1024 || h > 1024) return false;
    const std::string rest = stem.substr(17 + static_cast<std::size_t>(used));
    if (!rest.empty() && rest[0] != '_') return false;
    full = (rest + "_").find("_a255_") != std::string::npos;
    return true;
}

// Another size, for a picture that is not a whole number of times the original: each new pixel is the mean of the area it stands for, or
// between the four nearest ones when that area is smaller than a pixel.
std::vector<u32> resized(const std::vector<u32> &from, u32 w, u32 h, u32 nw, u32 nh) {
    std::vector<u32> out(static_cast<std::size_t>(nw) * nh);
    const float fx = static_cast<float>(w) / static_cast<float>(nw), fy = static_cast<float>(h) / static_cast<float>(nh);
    for (u32 y = 0; y < nh; ++y)
        for (u32 x = 0; x < nw; ++x) {
            const float cx = (static_cast<float>(x) + 0.5f) * fx - 0.5f, cy = (static_cast<float>(y) + 0.5f) * fy - 0.5f;
            const float rx = std::max(fx, 1.0f), ry = std::max(fy, 1.0f);
            float sum[4] = {}, all = 0, colour = 0;
            for (int j = static_cast<int>(std::ceil(cy - ry)); j <= static_cast<int>(std::floor(cy + ry)); ++j)
                for (int i = static_cast<int>(std::ceil(cx - rx)); i <= static_cast<int>(std::floor(cx + rx)); ++i) {
                    const float part = (1.0f - std::abs(static_cast<float>(i) - cx) / rx) * (1.0f - std::abs(static_cast<float>(j) - cy) / ry);
                    if (part <= 0) continue;
                    const u32 c = from[static_cast<std::size_t>(std::clamp(j, 0, static_cast<int>(h) - 1)) * w + static_cast<u32>(std::clamp(i, 0, static_cast<int>(w) - 1))];
                    const float a = static_cast<float>(c >> 24), k = part * (a > 0 ? 1.0f : 0.001f);  // what cannot be seen lends no colour
                    for (int ch = 0; ch < 3; ++ch) sum[ch] += static_cast<float>((c >> (8 * ch)) & 255u) * k;
                    sum[3] += a * part, all += part, colour += k;
                }
            u32 v = static_cast<u32>(sum[3] / all + 0.5f) << 24;
            for (int ch = 0; ch < 3; ++ch) v |= static_cast<u32>(sum[ch] / colour + 0.5f) << (8 * ch);
            out[static_cast<std::size_t>(y) * nw + x] = v;
        }
    return out;
}

bool load(File &f, std::string &why) {
    u32 w = 0, h = 0;
    std::vector<u32> px;
    if (!gpu::pcsx2tex::decode_png_rgba(f.path, 64u << 20, !f.full, w, h, px, &why)) {
        if (why.empty()) why = "not a PNG file that can be read";
        return false;
    }
    if (static_cast<u64>(w) * f.h != static_cast<u64>(h) * f.w) {
        why = std::to_string(w) + "x" + std::to_string(h) + " is another shape than the texture's " + std::to_string(f.w) + "x" + std::to_string(f.h);
        return false;
    }
    if (w < f.w) {
        why = "smaller than the texture it is for";
        return false;
    }
    u32 times = (w + f.w / 2) / f.w;
    while (times > 1 && (times > kMostTimes || std::max(f.w, f.h) * times > kMostSide)) --times;
    if (w != f.w * times) px = resized(px, w, h, f.w * times, f.h * times);
    f.times = times;
    f.levels = add_levels(px, f.w * times, f.h * times, 7);
    px.shrink_to_fit();
    f.texels = std::move(px);
    return true;
}

// The oldest pictures that are on the card already go when there is no room (g_lock is held).
void make_room() {
    while (g_bytes > g_most_bytes) {
        File *oldest = nullptr;
        for (File *f : g_order)
            if (f->state == File::ready && f->on_card && !f->texels.empty() && (!oldest || f->used < oldest->used)) oldest = f;
        if (!oldest) return;
        g_bytes -= oldest->texels.size() * 4;
        std::vector<u32>().swap(oldest->texels);
        oldest->state = File::idle;  // (read again when it left the card and is wanted)
    }
}

void reader() {
    for (;;) {
        File *f = nullptr;
        {
            std::unique_lock lock(g_lock);
            for (;;) {
                if (g_stop) return;
                if (!g_first.empty()) {
                    f = g_first.front(), g_first.pop_front();
                    break;
                }
                if (!g_later.empty() && g_bytes < g_most_bytes / 4) {
                    f = g_later.front(), g_later.pop_front();
                    if (f->state == File::idle) break;
                    continue;
                }
                if (!g_later.empty()) g_later.clear();  // a small pack is all there from the start; of a large one the rest comes when the game draws with it
                if (!g_reading) g_idle.notify_all();
                g_wake.wait(lock);
            }
            f->state = File::queued;
            ++g_reading;
        }
        std::string why;
        bool ok = false;
        try {
            ok = load(*f, why);
        } catch (const std::exception &) {
            why = "no memory left";
        }
        if (!ok) complain(f->path, why);
        std::lock_guard lock(g_lock);
        if (ok) g_bytes += f->texels.size() * 4, ++g_read_files, g_read_bytes += f->texels.size() * 4;
        f->state.store(ok ? File::ready : File::failed, std::memory_order_release);
        make_room();
        if (--g_reading == 0 && g_first.empty() && g_later.empty()) {
            static bool told = false;
            if (!told)
                std::fprintf(stderr, "[textures] %llu files read in %.1f s, %.0f MB with their smaller levels\n", static_cast<unsigned long long>(g_read_files),
                             std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count(), static_cast<double>(g_read_bytes) / 1048576.0);
            told = true;
            g_idle.notify_all();
        }
    }
}

void list(const fs::path &folder) {
    std::vector<fs::path> found, levels;
    std::error_code error;
    std::size_t other = 0, twice = 0;
    fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, error), end;
    for (std::size_t seen = 0; !error && it != end && ++seen < 262144; it.increment(error)) {
        const std::string name = os::utf8(it->path().filename());
        if (it->is_directory(error)) {
            if (!name.empty() && name[0] == '_') it.disable_recursion_pending();  // a folder put aside
            continue;
        }
        std::string type = os::utf8(it->path().extension());
        std::transform(type.begin(), type.end(), type.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (type == ".png" && it->is_regular_file(error)) found.push_back(it->path());
        if (name == "_levels.txt") levels.push_back(it->path());
    }
    std::sort(found.begin(), found.end());
    for (const fs::path &p : found) {
        auto f = std::make_unique<File>();
        if (!read_name(os::utf8(p.stem()), f->hash, f->w, f->h, f->full)) {
            if (++other <= 3) std::fprintf(stderr, "[textures] %s: not the name of a texture, left out\n", gpu::pcsx2tex::pack_log_name(os::utf8(p)).c_str());
            continue;
        }
        f->path = os::utf8(p);
        const auto [at, fresh] = g_files.try_emplace(f->hash, nullptr);
        if (!fresh) {
            if (++twice <= 3) std::fprintf(stderr, "[textures] %s: the same texture as %s, which comes first\n", gpu::pcsx2tex::pack_log_name(f->path).c_str(), gpu::pcsx2tex::pack_log_name(at->second->path).c_str());
            continue;
        }
        g_order.push_back(f.get());
        at->second = std::move(f);
    }
    if (other > 3) std::fprintf(stderr, "[textures] %zu files without the name of a texture\n", other);
    if (twice > 3) std::fprintf(stderr, "[textures] %zu files for a texture another file is for\n", twice);
    std::size_t smaller = 0;
    for (const fs::path &p : levels) {
        std::ifstream in(p);
        for (std::string small, large; in >> small >> large && smaller < 262144;) {
            auto f = std::make_unique<File>();
            u64 of = 0;
            u32 w = 0, h = 0;
            bool full = false;
            if (!read_name(small, f->hash, f->w, f->h, f->full) || !read_name(large, of, w, h, full)) continue;
            const auto at = g_files.find(of);
            if (at == g_files.end() || at->second->large || w <= f->w || w % f->w || w * f->h != h * f->w) continue;
            f->large = at->second.get();
            smaller += g_files.try_emplace(f->hash, std::move(f)).second;
        }
    }
    std::fprintf(stderr, "[textures] pack %s: %zu textures, and %zu smaller sizes of them\n", gpu::pcsx2tex::pack_log_name(os::utf8(folder)).c_str(), g_order.size(), smaller);
}

// ---- the dump
fs::path g_dump;
bool g_dump_on = false;
struct Picture {
    std::string name;
    u32 w, h;
    std::vector<u32> px;
};
std::deque<Picture> g_pictures;
std::mutex g_dump_lock;
std::condition_variable g_dump_wake;
std::thread g_writer;
bool g_dump_stop = false;
std::set<u64> g_dumped;
std::map<std::tuple<u32, u32, u32, u32, std::string>, u64> g_left_out;

void put32(std::vector<u8> &o, u32 v) {
    for (int s = 24; s >= 0; s -= 8) o.push_back(static_cast<u8>(v >> s));
}
u32 crc_of(const u8 *p, std::size_t n) {
    static const auto table = [] {
        std::vector<u32> t(256);
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k) c = c & 1u ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    u32 c = ~0u;
    for (std::size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 255u] ^ (c >> 8);
    return ~c;
}
// A PNG file whose contents are stored, not packed: any program reads it, and packs it when it saves it again.
std::vector<u8> png(const Picture &p) {
    std::vector<u8> raw;
    raw.reserve(static_cast<std::size_t>(p.h) * (1 + p.w * 4));
    for (u32 y = 0; y < p.h; ++y) {
        raw.push_back(0);
        const u8 *row = reinterpret_cast<const u8 *>(p.px.data() + static_cast<std::size_t>(y) * p.w);
        raw.insert(raw.end(), row, row + p.w * 4);
    }
    std::vector<u8> out = {137, 80, 78, 71, 13, 10, 26, 10}, body;
    const auto chunk = [&](const char *type) {
        put32(out, static_cast<u32>(body.size()));
        const std::size_t at = out.size();
        out.insert(out.end(), type, type + 4);
        out.insert(out.end(), body.begin(), body.end());
        put32(out, crc_of(out.data() + at, out.size() - at));
        body.clear();
    };
    put32(body, p.w), put32(body, p.h);
    body.insert(body.end(), {8, 6, 0, 0, 0});
    chunk("IHDR");
    body = {0x78, 0x01};
    for (std::size_t at = 0; at < raw.size();) {
        const std::size_t n = std::min<std::size_t>(raw.size() - at, 65535);
        body.insert(body.end(), {static_cast<u8>(at + n == raw.size()), static_cast<u8>(n), static_cast<u8>(n >> 8), static_cast<u8>(~n), static_cast<u8>(~n >> 8)});
        body.insert(body.end(), raw.begin() + static_cast<std::ptrdiff_t>(at), raw.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
    }
    u32 a = 1, b = 0;
    for (const u8 v : raw) a = (a + v) % 65521u, b = (b + a) % 65521u;
    put32(body, b << 16 | a);
    chunk("IDAT");
    chunk("IEND");
    return out;
}
void writer() {
    for (;;) {
        Picture p;
        {
            std::unique_lock lock(g_dump_lock);
            g_dump_wake.wait(lock, [] { return g_dump_stop || !g_pictures.empty(); });
            if (g_pictures.empty()) return;
            p = std::move(g_pictures.front());
            g_pictures.pop_front();
        }
        std::error_code error;
        const fs::path file = g_dump / p.name;
        if (fs::exists(file, error)) continue;
        const std::vector<u8> data = png(p);
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out) std::fprintf(stderr, "[textures] %s could not be written\n", p.name.c_str());
    }
}

const char *format_name(u32 psm) {
    switch (psm) {
    case 0x00: return "rgba";
    case 0x01: return "rgb";
    case 0x02: case 0x0A: return "16bit";
    case 0x13: case 0x1B: return "8bit";
    case 0x14: case 0x24: case 0x2C: return "4bit";
    default: return "depth";
    }
}

}

u64 name_of(const u32 *texels, u32 width, u32 height, u32 psm) {
    static thread_local std::vector<u32> all;
    const std::size_t n = static_cast<std::size_t>(width) * height;
    all.assign(8, 0);
    all[0] = 0x31544453u, all[1] = width, all[2] = height, all[3] = psm;
    all.insert(all.end(), texels, texels + n);
    return gpu::xxh3::hash(all.data(), all.size() * 4);
}

u32 add_levels(std::vector<u32> &px, u32 width, u32 height, u32 most) {
    const u32 levels = std::min<u32>(most, static_cast<u32>(std::min(std::countr_zero(width), std::countr_zero(height))) + 1u);
    std::size_t from = 0;
    for (u32 n = 1; n < levels; ++n) {
        const u32 w = width >> (n - 1), h = height >> (n - 1);
        const std::size_t to = px.size();
        px.resize(to + static_cast<std::size_t>(w / 2) * (h / 2));
        for (u32 y = 0; y < h; y += 2)
            for (u32 x = 0; x < w; x += 2) {
                const u32 *row = px.data() + from + static_cast<std::size_t>(y) * w + x;
                const u32 c[4] = {row[0], row[1], row[w], row[w + 1]};
                // The colour of what cannot be seen does not come through at the edges. (Not weighed by alpha: many of the game's textures have
                // their shine in it, and are drawn whole.)
                u32 all = 0, seen = 0, sum[3] = {};
                for (const u32 v : c) all += v >> 24, seen += v >> 24 ? 1u : 0u;
                for (const u32 v : c)
                    if (v >> 24 || !seen)
                        for (int ch = 0; ch < 3; ++ch) sum[ch] += (v >> (8 * ch)) & 255u;
                const u32 by = seen ? seen : 4u;
                u32 o = ((all + 2) / 4) << 24;
                for (int ch = 0; ch < 3; ++ch) o |= ((sum[ch] + by / 2) / by) << (8 * ch);
                px[to + static_cast<std::size_t>(y / 2) * (w / 2) + x / 2] = o;
            }
        from = to;
    }
    return levels;
}

void open() {
    if (g_opened) {
        for (File *f : g_order) f->on_card = 0;
        return;
    }
    g_opened = true;
    if (const std::string to = os::env("PS2_TEXTURES_DUMP"); !to.empty() && to != "0") {
        g_dump = os::path(to);
        std::error_code error;
        fs::create_directories(g_dump, error);
        g_dump_on = fs::is_directory(g_dump, error);
        if (g_dump_on) g_dump_stop = false, g_writer = std::thread(writer);
        std::fprintf(stderr, g_dump_on ? "[textures] what the game draws with goes to the folder %s\n" : "[textures] PS2_TEXTURES_DUMP: %s cannot be made\n", gpu::pcsx2tex::pack_log_name(to).c_str());
    }
    const std::string given = os::env("PS2_TEXTURES");
    if (given == "0" || given == "off") return;
    const fs::path folder = !given.empty() ? os::path(given) : g_options.game_dir.empty() ? fs::path() : os::path(g_options.game_dir) / "textures";
    std::error_code error;
    if (folder.empty() || !fs::is_directory(folder, error)) {
        if (!given.empty()) std::fprintf(stderr, "[textures] PS2_TEXTURES: there is no folder %s\n", gpu::pcsx2tex::pack_log_name(given).c_str());
        return;
    }
    g_start = std::chrono::steady_clock::now();
    list(folder);
    if (g_order.empty()) return;
    const int mb = std::atoi(os::env("PS2_TEXTURES_MEMORY").c_str());
    g_most_bytes = static_cast<u64>(mb > 0 ? mb : 2048) << 20;
    g_later.assign(g_order.begin(), g_order.end());
    g_stop = false;
    for (u32 i = 0; i < std::clamp(std::thread::hardware_concurrency() / 4u, 1u, 4u); ++i) g_readers.emplace_back(reader);
    ps2::set_tex_pack_loaded(true);
    if (!os::env("PS2_TEXTURES_WAIT").empty()) {  // tests: the game starts when all of it is there
        std::unique_lock lock(g_lock);
        g_idle.wait(lock, [] { return g_first.empty() && g_later.empty() && !g_reading; });
    }
}

void close() {
    if (!g_opened) return;
    {
        std::lock_guard lock(g_lock);
        g_stop = true;
    }
    g_wake.notify_all();
    for (std::thread &t : g_readers) t.join();
    g_readers.clear();
    if (g_dump_on) {
        {
            std::lock_guard lock(g_dump_lock);
            g_dump_stop = true;
        }
        g_dump_wake.notify_all();
        g_writer.join();
        std::ofstream out(g_dump / "_left_out.txt");
        out << "Not written, because no file could take their place: format, size, address, reason, how often\n";
        for (const auto &[k, n] : g_left_out)
            out << format_name(std::get<0>(k)) << ' ' << std::get<1>(k) << 'x' << std::get<2>(k) << " at " << std::hex << std::get<3>(k) << std::dec << ": " << std::get<4>(k) << ", " << n << '\n';
        std::fprintf(stderr, "[textures] %zu textures in the dump of this run\n", g_dumped.size());
        g_dump_on = false;
    }
    if (!g_order.empty()) ps2::set_tex_pack_loaded(false);
    g_first.clear(), g_later.clear(), g_order.clear(), g_files.clear(), g_dumped.clear(), g_left_out.clear();
    g_bytes = 0, g_reading = 0;
    g_opened = false;
}

bool any() { return !g_order.empty(); }

File *find(u64 hash) {
    const auto it = g_files.find(hash);
    return it == g_files.end() ? nullptr : it->second.get();
}

bool want(File &f) {
    const int state = f.state.load(std::memory_order_acquire);
    if (state == File::ready) return true;
    if (state == File::idle) {
        std::lock_guard lock(g_lock);
        if (f.state == File::idle) {
            f.state = File::queued;
            g_first.push_back(&f);
            g_wake.notify_one();
        }
    }
    return false;
}

void loaded_on_card(File &) {
    if (g_bytes <= g_most_bytes) return;
    std::lock_guard lock(g_lock);
    make_room();
}

void for_all(void (*what)(File &)) {
    for (File *f : g_order) what(*f);
}

bool dumping() { return g_dump_on; }

void dump(u64 hash, u32 psm, u32 w, u32 h, std::vector<u32> &&px) {
    if (!g_dump_on || !g_dumped.insert(hash).second) return;
    // The GS's alpha goes to 0x80 for opaque; a texture that has more (it can be up to twice as bright as itself) keeps the numbers as they are.
    bool full = false;
    for (const u32 c : px) full |= (c >> 24) > 0x80u;
    if (!full)
        for (u32 &c : px) c = (c & 0xFFFFFFu) | ((((c >> 24) * 255u + 64u) / 128u) << 24);
    char name[96];
    std::snprintf(name, sizeof name, "%016llx_%ux%u_%s%s.png", static_cast<unsigned long long>(hash), w, h, format_name(psm), full ? "_a255" : "");
    {
        std::lock_guard lock(g_dump_lock);
        g_pictures.push_back({name, w, h, std::move(px)});
    }
    g_dump_wake.notify_one();
}

void dump_left_out(u32 psm, u32 w, u32 h, u32 address, const char *why) {
    if (g_dump_on) ++g_left_out[{psm, w, h, address, why}];
}

}
