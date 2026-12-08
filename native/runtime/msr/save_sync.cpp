// Save sync: the game's saves kept the same on the player's computers and Steam Deck through their own save server
// (runtime/recomp_saves/: the shared engine, copied in unchanged). On only when the user folder has save_server.json
// (the server, this device's name and token), and never in a test run (tools/dev/shot.ps1's PWR_TEST_* and PWR_QUICK_*
// switches, --input=none) or with RECOMP_SAVES_OFF=1. Otherwise nothing of it shows.
//   - the launcher (launcher.cpp) asks the server when it opens and after each game, and shows what it did on its Game
//     tab; around Play it hands over to the game's process (pause, resume), which then skips its own look;
//   - the game's process (main.c) waits for that look before the game first reads its save (a direct start, without
//     the launcher's window, makes its own), sends each save the game writes (fs.c: the SaveData archive's writes) and
//     the last one at a clean quit. Its menu's Game tab shows the same row.
// The save is every file under $PWR_SAVE_DIR/savedata (by default user/native-save/savedata: profile0-2's .bmssv
// files), nothing else of the user folder. What it did goes in the log as [sync] lines.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include "msr.h"
#include "recomp_saves/recomp_saves_c.h"

#ifndef MSR_NATIVE_VERSION
#define MSR_NATIVE_VERSION "dev"
#endif
#ifndef _WIN32
extern char** environ;   // (the process's environment; Windows: _environ)
#endif

namespace {
namespace fs = std::filesystem;

std::string Utf8(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}
fs::path FromUtf8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

// The area last loaded (msr_save_sync_where), sent with each save as where the player was
std::atomic<const char*> area{nullptr};
const char* Where() {
    const char* a = area.load();
    return a ? a : "";
}

// A test run: never synced, whatever its user folder holds
bool TestRun(int input_none) {
    if (input_none) return true;
#ifdef _WIN32
    char** env = _environ;
#else
    char** env = environ;
#endif
    for (; env && *env; ++env) {
        if (!std::strncmp(*env, "PWR_TEST_", 9) || !std::strncmp(*env, "PWR_QUICK_", 10)) return true;
    }
    return false;
}

} // namespace

extern "C" int msr_save_sync_start(const char* user_dir, int input_none) {
    if (TestRun(input_none)) return 0;
    std::error_code e;
    const std::string user = Utf8(fs::absolute(FromUtf8(user_dir ? user_dir : "user"), e).lexically_normal());
    const char* dir = std::getenv("PWR_SAVE_DIR");   // (main.c, fs.c, launcher.cpp's SaveFolder: the same folder)
    const fs::path root = dir && *dir ? FromUtf8(dir) : fs::path("user") / "native-save";
    const std::string saves = Utf8(fs::absolute(root / "savedata", e).lexically_normal());
    RecompSavesSetup setup{};
    setup.game = "msr2ds";
    setup.user_dir = user.c_str();
    setup.save_dir = saves.c_str();
    setup.port_version = "msr2ds " MSR_NATIVE_VERSION;
    setup.note = Where;
    return recomp_saves_start(&setup);
}

// layered_fs.cpp: a package read whole; an area's (packs/maps/<scenario>/<scenario>.pkg) is where the player is
extern "C" void msr_save_sync_where(const char* path) {
    const char* maps = path ? std::strstr(path, "packs/maps/") : nullptr;
    if (!maps) return;
    maps += 11;
    const char* end = std::strchr(maps, '/');
    if (!end) return;
    if (const char* name = msr_scenario_area(std::string(maps, end).c_str())) area = name;
}
