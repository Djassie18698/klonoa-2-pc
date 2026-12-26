// Splashdown: Rides Gone Wild (USA, SLUS-20686): the memory card without MCMAN and MCSERV.
//
// The game links Sony's libmc 2540 (0x003A9228..0x003AAA20). Every call but two sends a request to the MCSERV module on the second
// processor and returns at once; the game then asks sceMcSync until the answer is there. Here each call does its work when it is
// made, on a folder of ordinary files, and sceMcSync hands the answer out:
//
//   <save folder>/card1/                       the card in slot 1 (MEMORY CARD slot 1); a file on the card is a file here, a folder a folder
//   <save folder>/card1/BASLUS-20686SDRGW/     the game's save: BASLUS-20686SDRGW (the data), icon.sys, three .ico files
//   <save folder>/card1.imported.txt           which folders were taken from a card image, and from which
//
// <save folder> is PS2_NATIVE_SAVES, else <game dir>/saves, else "saves" beside where the run was started. There is no card in slot 2,
// as with the one card file of the old path.
//
// A folder is never "unformatted": a save folder that does not exist yet is an empty, formatted card, so a new install is never asked
// to format anything. sceMcFormat and sceMcUnformat do nothing and say they worked (the game only offers a format for a card that
// answers "not formatted", which this one never does).
//
// Import: when the run has a card image (--memcard file.ps2) that is a formatted card, every folder on it that the save folder does
// not have yet is copied out of it, once (card1.imported.txt remembers it, so a save deleted in the game does not come back). The
// image is only read. PS2_NATIVE_CARD_IMPORT=<file.ps2> names another image to take from.
//
// What a file handle holds (an open file's bytes, its position) and the folder the game is in live here, not in the game's memory,
// so they are a section of a save state ("card"). The section also says what was on the card when the state was saved; when a state
// is loaded next to other contents, the game is told the card was changed (sceMcGetInfo answers "another card" once), on this path
// and, through the card's terminator byte, on the old one.
//
// PS2_NATIVE=card           on (the default)       PS2_NATIVE=-card (or 0)   off: libmc, MCSERV, MCMAN and the card image as before
// PS2_NATIVE=card=delay     on, and an answer is only ready 2 frames after the call (card=delay:N: N frames), as a slow card
// PS2_NATIVE=card=watch     off, but every call the game's own libmc makes is printed with its answer
// PS2_CARD_LOG=1            prints every call with its answer on the native path too (the same lines as watch)

#include "iop/mcfs.hpp"
#include "iop/sif.hpp"
#include "iop/sio2.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace ps2;
namespace fs = std::filesystem;

// libmc's own data
constexpr std::uint32_t kCmd = 0x003BE488u;     // the call that is under way (its number), 0 when none
constexpr std::uint32_t kResult = 0x004A7B00u;  // where MCSERV's answer arrives

// the numbers libmc gives its calls (what sceMcSync reports in *cmd)
enum : std::uint32_t {
    kGetInfo = 1, kOpen = 2, kClose = 3, kSeek = 4, kRead = 5, kWrite = 6, kFlush = 0xA, kMkdir = 0xB, kChdir = 0xC, kGetDir = 0xD,
    kSetInfo = 0xE, kDelete = 0xF, kFormat = 0x10, kUnformat = 0x11, kEntSpace = 0x12, kRename = 0x13, kPriority = 0x14,
};

// the answers of a card (Sony's sceMcRes names)
constexpr std::int32_t kOk = 0, kChangedCard = -1, kNoEntry = -4, kDenied = -5, kNotEmpty = -6, kNoHandle = -7;
constexpr std::int32_t kNoCard = -10;  // an empty slot. The game only ever asks for port 0 slot 0, so this was never seen from MCSERV.

// a folder entry as sceMcGetDir gives it (sceMcTblGetDir, 64 bytes): created (8), modified (8), size (4), attributes (2), ..., name at 32
constexpr std::uint32_t kEntryBytes = 64;
constexpr std::uint16_t kAttrFile = 0x8497, kAttrFolder = 0x8427;  // what MCMAN gives the files and folders the game makes

// A formatted 8 MB card with nothing on it has this many free clusters of 1024 bytes (what MCMAN says for a card it has just formatted).
constexpr std::int32_t kEmptyCardClusters = 8000;

constexpr int kHandles = 3;  // MCMAN has three

bool g_native = false;  // the calls are answered here
bool g_watch = false;
bool g_log = false;
std::uint32_t g_delay = 0;  // frames between a call and its answer (0: the first sceMcSync has it)

std::string g_saves;  // the save folder, UTF-8
std::string g_root;   // the card's folder in it

struct Handle {
    bool used = false, readable = false, writable = false, dirty = false;
    std::uint32_t pos = 0;
    std::vector<std::string> parts;  // the file, as names from the card's top folder
    std::vector<std::uint8_t> data;  // the whole file (a save has a few hundred KB at most)
};

struct DirEntry {
    std::string name;
    std::uint16_t attr = 0;
    std::uint32_t size = 0;
    std::int64_t time = 0;  // seconds since 1970
};

// everything a save state must keep
struct State {
    Handle handles[kHandles];
    std::vector<std::string> cwd;      // the folder the game is in, as names from the top
    bool changed = true;               // the next sceMcGetInfo says "another card"
    std::uint64_t ready_at = 0;        // card=delay: the frame the answer is ready at
    std::vector<DirEntry> listing;     // what sceMcGetDir found, for the calls that go on with it
    std::size_t listing_pos = 0;
    bool foreign = false;              // a call is under way that the game's own libmc sent before a state was loaded: its own code ends it
} g_state;

struct Counts {
    std::uint64_t calls = 0, syncs = 0, not_ready = 0, files_read = 0, files_written = 0, bytes_read = 0, bytes_written = 0;
} g_counts;

// ------------------------------------------------------------------------------------------------- small helpers

std::uint32_t arg(Cpu &c, int n) { return c.r[4 + n].w[0]; }  // a0-a3, then t0, t1
void result(Cpu &c, std::int32_t v) { c.r[2].sd[0] = v; }

std::string text(std::uint32_t address, std::size_t limit = 1023) {
    std::string out;
    if (!address) return out;
    for (std::size_t i = 0; i < limit; ++i) {
        const char ch = static_cast<char>(ld8(address + static_cast<std::uint32_t>(i)));
        if (!ch) break;
        out += ch;
    }
    return out;
}

std::uint64_t fnv(const std::uint8_t *data, std::size_t size, std::uint64_t h = 0xCBF29CE484222325ull) {
    for (std::size_t i = 0; i < size; ++i) h = (h ^ data[i]) * 0x100000001B3ull;
    return h;
}

std::uint64_t fnv_guest(std::uint32_t address, std::uint32_t size) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::uint32_t i = 0; i < size; ++i) h = (h ^ ld8(address + i)) * 0x100000001B3ull;
    return h;
}

// ------------------------------------------------------------------------------------------------- the folder

