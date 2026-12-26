// No game needed: Splashdown's native memory card (port/splashdown2/card.cpp) through the calls the game makes for a save. The game
// deletes the old save before it writes the new one, so a new one that cannot be written must bring the old one back.
//
//   ninja ps2sd2cardtest; run it with an empty folder to work in as its argument
#include "../port/splashdown2/card.cpp"

#include <iterator>

namespace {

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message); }
}

constexpr std::uint32_t kName = 0x00120000, kData = 0x00121000, kCmdOut = 0x00122000, kResultOut = 0x00122004;
const char *const kSave = "/BASLUS-20686SDRGW/BASLUS-20686SDRGW";

// one call and its sceMcSync
std::int32_t call(bool (*function)(Cpu &), std::uint32_t a2 = 0, std::uint32_t a3 = 0, std::uint32_t a0 = 0, std::uint32_t a1 = 0) {
    static Cpu c;
    c.r[4].w[0] = a0; c.r[5].w[0] = a1; c.r[6].w[0] = a2; c.r[7].w[0] = a3;
    function(c);
    c.r[4].w[0] = 0; c.r[5].w[0] = kCmdOut; c.r[6].w[0] = kResultOut;
    mc_sync(c);
    return static_cast<std::int32_t>(ld32(kResultOut));
}
void put(std::uint32_t at, const std::string &s) {
    for (std::size_t i = 0; i <= s.size(); ++i) st8(at + static_cast<std::uint32_t>(i), i < s.size() ? static_cast<std::uint8_t>(s[i]) : 0);
}
// what the game does: delete, open a new file, write, close. The answer of the close.
std::int32_t save(const std::string &bytes, bool block = false) {
    put(kName, kSave);
    call(mc_delete, kName);
    const fs::path temp = os::path(g_root + std::string(kSave) + ".tmp");
    if (block) fs::create_directories(temp);  // os::replace_file writes there first: this is a disk that takes no new file
    const std::int32_t fd = call(mc_open, kName, 0x203);
    put(kData, bytes);
    call(mc_write, static_cast<std::uint32_t>(bytes.size()), 0, static_cast<std::uint32_t>(fd), kData);
    const std::int32_t value = call(mc_close, 0, 0, static_cast<std::uint32_t>(fd));
    if (block) fs::remove_all(temp);
    return value;
}
std::string on_disk() {
    std::ifstream in(os::path(g_root + kSave), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
std::size_t files_there() {
    std::error_code error;
    return static_cast<std::size_t>(std::distance(fs::directory_iterator(os::path(g_root + "/BASLUS-20686SDRGW"), error), fs::directory_iterator()));
}

}

int main(int argc, char **argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <empty folder to work in>\n", argv[0]); return 2; }
    g_saves = argv[1];
    g_root = g_saves + "/card1";
    g_native = true;
    fs::remove_all(os::path(g_root));
    put(kName, "/BASLUS-20686SDRGW");
    check(call(mc_mkdir, kName) == kOk, "the save's folder is made");
    check(save("first") == kOk && on_disk() == "first", "a first save is written");
    check(save("second") == kOk && on_disk() == "second", "a save replaces the one before");
    check(files_there() == 1, "nothing is left beside a save that was written");
    check(save("third", true) == kDenied, "the game is told that a save could not be written");
    check(on_disk() == "second", "and the save from before is still there");
    check(files_there() == 1, "with nothing left beside it");
    check(save("fourth") == kOk && on_disk() == "fourth", "the next save works again");
    // the program ends between the delete and the write
    put(kName, kSave);
    check(call(mc_delete, kName) == kOk && !fs::exists(os::path(g_root + kSave)), "a deleted save is gone for the game");
    check(call(mc_open, kName, 1) == kNoEntry, "and cannot be opened");
    bring_back_all();
    check(on_disk() == "fourth", "the next start brings it back");
    // a folder with nothing the game knows of can be deleted
    call(mc_delete, kName);
    put(kName, "/BASLUS-20686SDRGW");
    check(call(mc_delete, kName) == kOk && !fs::exists(os::path(g_root + "/BASLUS-20686SDRGW")), "the empty folder can be deleted");
    fs::remove_all(os::path(g_root));
    std::printf("%s\n", failed ? "FAILED" : "ok: a save that cannot be written leaves the one before");
    return failed ? 1 : 0;
}
