#include "save_store.h"
#include "services.h"
#ifdef __APPLE__
#include <cstdio>
bool save_sync(const std::filesystem::path& path, bool directory);
#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
namespace fs = std::filesystem;

void (*SaveStore::step)(const char*) = nullptr;
static void at(const char* w) { if (SaveStore::step) SaveStore::step(w); }

static bool good_char(char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; }
bool SaveStore::valid_dir(const std::string& n) { if (n.empty() || n.size() > 31) return false; for (char c : n) if (!good_char(c)) return false; return true; }
bool SaveStore::valid_file(const std::string& n) {
    size_t d = n.find('.'), b = d == std::string::npos ? n.size() : d; if (!b || b > 8 || n.size() - b > 4 || n == "PARAM.SFO") return false;
    for (size_t i = 0; i < n.size(); i++) if (i != b && !good_char(n[i])) return false; return true;
}

#ifdef __APPLE__
static bool move(const fs::path& a, const fs::path& b) {
    return rename(a.c_str(), b.c_str()) == 0 && save_sync(b.parent_path(), true);
}
#else
// Virus scanners and the search indexer open new files for a moment; a rename that meets them is repeated for up to two seconds.
static bool move(const fs::path& a, const fs::path& b) {
    for (int i = 0; i < 40; i++) {
        if (MoveFileExW(a.c_str(), b.c_str(), MOVEFILE_WRITE_THROUGH)) return true;
        DWORD e = GetLastError(); if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) return false; Sleep(50);
    }
    return false;
}
#endif
static void wipe(const fs::path& p) { std::error_code ec; if (fs::exists(p, ec)) { at("delete leftovers"); fs::remove_all(p, ec); } }

void SaveStore::recover(const std::string& n) {
    std::error_code ec; fs::path d = root_ / n, neu = root_ / (n + ".new"), old = root_ / (n + ".old");
    if (fs::exists(neu, ec)) {
        if (fs::exists(d, ec)) { wipe(old); at("recover: old aside"); if (!move(d, old)) { kz_log("save %s: the folder is in use, the finished newer save stays in %s.new", n.c_str(), n.c_str()); return; } }
        at("recover: new in place"); if (move(neu, d) && !committing_) kz_log("save %s: completed an interrupted save", n.c_str());
    } else if (!fs::exists(d, ec) && fs::exists(old, ec)) { at("recover: old back"); move(old, d); } // cannot come from commit(); somebody removed files by hand
    if (fs::exists(d, ec)) wipe(old);
    wipe(root_ / (n + ".tmp"));
}
bool SaveStore::exists(const std::string& n) const { std::error_code ec; return fs::is_directory(root_ / n, ec); }

bool SaveStore::info(const std::string& n, SaveInfo& o) const {
    std::vector<u8> d; if (!read_file(root_ / n / "PARAM.SFO", d)) return false;
    auto s = [&](const char* k, std::string& out) { std::vector<u8> v; if (!sfo_parse(d, k, v)) return false; out.assign((char*)v.data(), strnlen((char*)v.data(), v.size())); return true; };
    if (!s("TITLE", o.title) || !s("SUB_TITLE", o.subtitle) || !s("DETAIL", o.detail) || !s("SAVEDATA_LIST_PARAM", o.list_param)) return false;
    std::vector<u8> v; if (!sfo_parse(d, "ATTRIBUTE", v) || v.size() < 4) return false; memcpy(&o.attribute, v.data(), 4); return true;
}