// A name on the card as a file name here. A card's names may hold characters a Windows file name may not, and "CON" is a name
// there; those become %XX. The same on every system, so a save folder can be carried over.
std::string encode(const std::string &name) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(name[i]);
        const bool last = i + 1 == name.size();
        if (ch < 0x20 || ch == 0x7F || std::strchr("<>:\"/\\|?*%", ch) || (last && (ch == '.' || ch == ' '))) {
            out += '%';
            out += kHex[ch >> 4];
            out += kHex[ch & 15];
        } else {
            out += static_cast<char>(ch);
        }
    }
    std::string stem = out.substr(0, out.find('.'));
    for (char &ch : stem) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    static const char *const kDevices[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
                                           "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    for (const char *device : kDevices)
        if (stem == device) {
            char first[4];
            std::snprintf(first, sizeof first, "%%%02X", static_cast<unsigned char>(out[0]));
            out = first + out.substr(1);
            break;
        }
    return out;
}

std::string decode(const std::string &name) {
    std::string out;
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (name[i] == '%' && i + 2 < name.size() + 0 && std::isxdigit(static_cast<unsigned char>(name[i + 1])) && std::isxdigit(static_cast<unsigned char>(name[i + 2]))) {
            out += static_cast<char>(std::stoi(name.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += name[i];
        }
    }
    return out;
}

fs::path host(const std::vector<std::string> &parts) {
    fs::path p = os::path(g_root);
    for (const std::string &part : parts) p /= os::path(encode(part));
    return p;
}

// The names of a path on the card, from the top folder: "/A/B", "A/B" (from the folder the game is in), "." and ".." as usual.
std::vector<std::string> resolve(const std::string &path) {
    std::vector<std::string> parts;
    if (path.empty() || path[0] != '/') parts = g_state.cwd;
    std::string name;
    for (const char ch : path + "/") {
        if (ch != '/') { name += ch; continue; }
        if (name == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!name.empty() && name != ".") parts.push_back(name);
        name.clear();
    }
    return parts;
}

std::string shown(const std::vector<std::string> &parts) {
    std::string out;
    for (const std::string &part : parts) out += "/" + part;
    return out.empty() ? "/" : out;
}

bool is_folder(const std::vector<std::string> &parts) {
    std::error_code error;
    return parts.empty() || fs::is_directory(host(parts), error);  // the top folder is there even before anything was saved
}

bool is_file(const std::vector<std::string> &parts) {
    std::error_code error;
    return !parts.empty() && fs::is_regular_file(host(parts), error);
}

bool read_file(const fs::path &file, std::vector<std::uint8_t> &out) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

std::int64_t file_time(const fs::path &p) {
    std::error_code error;
    const auto t = fs::last_write_time(p, error);
    if (error) return 0;
    const auto system = std::chrono::time_point_cast<std::chrono::system_clock::duration>(t - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    return std::chrono::system_clock::to_time_t(system);
}

// the entries of a folder here, by name ("." and ".." are not among them); temporary files of a write that was cut are not shown
std::vector<DirEntry> list_folder(const std::vector<std::string> &parts) {
    std::vector<DirEntry> out;
    std::error_code error;
    for (fs::directory_iterator it(host(parts), error), end; !error && it != end; it.increment(error)) {
        DirEntry e;
        const std::string raw = os::utf8(it->path().filename());
        if (raw.size() > 4 && raw.compare(raw.size() - 4, 4, ".tmp") == 0) continue;
        e.name = decode(raw);
        std::error_code ignore;
        if (it->is_directory(ignore)) {
            e.attr = kAttrFolder;
        } else if (it->is_regular_file(ignore)) {
            e.attr = kAttrFile;
            e.size = static_cast<std::uint32_t>(it->file_size(ignore));
        } else {
            continue;
        }
        e.time = file_time(it->path());
        out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(), [](const DirEntry &a, const DirEntry &b) { return a.name < b.name; });
    return out;
}

// Clusters of 1024 bytes that a folder and everything below it take, counted as MCMAN's free space shows it (card=watch, a format
// and a save: 8000 free on the empty card, 7998 after the folder is made, 7996 with a file of 4 bytes in it, 7810 with icon.sys and
// the three icons, 7765 with the save): a file takes its bytes rounded up; a folder takes one cluster for every two entries, "." and
// ".." included; the top folder's first cluster is not counted.
std::int64_t used_clusters(const std::vector<std::string> &parts) {
    const std::vector<DirEntry> entries = list_folder(parts);
    std::int64_t total = (static_cast<std::int64_t>(entries.size()) + 3) / 2 - (parts.empty() ? 1 : 0);
    for (const DirEntry &e : entries) {
        std::vector<std::string> below = parts;
        below.push_back(e.name);
        if (e.attr == kAttrFolder) total += used_clusters(below);
        else total += (static_cast<std::int64_t>(e.size) + 1023) / 1024;
    }
    return total;
}

// what is on the card, as one number: names, sizes and bytes of every file
std::uint64_t folder_identity(const std::vector<std::string> &parts, std::uint64_t h = 0xCBF29CE484222325ull) {
    for (const DirEntry &e : list_folder(parts)) {
        std::vector<std::string> below = parts;
        below.push_back(e.name);
        h = fnv(reinterpret_cast<const std::uint8_t *>(e.name.data()), e.name.size() + 1, h);
        if (e.attr == kAttrFolder) {
            h = folder_identity(below, h);
        } else {
            std::vector<std::uint8_t> bytes;
            read_file(host(below), bytes);
            h = fnv(bytes.data(), bytes.size(), h);
        }
    }
    return h;
}

bool make_folders(const fs::path &p) {
    std::error_code error;
    fs::create_directories(p, error);
    return fs::is_directory(p, error);
}

// The game deletes its save before it writes the new one. A deleted file is therefore only set aside, under a name the game is not
// shown, until the new one is on the disk: if that cannot be written (the disk is full, the folder is write-protected) the old save
// comes back instead of being lost.
fs::path aside(const fs::path &file) { return os::path(os::utf8(file) + ".old.tmp"); }

// The file set aside comes back, unless there is one with something in it in its place.
bool bring_back(const fs::path &file) {
    std::error_code error;
    if (!fs::exists(aside(file), error)) return false;
    if (fs::exists(file, error) && fs::file_size(file, error) != 0) return false;
    if (!os::move_replacing(os::utf8(aside(file)), os::utf8(file))) return false;
    std::fprintf(stderr, "[card] %s is again as it was before the game deleted it\n", file.generic_string().c_str());
    return true;
}

// after a run that ended between the two (the program was killed, the power went)
void bring_back_all() {
    std::vector<fs::path> files;
    std::error_code error;
    for (fs::recursive_directory_iterator it(os::path(g_root), error), end; !error && it != end; it.increment(error)) {
        const std::string name = os::utf8(it->path());
        if (name.size() > 8 && name.compare(name.size() - 8, 8, ".old.tmp") == 0) files.push_back(os::path(name.substr(0, name.size() - 8)));
    }
    for (const fs::path &file : files) bring_back(file);
}

// a file of the card is replaced whole (os::replace_file: the old one or the new one, never a half)
bool commit(Handle &h) {
    if (!h.dirty) return true;
    if (snapshot::speculating()) return true;  // a prediction is thrown away; the real frame writes
    const fs::path file = host(h.parts);
    std::string why;
    if (!make_folders(file.parent_path()) || !os::replace_file(os::utf8(file), h.data.data(), h.data.size(), &why)) {
        std::fprintf(stderr, "[card] cannot write %s: %s. The save is NOT on the disk.\n", os::utf8(file).c_str(), why.empty() ? "the folder cannot be made" : why.c_str());
        bring_back(file);
        return false;
    }
    h.dirty = false;
    std::error_code error;
    fs::remove(aside(file), error);
    ++g_counts.files_written;
    g_counts.bytes_written += h.data.size();
    std::fprintf(stderr, "[card] frame %llu: wrote %s (%zu bytes)\n", static_cast<unsigned long long>(frames_run()), file.generic_string().c_str(), h.data.size());
    return true;
}

// ------------------------------------------------------------------------------------------------- import from a card image

std::string imported_list_file() { return g_root + ".imported.txt"; }

bool copy_out(const iop::mcfs::Card &card, const std::string &from, const fs::path &to, std::size_t &files, std::size_t &bytes, std::string &why) {
    std::vector<iop::mcfs::Entry> entries;
    if (!card.list(from, entries, why)) return false;
    if (!make_folders(to)) {
        why = "cannot make the folder " + os::utf8(to);
        return false;
    }
    for (const iop::mcfs::Entry &e : entries) {
        const fs::path target = to / os::path(encode(e.name));
        if (e.folder()) {
            if (!copy_out(card, from + "/" + e.name, target, files, bytes, why)) return false;
            continue;
        }
        std::vector<std::uint8_t> data;
        if (!card.read(from + "/" + e.name, data, why)) return false;
        if (!os::replace_file(os::utf8(target), data.data(), data.size(), &why)) return false;
        ++files;
        bytes += data.size();
    }
    return true;
}

// Takes the folders of a card image that the save folder does not have and has not been given before from the same image.
void import_image(const std::string &image, bool asked) {
    std::vector<std::uint8_t> data;
    std::error_code error;
    if (image.empty() || !fs::is_regular_file(os::path(image), error) || !read_file(os::path(image), data)) {
        if (asked) std::fprintf(stderr, "[card] import: cannot read %s\n", image.c_str());
        return;
    }
    const iop::mcfs::Card card(data.data(), data.size());
    if (!card.ok()) {
        // a new card image (all 0xFF) is the usual case: nothing to take
        if (asked) std::fprintf(stderr, "[card] import: %s has no saves to take: %s\n", image.c_str(), card.problem().c_str());
        return;
    }
    std::vector<iop::mcfs::Entry> top;
    std::string why;
    if (!card.list("/", top, why)) {
        std::fprintf(stderr, "[card] import: %s cannot be read as a card: %s. Nothing was taken from it.\n", image.c_str(), why.c_str());
        return;
    }
    char id[20];
    std::snprintf(id, sizeof id, "%016llX", static_cast<unsigned long long>(fnv(data.data(), data.size())));
    // "<image hash> <name>" a line: what was taken before
    std::vector<std::string> before;
    {
        std::ifstream in(os::path(imported_list_file()));
        for (std::string line; std::getline(in, line);) before.push_back(line);
    }
    for (const iop::mcfs::Entry &e : top) {
        const std::string line = std::string(id) + " " + e.name;
        const fs::path target = os::path(g_root) / os::path(encode(e.name));
        if (fs::exists(target, error)) {
            if (std::find(before.begin(), before.end(), line) == before.end())
                std::fprintf(stderr, "[card] import: %s has \"%s\", and so has the save folder (%s): the save folder's is kept, the image's is not taken\n", image.c_str(),
                             e.name.c_str(), (g_root + "/" + encode(e.name)).c_str());
            continue;
        }
        if (std::find(before.begin(), before.end(), line) != before.end()) continue;  // taken before and deleted since, in the game or by hand
        std::size_t files = 0, bytes = 0;
        bool ok;
        if (e.folder()) {
            // into a folder beside it first, so a copy that fails half way leaves nothing that looks like a save
            const fs::path temp = os::path(g_root) / os::path(encode(e.name) + ".importing.tmp");
            fs::remove_all(temp, error);
            ok = copy_out(card, "/" + e.name, temp, files, bytes, why);
            if (ok) {
                fs::rename(temp, target, error);
                ok = !error;
                if (!ok) why = "cannot rename " + os::utf8(temp);
            }
            if (!ok) fs::remove_all(temp, error);
        } else {
            std::vector<std::uint8_t> bytes_of;
            ok = card.read("/" + e.name, bytes_of, why) && make_folders(os::path(g_root)) && os::replace_file(os::utf8(target), bytes_of.data(), bytes_of.size(), &why);
            files = 1;
            bytes = bytes_of.size();
        }
        if (!ok) {
            std::fprintf(stderr, "[card] import: \"%s\" of %s was NOT taken: %s\n", e.name.c_str(), image.c_str(), why.c_str());
            continue;
        }
        std::fprintf(stderr, "[card] import: took \"%s\" from the card image %s into %s (%zu files, %zu bytes). The image is not changed.\n", e.name.c_str(), image.c_str(),
                     (g_root + "/" + encode(e.name)).c_str(), files, bytes);
        std::FILE *f = os::open(imported_list_file(), "ab");
        if (f) {
            std::fprintf(f, "%s\n", line.c_str());
            std::fclose(f);
        }
    }
}

// ------------------------------------------------------------------------------------------------- the trace (watch and PS2_CARD_LOG)

// The call that is under way: its arguments, kept where it begins and printed with the answer where sceMcSync gives it.
struct Running {
    const char *name = "";
    std::uint32_t a[6] = {};
    std::string path;        // the name it was given, if it has one
    std::uint64_t data = 0;  // sceMcWrite: the bytes written
    std::uint32_t sync_cmd = 0;
} g_running;

void note(Cpu &c, const char *name, int path_arg = -1) {
    if (!g_log) return;
    g_running = Running{};
    g_running.name = name;
    for (int i = 0; i < 6; ++i) g_running.a[i] = arg(c, i);
    if (path_arg >= 0) g_running.path = text(arg(c, path_arg));
}

void print_time(std::uint32_t at) {
    std::fprintf(stderr, "%04u-%02u-%02u %02u:%02u:%02u", ld16(at + 6u), ld8(at + 5u), ld8(at + 4u), ld8(at + 3u), ld8(at + 2u), ld8(at + 1u));
}

// One line for an answered call. `cmd` is the call's number, `value` the answer.
void print_answer(std::uint32_t cmd, std::int32_t value) {
    if (!g_log || snapshot::speculating()) return;
    const Running &r = g_running;
    std::fprintf(stderr, "[card] frame %llu %s ", static_cast<unsigned long long>(frames_run()), g_native ? "native" : "libmc");
    switch (cmd) {
    case kGetInfo:
        std::fprintf(stderr, "sceMcGetInfo(%d, %d) = %d", r.a[0], r.a[1], value);
        if (r.a[2]) std::fprintf(stderr, " type %d", static_cast<std::int32_t>(ld32(r.a[2])));
        if (r.a[3]) std::fprintf(stderr, " free %d", static_cast<std::int32_t>(ld32(r.a[3])));
        if (r.a[4]) std::fprintf(stderr, " format %d", static_cast<std::int32_t>(ld32(r.a[4])));
        break;
    case kOpen: std::fprintf(stderr, "sceMcOpen(%d, %d, \"%s\", 0x%X) = %d", r.a[0], r.a[1], r.path.c_str(), r.a[3], value); break;
    case kMkdir: std::fprintf(stderr, "sceMcMkdir(%d, %d, \"%s\") = %d", r.a[0], r.a[1], r.path.c_str(), value); break;
    case kClose: std::fprintf(stderr, "sceMcClose(%d) = %d", r.a[0], value); break;
    case kFlush: std::fprintf(stderr, "sceMcFlush(%d) = %d", r.a[0], value); break;
    case kSeek: std::fprintf(stderr, "sceMcSeek(%d, %d, %d) = %d", r.a[0], static_cast<std::int32_t>(r.a[1]), r.a[2], value); break;
    case kRead:
        std::fprintf(stderr, "sceMcRead(%d, 0x%08X, %d) = %d", r.a[0], r.a[1], r.a[2], value);
        if (value > 0) std::fprintf(stderr, " bytes %016llX", static_cast<unsigned long long>(fnv_guest(r.a[1], static_cast<std::uint32_t>(value))));
        break;
    case kWrite: std::fprintf(stderr, "sceMcWrite(%d, 0x%08X, %d) = %d bytes %016llX", r.a[0], r.a[1], r.a[2], value, static_cast<unsigned long long>(r.data)); break;
    case kChdir:
        std::fprintf(stderr, "sceMcChdir(%d, %d, \"%s\") = %d", r.a[0], r.a[1], r.path.c_str(), value);
        if (r.a[3]) std::fprintf(stderr, " was in \"%s\"", text(r.a[3]).c_str());
        break;
    case kGetDir:
        std::fprintf(stderr, "sceMcGetDir(%d, %d, \"%s\", %d, %d) = %d", r.a[0], r.a[1], r.path.c_str(), r.a[3], static_cast<std::int32_t>(r.a[4]), value);
        for (std::int32_t i = 0; i < value && i < 32 && static_cast<std::int32_t>(r.a[4]) > 0; ++i) {
            const std::uint32_t e = r.a[5] + static_cast<std::uint32_t>(i) * kEntryBytes;
            std::fprintf(stderr, "\n[card]     \"%s\" attr %04X size %u", text(e + 32u, 32).c_str(), ld16(e + 20u), ld32(e + 16u));
            if (g_watch) {  // the dates differ from run to run on the native path (they are the files' own)
                std::fprintf(stderr, " created ");
                print_time(e);
                std::fprintf(stderr, " modified ");
                print_time(e + 8u);
            }
        }
        break;
    case kDelete: std::fprintf(stderr, "sceMcDelete(%d, %d, \"%s\") = %d", r.a[0], r.a[1], r.path.c_str(), value); break;
    case kFormat: std::fprintf(stderr, "sceMcFormat(%d, %d) = %d", r.a[0], r.a[1], value); break;
    case kUnformat: std::fprintf(stderr, "sceMcUnformat(%d, %d) = %d", r.a[0], r.a[1], value); break;
    default: std::fprintf(stderr, "call %u %s(%X, %X, %X, %X) = %d", cmd, r.name, r.a[0], r.a[1], r.a[2], r.a[3], value); break;
    }
    std::fputc('\n', stderr);
}

// ------------------------------------------------------------------------------------------------- the calls, natively

bool card_there(std::uint32_t port, std::uint32_t slot) { return port == 0 && slot == 0; }

// The call is done: its number and its answer go where libmc keeps them, for sceMcSync.
bool answer(Cpu &c, std::uint32_t cmd, std::int32_t value) {
    st32(kCmd, cmd);
    st32(kResult, static_cast<std::uint32_t>(value));
    g_state.ready_at = frames_run() + g_delay;
    g_state.foreign = false;
    ++g_counts.calls;
    result(c, 0);  // "the request was sent"
    return true;
}

// libmc refuses a call while another is under way (-200 from its semaphore); so does this
bool busy(Cpu &c) {
    if (!ld32(kCmd)) return false;
    result(c, -200);
    return true;
}

Handle *handle(std::uint32_t fd) { return fd < kHandles && g_state.handles[fd].used ? &g_state.handles[fd] : nullptr; }

bool mc_init(Cpu &c) {
    if (!g_native) return false;
    st32(kCmd, 0);
    result(c, 0);
    return true;
}

bool mc_get_slot_max(Cpu &c) {
    if (!g_native) return false;
    result(c, arg(c, 0) < 2u ? 1 : kNoCard);  // one slot a port: no multitap
    return true;
}

bool mc_get_info(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcGetInfo");
    const std::uint32_t port = arg(c, 0), slot = arg(c, 1), type = arg(c, 2), free = arg(c, 3), format = arg(c, 4);
    if (!card_there(port, slot)) {
        if (type) st32(type, 0);
        if (free) st32(free, 0);
        if (format) st32(format, 0);
        return answer(c, kGetInfo, kNoCard);
    }
    if (type) st32(type, 2);  // a PS2 card
    if (free) st32(free, static_cast<std::uint32_t>(std::max<std::int64_t>(0, kEmptyCardClusters - used_clusters({}))));
    if (format) st32(format, 1);
    const bool changed = g_state.changed;
    g_state.changed = false;
    return answer(c, kGetInfo, changed ? kChangedCard : kOk);
}

std::int32_t open_file(const std::string &name, std::uint32_t flags) {
    const std::vector<std::string> parts = resolve(name);
    if (parts.empty()) return kNoEntry;
    std::vector<std::string> parent = parts;
    parent.pop_back();
    if (!is_folder(parent) || is_folder(parts)) return kNoEntry;
    const bool there = is_file(parts), create = (flags & 0x200u) != 0;
    if (!there && !create) return kNoEntry;
    int fd = 0;
    while (fd < kHandles && g_state.handles[fd].used) ++fd;
    if (fd == kHandles) return kNoHandle;
    Handle &h = g_state.handles[fd];
    h = Handle{};
    h.used = true;
    h.readable = (flags & 1u) != 0;
    h.writable = (flags & 2u) != 0;
    h.parts = parts;
    if (create) {
        // a new, empty file. One that was there keeps its old bytes on the disk until this one is closed.
        h.dirty = true;
        if (!there && !snapshot::speculating()) {
            const fs::path file = host(parts);
            if (make_folders(file.parent_path())) {
                std::FILE *f = os::open(os::utf8(file), "wb");
                if (f) std::fclose(f);
            }
        }
    } else if (!read_file(host(parts), h.data)) {
        h = Handle{};
        return kNoEntry;
    } else {
        ++g_counts.files_read;
    }
    return fd;
}

bool mc_open(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcOpen", 2);
    const std::string name = text(arg(c, 2));
    if (name.empty()) {
        result(c, -210);
        return true;
    }
    return answer(c, kOpen, card_there(arg(c, 0), arg(c, 1)) ? open_file(name, arg(c, 3)) : kNoCard);
}

bool mc_mkdir(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcMkdir", 2);
    const std::string name = text(arg(c, 2));
    if (name.empty()) {
        result(c, -210);
        return true;
    }
    std::int32_t value = kNoCard;
    if (card_there(arg(c, 0), arg(c, 1))) {
        const std::vector<std::string> parts = resolve(name);
        std::vector<std::string> parent = parts;
        if (!parent.empty()) parent.pop_back();
        std::error_code error;
        if (parts.empty() || !is_folder(parent) || fs::exists(host(parts), error)) value = kNoEntry;  // MCMAN's answer for a folder that is there
        else if (snapshot::speculating() || make_folders(host(parts))) value = kOk;
        else value = kDenied;
    }
    return answer(c, kMkdir, value);
}

bool mc_close(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcClose");
    Handle *h = handle(arg(c, 0));
    std::int32_t value = kDenied;
    if (h) {
        value = commit(*h) ? kOk : kDenied;
        *h = Handle{};
    }
    return answer(c, kClose, value);
}

bool mc_flush(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcFlush");
    Handle *h = handle(arg(c, 0));
    return answer(c, kFlush, h ? (commit(*h) ? kOk : kDenied) : kDenied);
}

bool mc_seek(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcSeek");
    Handle *h = handle(arg(c, 0));
    std::int32_t value = kDenied;
    if (h) {
        const std::int64_t offset = static_cast<std::int32_t>(arg(c, 1));
        const std::int64_t base = arg(c, 2) == 0 ? 0 : arg(c, 2) == 1 ? h->pos : static_cast<std::int64_t>(h->data.size());
        h->pos = static_cast<std::uint32_t>(std::clamp<std::int64_t>(base + offset, 0, static_cast<std::int64_t>(h->data.size())));
        value = static_cast<std::int32_t>(h->pos);
    }
    return answer(c, kSeek, value);
}

bool mc_read(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcRead");
    Handle *h = handle(arg(c, 0));
    const std::uint32_t to = arg(c, 1), size = arg(c, 2);
    std::int32_t value = kDenied;
    if (h && h->readable) {
        const std::uint32_t count = static_cast<std::uint32_t>(std::min<std::size_t>(size, h->data.size() - std::min<std::size_t>(h->pos, h->data.size())));
        for (std::uint32_t i = 0; i < count; ++i) st8(to + i, h->data[h->pos + i]);
        h->pos += count;
        value = static_cast<std::int32_t>(count);
        g_counts.bytes_read += count;
    }
    return answer(c, kRead, value);
}

bool mc_write(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcWrite");
    Handle *h = handle(arg(c, 0));
    const std::uint32_t from = arg(c, 1), size = arg(c, 2);
    if (g_log) g_running.data = fnv_guest(from, size);
    std::int32_t value = kDenied;
    if (h && h->writable && size <= 0x1000000u) {
        if (h->data.size() < std::size_t{h->pos} + size) h->data.resize(std::size_t{h->pos} + size);
        for (std::uint32_t i = 0; i < size; ++i) h->data[h->pos + i] = ld8(from + i);
        h->pos += size;
        h->dirty = true;
        value = static_cast<std::int32_t>(size);
    }
    return answer(c, kWrite, value);
}

// '*' stands for any run of characters, '?' for one
bool matches(const char *pattern, const char *name) {
    for (; *pattern; ++pattern, ++name) {
        if (*pattern == '*') {
            for (const char *rest = name;; ++rest) {
                if (matches(pattern + 1, rest)) return true;
                if (!*rest) return false;
            }
        }
        if (!*name || (*pattern != '?' && *pattern != *name)) return false;
    }
    return !*name;
}

void put_time(std::uint32_t at, std::int64_t seconds) {
    const std::time_t t = static_cast<std::time_t>(seconds);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    st8(at, 0);
    st8(at + 1u, static_cast<std::uint8_t>(tm.tm_sec));
    st8(at + 2u, static_cast<std::uint8_t>(tm.tm_min));
    st8(at + 3u, static_cast<std::uint8_t>(tm.tm_hour));
    st8(at + 4u, static_cast<std::uint8_t>(tm.tm_mday));
    st8(at + 5u, static_cast<std::uint8_t>(tm.tm_mon + 1));
    st16(at + 6u, static_cast<std::uint16_t>(tm.tm_year + 1900));
}

bool mc_get_dir(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcGetDir", 2);
    const std::string name = text(arg(c, 2));
    const std::uint32_t mode = arg(c, 3), table = arg(c, 5);
    const std::int32_t max = static_cast<std::int32_t>(arg(c, 4));
    if (name.empty()) {
        result(c, -210);
        return true;
    }
    if (!card_there(arg(c, 0), arg(c, 1))) return answer(c, kGetDir, kNoCard);
    if (mode == 0) {
        // the folder is everything up to the last '/', the rest is the pattern
        const std::size_t cut = name.find_last_of('/');
        const std::string folder = cut == std::string::npos ? "" : cut == 0 ? "/" : name.substr(0, cut);
        const std::string pattern = cut == std::string::npos ? name : name.substr(cut + 1);
        const std::vector<std::string> parts = resolve(folder);
        g_state.listing.clear();
        g_state.listing_pos = 0;
        if (!is_folder(parts)) return answer(c, kGetDir, kNoEntry);
        std::vector<DirEntry> all;
        std::error_code error;
        const std::int64_t own = parts.empty() ? 0 : file_time(host(parts));
        all.push_back({".", kAttrFolder, 0, own});
        all.push_back({"..", kAttrFolder, 0, own});
        if (fs::is_directory(host(parts), error))
            for (DirEntry &e : list_folder(parts)) all.push_back(std::move(e));
        for (DirEntry &e : all)
            if (matches(pattern.c_str(), e.name.c_str())) g_state.listing.push_back(std::move(e));
    }
    // `max` entries at most go into the table; the game also asks with max -1 and no table, just to count (is this file there?)
    std::int32_t count = 0;
    while ((max < 0 || count < max) && g_state.listing_pos < g_state.listing.size()) {
        const DirEntry &e = g_state.listing[g_state.listing_pos++];
        const std::uint32_t at = table + static_cast<std::uint32_t>(count) * kEntryBytes;
        ++count;
        if (max < 0 || !table) continue;
        for (std::uint32_t i = 0; i < kEntryBytes; i += 4) st32(at + i, 0);
        put_time(at, e.time);
        put_time(at + 8u, e.time);
        st32(at + 16u, e.size);
        st16(at + 20u, e.attr);
        for (std::size_t i = 0; i < e.name.size() && i < 31; ++i) st8(at + 32u + static_cast<std::uint32_t>(i), static_cast<std::uint8_t>(e.name[i]));
    }
    return answer(c, kGetDir, count);
}

bool mc_chdir(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcChdir", 2);
    const std::string name = text(arg(c, 2));
    const std::uint32_t was = arg(c, 3);
    if (name.empty()) {
        result(c, -210);
        return true;
    }
    if (!card_there(arg(c, 0), arg(c, 1))) return answer(c, kChdir, kNoCard);
    // the folder the game was in goes back in the buffer it gave
    if (was) {
        const std::string before = shown(g_state.cwd);
        for (std::size_t i = 0; i <= before.size() && i < 1023; ++i) st8(was + static_cast<std::uint32_t>(i), i < before.size() ? static_cast<std::uint8_t>(before[i]) : 0);
    }
    const std::vector<std::string> parts = resolve(name);
    if (!is_folder(parts)) return answer(c, kChdir, kNoEntry);
    g_state.cwd = parts;
    return answer(c, kChdir, kOk);
}

bool mc_delete(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcDelete", 2);
    const std::string name = text(arg(c, 2));
    if (name.empty()) {
        result(c, -210);
        return true;
    }
    std::int32_t value = kNoCard;
    if (card_there(arg(c, 0), arg(c, 1))) {
        const std::vector<std::string> parts = resolve(name);
        std::error_code error;
        if (parts.empty() || !fs::exists(host(parts), error)) value = kNoEntry;
        else if (is_folder(parts) && !list_folder(parts).empty()) value = kNotEmpty;
        else if (snapshot::speculating()) value = kOk;
        else {
            const fs::path what = host(parts);
            if (is_folder(parts)) {
                for (fs::directory_iterator it(what, error), end; !error && it != end; it.increment(error)) {  // what the game was not shown
                    std::error_code ignore;
                    fs::remove(it->path(), ignore);
                }
                value = fs::remove(what, error) && !error ? kOk : kDenied;
            } else {
                value = os::move_replacing(os::utf8(what), os::utf8(aside(what))) ? kOk : kDenied;
            }
            std::fprintf(stderr, "[card] frame %llu: the game deleted %s%s\n", static_cast<unsigned long long>(frames_run()), host(parts).generic_string().c_str(), value == kOk ? "" : " (it could not be removed)");
        }
    }
    return answer(c, kDelete, value);
}

bool mc_format(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcFormat");
    if (card_there(arg(c, 0), arg(c, 1)) && !snapshot::speculating())
        std::fprintf(stderr, "[card] frame %llu: the game asked to format the card. A save folder needs no format: nothing was erased.\n", static_cast<unsigned long long>(frames_run()));
    return answer(c, kFormat, card_there(arg(c, 0), arg(c, 1)) ? kOk : kNoCard);
}

bool mc_unformat(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcUnformat");
    return answer(c, kUnformat, card_there(arg(c, 0), arg(c, 1)) ? kOk : kNoCard);
}

bool mc_rename(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcRename", 2);
    const std::string from = text(arg(c, 2)), to = text(arg(c, 3));
    if (from.empty() || to.empty()) {
        result(c, -210);
        return true;
    }
    std::int32_t value = kNoCard;
    if (card_there(arg(c, 0), arg(c, 1))) {
        const std::vector<std::string> parts = resolve(from);
        std::vector<std::string> target = parts;
        std::error_code error;
        if (parts.empty() || !fs::exists(host(parts), error)) value = kNoEntry;
        else {
            target.back() = to;
            if (fs::exists(host(target), error)) value = kNoEntry;
            else if (snapshot::speculating()) value = kOk;
            else {
                fs::rename(host(parts), host(target), error);
                value = error ? kDenied : kOk;
            }
        }
    }
    return answer(c, kRename, value);
}

// calls nothing in the game reaches (no call to them in the program): answered so that none of them ever waits for MCSERV
bool mc_set_info(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcSetFileInfo", 2);
    return answer(c, kSetInfo, card_there(arg(c, 0), arg(c, 1)) ? (fs::exists(host(resolve(text(arg(c, 2))))) ? kOk : kNoEntry) : kNoCard);
}

bool mc_ent_space(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcGetEntSpace", 2);
    return answer(c, kEntSpace, card_there(arg(c, 0), arg(c, 1)) ? 1000 : kNoCard);  // room for more entries in that folder
}

bool mc_priority(Cpu &c) {
    if (!g_native) return false;
    if (busy(c)) return true;
    note(c, "sceMcChangeThreadPriority");
    return answer(c, kPriority, kOk);
}

bool mc_call_35(Cpu &c) {
    if (!g_native) return false;
    result(c, 0);
    return true;
}

// sceMcSync(mode, *cmd, *result): 1 = the call is done (its number and answer are given), 0 = not yet (mode 1 only), -1 = no call
bool mc_sync(Cpu &c) {
    if (g_log) g_running.sync_cmd = ld32(kCmd);
    if (!g_native) return false;
    const std::uint32_t mode = arg(c, 0), cmd_out = arg(c, 1), result_out = arg(c, 2);
    const std::uint32_t cmd = ld32(kCmd);
    if (!cmd) {
        result(c, -1);
        return true;
    }
    if (g_state.foreign) return false;  // sent to MCSERV by the game's own libmc before a state was loaded: that code takes the answer
    ++g_counts.syncs;
    if (cmd_out) st32(cmd_out, cmd);
    if (mode != 0 && frames_run() < g_state.ready_at) {
        ++g_counts.not_ready;
        result(c, 0);
        return true;
    }
    const std::int32_t value = static_cast<std::int32_t>(ld32(kResult));
    st32(kCmd, 0);
    if (result_out) st32(result_out, static_cast<std::uint32_t>(value));
    print_answer(cmd, value);
    result(c, 1);
    return true;
}

// ------------------------------------------------------------------------------------------------- watch mode

// Where the game's own code begins a call: its arguments are kept (g_running), then the game's code runs.
#define WATCHED(function, name, path_arg)                                                  \
    bool watch_##function(Cpu &c) {                                                        \
        if (g_watch) {                                                                     \
            note(c, name, path_arg);                                                       \
            if (std::strcmp(name, "sceMcWrite") == 0) g_running.data = fnv_guest(arg(c, 1), arg(c, 2)); \
        }                                                                                  \
        return function(c);                                                                \
    }

WATCHED(mc_get_info, "sceMcGetInfo", -1)
WATCHED(mc_open, "sceMcOpen", 2)
WATCHED(mc_close, "sceMcClose", -1)
WATCHED(mc_flush, "sceMcFlush", -1)
WATCHED(mc_seek, "sceMcSeek", -1)
WATCHED(mc_read, "sceMcRead", -1)
WATCHED(mc_write, "sceMcWrite", -1)
WATCHED(mc_get_dir, "sceMcGetDir", 2)
WATCHED(mc_chdir, "sceMcChdir", 2)
WATCHED(mc_delete, "sceMcDelete", 2)
WATCHED(mc_format, "sceMcFormat", -1)
WATCHED(mc_unformat, "sceMcUnformat", -1)
WATCHED(mc_rename, "sceMcRename", 2)
WATCHED(mc_set_info, "sceMcSetFileInfo", 2)
WATCHED(mc_ent_space, "sceMcGetEntSpace", 2)
WATCHED(mc_priority, "sceMcChangeThreadPriority", -1)

// sceMcMkdir calls sceMcOpen in the game's code, which notes the arguments again: nothing to keep here
bool watch_mc_mkdir(Cpu &c) { return mc_mkdir(c); }

std::uint64_t g_watch_waits = 0;

// where sceMcSync returns in the game's own code: v0 is its answer
bool sync_returns(Cpu &c) {
    if (!g_watch || snapshot::speculating()) return false;
    const std::int32_t v0 = static_cast<std::int32_t>(c.r[2].w[0]);
    if (v0 == 0) ++g_watch_waits;
    if (v0 != 1 || !g_running.sync_cmd) return false;
    if (g_watch_waits) std::fprintf(stderr, "[card] frame %llu libmc: sceMcSync said \"not yet\" %llu times before this answer\n", static_cast<unsigned long long>(frames_run()), static_cast<unsigned long long>(g_watch_waits));
    g_watch_waits = 0;
    print_answer(g_running.sync_cmd, static_cast<std::int32_t>(ld32(kResult)));
    return false;
}

bool init_returns(Cpu &c) {
    if (g_watch && !snapshot::speculating()) std::fprintf(stderr, "[card] frame %llu libmc sceMcInit() = %d\n", static_cast<unsigned long long>(frames_run()), static_cast<std::int32_t>(c.r[2].w[0]));
    return false;
}

std::uint32_t g_slot_max_port = 0;
bool watch_mc_get_slot_max(Cpu &c) {
    g_slot_max_port = arg(c, 0);
    return mc_get_slot_max(c);
}
bool slot_max_returns(Cpu &c) {
    if (g_watch && !snapshot::speculating())
        std::fprintf(stderr, "[card] frame %llu libmc sceMcGetSlotMax(%d) = %d\n", static_cast<unsigned long long>(frames_run()), g_slot_max_port, static_cast<std::int32_t>(c.r[2].w[0]));
    return false;
}

// ------------------------------------------------------------------------------------------------- start, modules, exit

bool g_installed = false;

std::string upper_name(const std::string &path) {
    std::size_t start = path.find_last_of("\\/:");
    start = start == std::string::npos ? 0 : start + 1;
    std::string name = path.substr(start, path.find(';', start) - start);
    for (char &ch : name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return name;
}

void report() {
    if (!g_counts.calls) return;
    std::fprintf(stderr, "[card] native memory card: %llu calls from the game, sceMcSync asked %llu times and was told \"not yet\" %llu times; %llu files read (%llu bytes handed to the game), %llu files written (%llu bytes); folder %s\n",
                 static_cast<unsigned long long>(g_counts.calls), static_cast<unsigned long long>(g_counts.syncs), static_cast<unsigned long long>(g_counts.not_ready),
                 static_cast<unsigned long long>(g_counts.files_read), static_cast<unsigned long long>(g_counts.bytes_read), static_cast<unsigned long long>(g_counts.files_written),
                 static_cast<unsigned long long>(g_counts.bytes_written), g_root.c_str());
}

void find_folder() {
    g_saves = os::env("PS2_NATIVE_SAVES");
    if (g_saves.empty()) {
        const std::string game = native::game_dir();
        g_saves = game.empty() ? std::string("saves") : os::utf8(os::path(game) / "saves");
    }
    for (char &ch : g_saves)
        if (ch == '\\') ch = '/';
    while (g_saves.size() > 1 && g_saves.back() == '/') g_saves.pop_back();
    g_root = g_saves + "/card1";
}

// the card is answered here from now on
void go_native() {
    find_folder();
    g_native = true;
    if (!g_installed) {
        g_installed = true;
        // MCMAN and MCSERV are not loaded while the card is native; the EE is told they loaded
        sif::add_module_filter([](const std::string &path) {
            if (!g_native) return false;
            const std::string name = upper_name(path);
            return name == "MCMAN.IRX" || name == "MCSERV.IRX";
        });
        os::at_exit(report);
    }
}

bool start(const std::string &mode) {
    g_log = os::env("PS2_CARD_LOG") == "1";
    g_watch = false;
    g_delay = 0;
    if (mode == "watch") {
        g_watch = g_log = true;
        std::fprintf(stderr, "[card] watch: the game's own libmc, MCSERV and MCMAN do the work, every answer is printed\n");
        return true;
    }
    if (mode.rfind("delay", 0) == 0) {
        g_delay = mode.size() > 6 && mode[5] == ':' ? static_cast<std::uint32_t>(std::strtoul(mode.c_str() + 6, nullptr, 10)) : 2;
    } else if (!mode.empty()) {
        std::fprintf(stderr, "[native] card: PS2_NATIVE=card=%s is not a mode (watch, delay and delay:N are)\n", mode.c_str());
        return false;
    }
    go_native();
    g_state = State{};
    std::error_code error;
    const bool there = fs::is_directory(os::path(g_root), error);
    std::fprintf(stderr, "[card] native memory card: slot 1 is the folder %s%s; MCMAN.IRX and MCSERV.IRX are not loaded%s\n", g_root.c_str(),
                 there ? "" : " (not there yet: an empty card; the first save makes it)", g_delay ? "; answers are held back (card=delay)" : "");
    if (!snapshot::speculating()) {
        bring_back_all();
        const std::string asked = os::env("PS2_NATIVE_CARD_IMPORT");
        if (!asked.empty()) import_image(asked, true);
        import_image(g_options.memcard_path, false);
    }
    return true;
}

// ------------------------------------------------------------------------------------------------- save states

constexpr std::uint32_t kStateVersion = 1;

struct Writer {
    std::vector<std::uint8_t> &out;
    template <typename T> void pod(const T &v) { out.insert(out.end(), reinterpret_cast<const std::uint8_t *>(&v), reinterpret_cast<const std::uint8_t *>(&v) + sizeof v); }
    void bytes(const void *data, std::size_t size) {
        pod(static_cast<std::uint32_t>(size));
        out.insert(out.end(), static_cast<const std::uint8_t *>(data), static_cast<const std::uint8_t *>(data) + size);
    }
    void str(const std::string &s) { bytes(s.data(), s.size()); }
    void strs(const std::vector<std::string> &list) {
        pod(static_cast<std::uint32_t>(list.size()));
        for (const std::string &s : list) str(s);
    }
};

struct Reader {
    const std::uint8_t *at, *end;
    bool ok = true;
    template <typename T> void pod(T &v) {
        if (!ok || static_cast<std::size_t>(end - at) < sizeof v) { ok = false; return; }
        std::memcpy(&v, at, sizeof v);
        at += sizeof v;
    }
    void bytes(std::vector<std::uint8_t> &out) {
        std::uint32_t size = 0;
        pod(size);
        if (!ok || static_cast<std::size_t>(end - at) < size) { ok = false; return; }
        out.assign(at, at + size);
        at += size;
    }
    void str(std::string &s) {
        std::vector<std::uint8_t> b;
        bytes(b);
        s.assign(b.begin(), b.end());
    }
    void strs(std::vector<std::string> &list) {
        std::uint32_t count = 0;
        pod(count);
        list.clear();
        for (std::uint32_t i = 0; ok && i < count; ++i) {
            list.emplace_back();
            str(list.back());
        }
    }
};

// what the old path's card holds, as one number (0: no card in the slot)
std::uint64_t image_identity() {
    std::vector<std::uint8_t> image;
    if (!iop::sio2::card_image(image, true)) return 0;
    return fnv(image.data(), image.size());
}

void write_state(std::vector<std::uint8_t> &out, const State &s) {
    Writer w{out};
    w.pod(static_cast<std::uint8_t>(s.changed));
    w.pod(static_cast<std::uint8_t>(s.foreign));
    const std::uint64_t wait = s.ready_at > frames_run() ? s.ready_at - frames_run() : 0;
    w.pod(wait);
    w.strs(s.cwd);
    for (const Handle &h : s.handles) {
        w.pod(static_cast<std::uint8_t>(h.used));
        w.pod(static_cast<std::uint8_t>(h.readable));
        w.pod(static_cast<std::uint8_t>(h.writable));
        w.pod(static_cast<std::uint8_t>(h.dirty));
        w.pod(h.pos);
        w.strs(h.parts);
        w.bytes(h.data.data(), h.data.size());
    }
    w.pod(static_cast<std::uint32_t>(s.listing.size()));
    for (const DirEntry &e : s.listing) {
        w.str(e.name);
        w.pod(e.attr);
        w.pod(e.size);
        w.pod(e.time);
    }
    w.pod(static_cast<std::uint64_t>(s.listing_pos));
}

bool read_state(Reader &r, State &s) {
    std::uint8_t flag = 0;
    r.pod(flag); s.changed = flag != 0;
    r.pod(flag); s.foreign = flag != 0;
    std::uint64_t wait = 0;
    r.pod(wait);
    s.ready_at = frames_run() + wait;
    r.strs(s.cwd);
    for (Handle &h : s.handles) {
        r.pod(flag); h.used = flag != 0;
        r.pod(flag); h.readable = flag != 0;
        r.pod(flag); h.writable = flag != 0;
        r.pod(flag); h.dirty = flag != 0;
        r.pod(h.pos);
        r.strs(h.parts);
        r.bytes(h.data);
    }
    std::uint32_t count = 0;
    r.pod(count);
    s.listing.clear();
    for (std::uint32_t i = 0; r.ok && i < count; ++i) {
        DirEntry e;
        r.str(e.name);
        r.pod(e.attr);
        r.pod(e.size);
        r.pod(e.time);
        s.listing.push_back(std::move(e));
    }
    std::uint64_t pos = 0;
    r.pod(pos);
    s.listing_pos = static_cast<std::size_t>(pos);
    return r.ok;
}

// The section: version, who had the card (1 this file, 0 the game's own libmc with MCSERV), what was on the card, and for 1 the State.
void state_save(std::vector<std::uint8_t> &out) {
    Writer w{out};
    w.pod(kStateVersion);
    w.pod(static_cast<std::uint8_t>(g_native ? 1 : 0));
    w.pod(g_native ? folder_identity({}) : image_identity());
    if (g_native) write_state(out, g_state);
}

void state_load(const std::uint8_t *data, std::size_t size) {
    std::uint32_t version = 0;
    std::uint8_t native_then = 0;
    std::uint64_t identity = 0;
    Reader r{data, data + size};
    if (size) {
        r.pod(version);
        r.pod(native_then);
        r.pod(identity);
    }
    const bool known = size && r.ok && version == kStateVersion;
    if (known && native_then) {
        // Saved with the native card: MCSERV and MCMAN are not in the state, so the game's own libmc has nobody to talk to. The native
        // card goes on, whatever the switch says.
        if (!g_native) {
            if (!native::activate("card")) {
                std::fprintf(stderr, "[card] WARNING: this state was saved with the native memory card and this run cannot switch it on: the game will find no memory card. Start the run without PS2_NATIVE=-card (or =0) to use this state.\n");
                return;
            }
            std::fprintf(stderr, "[card] the state was saved with the native memory card: it goes on (PS2_NATIVE has it off for a start from power-on)\n");
        }
        State loaded;
        if (!read_state(r, loaded)) {
            std::fprintf(stderr, "[card] the state's card section cannot be read: files the game had open are closed, the game is told the card was changed\n");
            loaded = State{};
        }
        g_state = std::move(loaded);
        if (identity != folder_identity({})) {
            // other saves than when the state was made: what the game still holds from the old ones must not be trusted
            g_state.changed = true;
            std::fprintf(stderr, "[card] the save folder holds other files than when this state was saved: the game is told the card was changed\n");
        }
        return;
    }
    if (g_native) {
        // Saved with the game's own libmc (or by a build without this file): its MCSERV is in the state and goes on answering what
        // was asked before the save; everything from now on is answered here, from the save folder. Which folder the game was in
        // on that card is not known here; the game is told the card was changed, so it asks again.
        const std::uint32_t under_way = ld32(kCmd);
        g_state = State{};
        g_state.foreign = under_way != 0;
        std::fprintf(stderr, "[card] the state was saved with the game's own card driver: from here on the card is the save folder %s, and the game is told the card was changed%s\n",
                     g_root.c_str(), under_way ? " (a call that was under way is finished by that driver)" : "");
        return;
    }
    // The old path on both sides. The card driver in the state trusts what it read from the card it was saved with.
    const std::uint64_t now = image_identity();
    if (!known || identity != now) {
        if (now) {
            iop::sio2::card_reinserted();
            std::fprintf(stderr, "[card] %s: the card driver is told the card was taken out and put in again\n",
                         known ? "the memory card holds other data than when this state was saved" : "this state does not say which memory card it was saved with");
        }
    }
}

State g_checkpoint;
void state_checkpoint(bool save) {
    if (!g_native) return;
    if (save) g_checkpoint = g_state;
    else g_state = g_checkpoint;
}

// libmc's code, 0x003A9228..0x003AAA20, as it is in SLUS_206.86, and the game's card manager that calls it (0x001C0150..0x001C3340)
constexpr native::Check kChecks[] = {
    {0x003A9228u, 0x000017F8u, 0xAF381CA15B44F25Dull},
    {0x001C0150u, 0x000031F0u, 0x39639F735640DC6Aull},
};

constexpr native::Hook kHooks[] = {
    {0x003A9228u, mc_init, "sceMcInit"},
    {0x003A9450u, watch_mc_priority, "sceMcChangeThreadPriority"},
    {0x003A9508u, watch_mc_get_slot_max, "sceMcGetSlotMax"},
    {0x003A95D0u, watch_mc_open, "sceMcOpen"},
    {0x003A96F8u, watch_mc_mkdir, "sceMcMkdir"},
    {0x003A9730u, watch_mc_close, "sceMcClose"},
    {0x003A97E8u, watch_mc_seek, "sceMcSeek"},
    {0x003A9950u, watch_mc_read, "sceMcRead"},
    {0x003A9A68u, watch_mc_write, "sceMcWrite"},
    {0x003A9C50u, mc_sync, "sceMcSync"},
    {0x003A9D88u, watch_mc_get_info, "sceMcGetInfo"},
    {0x003A9F08u, mc_call_35, "libmc call 0x35"},
    {0x003A9F78u, watch_mc_get_dir, "sceMcGetDir"},
    {0x003AA148u, watch_mc_chdir, "sceMcChdir"},
    {0x003AA288u, watch_mc_format, "sceMcFormat"},
    {0x003AA358u, watch_mc_delete, "sceMcDelete"},
    {0x003AA470u, watch_mc_flush, "sceMcFlush"},
    {0x003AA528u, watch_mc_set_info, "sceMcSetFileInfo"},
    {0x003AA6F0u, watch_mc_rename, "sceMcRename"},
    {0x003AA848u, watch_mc_unformat, "sceMcUnformat"},
    {0x003AA918u, watch_mc_ent_space, "sceMcGetEntSpace"},
    {0x003A93B4u, init_returns, "sceMcInit.returns"},
    {0x003A95B0u, slot_max_returns, "sceMcGetSlotMax.returns"},
    {0x003A9D0Cu, sync_returns, "sceMcSync.returns"},
};

constexpr native::Group kGroup = {"card", "Splashdown: Rides Gone Wild, SLUS-20686", true, kChecks, std::size(kChecks), kHooks, std::size(kHooks), start};
const native::Register g_register(kGroup);

constexpr native::StateHooks kState = {"card", state_save, state_load, state_checkpoint};

}

namespace sd2 {
bool card_native() { return g_native; }
}

namespace {

struct RegisterState {
    RegisterState() { native::add_state(kState); }
} g_register_state;

}
