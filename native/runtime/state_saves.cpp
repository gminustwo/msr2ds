// Save states and the game's saves (#111): a quick save holds every file of the SaveData archive (fs.c: by default
// user/native-save/savedata, profile0-2's .bmssv files, a few tens of KB), and loading it puts them back as they were, so
// the game's memory and its saves can never be from different moments. Without this, a state from before the game last
// saved brought back old memory beside newer saves, and the next time the game read them the two mixed (a Hard Mode run
// turned Standard, items and map from later on, a completion percentage that no longer added up).
//
// The saves a load replaces go to <user>/msr/save-backups/<date-time>_quick-load/savedata first (as the launcher's
// Import saves... keeps its), the newest 10 of them kept. Nothing is written when they are the same as the state's. A
// quick save from before this (no "SAVE" section) loads as before, with the saves left as they are.
//
// The section: a version (1), the number of entries, then each: kind (0 file, 1 folder), the path under savedata/ ('/'
// between names), the size and the bytes.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>
#include "state.h"
#include "recomp_saves/recomp_saves_c.h"

extern "C" const char* fs_save_dir(void);                         // fs.c: the SaveData archive's folder
extern "C" int rt_replace_file(const char* tmp, const char* dst);   // runtime.c
extern "C" const char* msr_settings_file(void);                   // msr/settings.cpp: <user>/msr/settings.ini

namespace {
namespace fs = std::filesystem;

std::string Utf8(const fs::path& p) {
    const auto s = p.generic_u8string();
    return std::string(s.begin(), s.end());
}
fs::path FromUtf8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

struct Entry {
    uint32_t kind = 0;   // 0 file, 1 folder
    std::string path;    // under savedata/
    std::string data;
};

bool ReadAll(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return !f.bad();
}

// The folder's files and folders, sorted by path
std::vector<Entry> Scan(const fs::path& root, bool& ok) {
    std::vector<Entry> out;
    ok = true;
    std::error_code e;
    if (!fs::is_directory(root, e)) return out;
    for (auto it = fs::recursive_directory_iterator(root, e); !e && it != fs::recursive_directory_iterator(); it.increment(e)) {
        Entry en;
        en.path = Utf8(fs::relative(it->path(), root, e));
        if (e || en.path.empty()) { ok = false; break; }
        if (it->is_directory(e)) {
            en.kind = 1;
        } else if (it->is_regular_file(e)) {
            if (en.path.size() > 4 && en.path.compare(en.path.size() - 4, 4, ".tmp") == 0) continue;
            if (!ReadAll(it->path(), en.data)) { ok = false; break; }
        } else {
            continue;
        }
        out.push_back(std::move(en));
    }
    if (e) ok = false;
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.path < b.path; });
    return out;
}

bool Same(const std::vector<Entry>& a, const std::vector<Entry>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].kind != b[i].kind || a[i].path != b[i].path || a[i].data != b[i].data) return false;
    }
    return true;
}

std::size_t Files(const std::vector<Entry>& v, std::size_t& bytes) {
    std::size_t n = 0;
    bytes = 0;
    for (const auto& e : v) {
        if (e.kind == 0) { ++n; bytes += e.data.size(); }
    }
    return n;
}

// No way out of savedata/: no absolute paths, drive letters or ".."
bool SafePath(const std::string& p) {
    if (p.empty() || p[0] == '/' || p[0] == '\\' || p.find(':') != std::string::npos) return false;
    std::size_t start = 0;
    while (start <= p.size()) {
        const std::size_t end = std::min(p.find_first_of("/\\", start), p.size());
        const std::string part = p.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        start = end + 1;
    }
    return true;
}

std::string LocalStamp() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char out[32];
    std::strftime(out, sizeof out, "%Y-%m-%d_%H-%M-%S", &tm);
    return out;
}

// <user>/msr: the folder settings.ini is in
fs::path MsrFolder() {
    const char* s = msr_settings_file();
    if (!s || !*s) return "msr";
    return FromUtf8(s).parent_path();
}

// The current saves to <user>/msr/save-backups/<stamp>_quick-load/savedata; the newest 10 such backups kept
bool Backup(const fs::path& from, fs::path& backup) {
    const fs::path backups = MsrFolder() / "save-backups";
    const std::string stamp = LocalStamp() + "_quick-load";
    std::error_code e;
    backup = backups / stamp;
    for (int n = 2; fs::exists(backup, e); ++n) backup = backups / (stamp + "_" + std::to_string(n));
    fs::create_directories(backup, e);
    if (!e) fs::copy(from, backup / "savedata", fs::copy_options::recursive, e);
    if (e) {
        std::fprintf(stderr, "state: the current saves could not be backed up (%s)\n", e.message().c_str());
        return false;
    }
    std::vector<fs::path> made;
    for (auto it = fs::directory_iterator(backups, e); !e && it != fs::directory_iterator(); it.increment(e)) {
        const std::string name = Utf8(it->path().filename());
        if (name.find("_quick-load") != std::string::npos && it->is_directory(e)) made.push_back(it->path());
    }
    std::sort(made.begin(), made.end());   // (the names start with the date and time)
    while (made.size() > 10) {
        fs::remove_all(made.front(), e);
        made.erase(made.begin());
    }
    return true;
}

bool WriteFile(const fs::path& p, const std::string& data) {
    fs::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!f) return false;
    }
    return !rt_replace_file(Utf8(tmp).c_str(), Utf8(p).c_str());
}

} // namespace