bool SaveStore::begin(const std::string& n, bool keep) {
    name_ = n; std::error_code ec; recover(n); fs::path t = side(".tmp");
    at("create temporary"); fs::create_directories(t, ec); if (ec) return false; open_ = true;
    if (keep && exists(n)) for (auto& e : fs::directory_iterator(dir(n), ec)) {
#ifdef __APPLE__
        if (!fs::is_regular_file(e.symlink_status(ec))) { if (ec) break; continue; }
        at("copy");
        if (!fs::copy_file(e.path(), t / e.path().filename(), ec)) { abort(); return false; }
#else
        if (!e.is_regular_file()) continue; at("copy");
        fs::path to = t / e.path().filename(); if (!CopyFileW(e.path().c_str(), to.c_str(), TRUE)) { abort(); return false; }
#endif
    }
    if (ec) { abort(); return false; } return true;
}
#ifndef __APPLE__
bool SaveStore::write(const std::string& f, const void* d, size_t n, size_t off, bool trunc) {
    if (!open_) return false; at("write");
    HANDLE h = CreateFileW((side(".tmp") / f).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, 0, nullptr); if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER p; p.QuadPart = (LONGLONG)off; bool ok = SetFilePointerEx(h, p, nullptr, FILE_BEGIN); DWORD w = 0;
    if (ok && SaveStore::step) { WriteFile(h, d, (DWORD)(n / 2), &w, nullptr); try { at("half written"); } catch (...) { CloseHandle(h); throw; } SetFilePointerEx(h, p, nullptr, FILE_BEGIN); }
    ok = ok && WriteFile(h, d, (DWORD)n, &w, nullptr) && w == n && (!trunc || SetEndOfFile(h)); CloseHandle(h); return ok;
}
bool SaveStore::erase(const std::string& f) { if (!open_) return false; at("erase"); return DeleteFileW((side(".tmp") / f).c_str()); }

#endif

// PARAM.SFO: little-endian header, index, sorted key table, data table. The fields are those the save-data library keeps.
bool SaveStore::set_info(const SaveInfo& i) {
    struct E { const char* k; u16 fmt; std::string v; u32 max; }; std::string at4((const char*)&i.attribute, 4);
    const E es[] = { {"ATTRIBUTE", 0x0404, at4, 4}, {"CATEGORY", 0x0204, "SD", 4}, {"DETAIL", 0x0204, i.detail, 1024}, {"SAVEDATA_DIRECTORY", 0x0204, name_, 64},
        {"SAVEDATA_LIST_PARAM", 0x0204, i.list_param, 8}, {"SUB_TITLE", 0x0204, i.subtitle, 128}, {"TITLE", 0x0204, i.title, 128} };
    std::string keys, data, idx; auto w = [](std::string& s, u32 v, int n) { for (int k = 0; k < n; k++) s += (char)(v >> 8 * k); }; u32 n = 0;
    for (auto& e : es) {
        bool str = e.fmt == 0x0204; std::string v = e.v.substr(0, str ? e.max - 1 : e.max);
        w(idx, (u32)keys.size(), 2); w(idx, e.fmt, 2); w(idx, (u32)v.size() + str, 4); w(idx, e.max, 4); w(idx, (u32)data.size(), 4);
        keys += e.k; keys += '\0'; v.resize(e.max); data += v; n++;
    }
    while (keys.size() & 3) keys += '\0';
    std::string f("\0PSF", 4); w(f, 0x101, 4); w(f, 20 + n * 16, 4); w(f, 20 + n * 16 + (u32)keys.size(), 4); w(f, n, 4);
    f += idx + keys + data; return write("PARAM.SFO", f.data(), f.size(), 0, true);
}

bool SaveStore::commit() {
    if (!open_) return false; std::error_code ec;
    for (auto& e : fs::directory_iterator(side(".tmp"), ec)) {
#ifdef __APPLE__
        at("flush");
        if (!save_sync(e.path(), false)) { abort(); return false; }
#else
        at("flush"); HANDLE h = CreateFileW(e.path().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        bool ok = h != INVALID_HANDLE_VALUE && FlushFileBuffers(h); if (h != INVALID_HANDLE_VALUE) CloseHandle(h); if (!ok) { abort(); return false; }
#endif
    }
    if (ec) { abort(); return false; }
#ifdef __APPLE__
    if (!save_sync(side(".tmp"), true)) { abort(); return false; }
#endif
    at("mark complete"); if (!move(side(".tmp"), side(".new"))) { abort(); return false; }
    open_ = false; at("swap"); committing_ = true; recover(name_); committing_ = false; return true; // from here on the new save exists; the swap is the same one a restart would do
}
void SaveStore::abort() { open_ = false; wipe(side(".tmp")); }