// Quick save (the game stopped): the saves into the state
extern "C" void state_saves_save(SBuf* b) {
    const fs::path root = FromUtf8(fs_save_dir());
    bool ok = true;
    const std::vector<Entry> saves = Scan(root, ok);
    sb_u32(b, ok ? 1u : 0u);   // 0: they could not be read; a load leaves the saves alone
    sb_u32(b, ok ? static_cast<uint32_t>(saves.size()) : 0u);
    if (!ok) {
        std::fprintf(stderr, "state: the game's saves in %s could not be read: this state won't put saves back\n",
                     Utf8(root).c_str());
        return;
    }
    for (const auto& e : saves) {
        sb_u32(b, e.kind);
        sb_u32(b, static_cast<uint32_t>(e.path.size()));
        sb_put(b, e.path.data(), e.path.size());
        const uint64_t size = e.data.size();
        SB(b, size);
        if (size) sb_put(b, e.data.data(), e.data.size());
    }
    std::size_t bytes = 0;
    const std::size_t files = Files(saves, bytes);
    std::fprintf(stderr, "state: the game's saves in the state: %zu files, %.1f KB\n", files, bytes / 1024.0);
}

// Quick load (every guest thread parked): the state's saves in place of the ones there. 1 when they were put back, 0
// when they were the same already or the state has none to give, -1 on failure (`note` says what happened)
extern "C" int state_saves_load(SRd* r, char* note, size_t cap) {
    note[0] = 0;
    const uint32_t version = sr_u32(r), count = sr_u32(r);
    if (version != 1 || r->bad || count > 100000) {
        std::snprintf(note, cap, "the state has no saves to put back");
        return 0;
    }
    std::vector<Entry> want;
    want.reserve(count);
    for (uint32_t i = 0; i < count && !r->bad; ++i) {
        Entry e;
        e.kind = sr_u32(r);
        const uint32_t len = sr_u32(r);
        if (len > 4096 || r->off + len > r->n) { r->bad = 1; break; }
        e.path.assign(reinterpret_cast<const char*>(r->p + r->off), len);
        r->off += len;
        uint64_t size = 0;
        SR(r, size);
        if (size > r->n - r->off) { r->bad = 1; break; }
        e.data.assign(reinterpret_cast<const char*>(r->p + r->off), static_cast<std::size_t>(size));
        r->off += static_cast<std::size_t>(size);
        if (!SafePath(e.path) || e.kind > 1) { r->bad = 1; break; }
        want.push_back(std::move(e));
    }
    if (r->bad) {
        std::snprintf(note, cap, "the state's saves are damaged: the saves were left as they are");
        return -1;
    }
    std::sort(want.begin(), want.end(), [](const Entry& a, const Entry& b) { return a.path < b.path; });

    const fs::path root = FromUtf8(fs_save_dir());
    bool ok = true;
    const std::vector<Entry> have = Scan(root, ok);
    if (ok && Same(have, want)) {
        std::snprintf(note, cap, "the game's saves were already the state's");
        return 0;
    }
    fs::path backup;
    std::error_code e;
    if (!have.empty() && !Backup(root, backup)) {
        std::snprintf(note, cap, "the current saves could not be backed up: the saves were left as they are");
        return -1;
    }

    recomp_saves_write_begin();   // (save sync reads the saves only between writes, and sends them once they stop)
    int failed = 0;
    // what the state didn't have goes (files first, then the folders deepest first)
    for (auto it = have.rbegin(); it != have.rend(); ++it) {
        const bool kept = std::any_of(want.begin(), want.end(), [&](const Entry& w) { return w.path == it->path && w.kind == it->kind; });
        if (kept) continue;
        e.clear();
        if (it->kind == 0) fs::remove(root / FromUtf8(it->path), e);
        if (e) { ++failed; std::fprintf(stderr, "state: %s could not be removed (%s)\n", it->path.c_str(), e.message().c_str()); }
    }
    for (auto it = have.rbegin(); it != have.rend(); ++it) {
        const bool kept = std::any_of(want.begin(), want.end(), [&](const Entry& w) { return w.path == it->path && w.kind == it->kind; });
        if (kept || it->kind != 1) continue;
        e.clear();
        fs::remove(root / FromUtf8(it->path), e);   // (only when empty)
    }
    e.clear();
    fs::create_directories(root, e);
    for (const auto& w : want) {
        const fs::path p = root / FromUtf8(w.path);
        e.clear();
        if (w.kind == 1) {
            fs::create_directories(p, e);
            if (e) ++failed;
            continue;
        }
        fs::create_directories(p.parent_path(), e);
        if (!WriteFile(p, w.data)) {
            ++failed;
            std::fprintf(stderr, "state: %s could not be written\n", w.path.c_str());
        }
    }
    recomp_saves_write_end();

    std::size_t bytes = 0;
    const std::size_t files = Files(want, bytes);
    const std::string kept = backup.empty() ? std::string("there were none before")
                                            : "the ones replaced are in " + Utf8(backup);
    if (failed) {
        std::snprintf(note, cap, "%d of the state's saves could not be put back (%s)", failed, kept.c_str());
        return -1;
    }
    std::snprintf(note, cap, "the game's saves put back as the state had them: %zu files, %.1f KB (%s)", files,
                  bytes / 1024.0, kept.c_str());
    return 1;
}
