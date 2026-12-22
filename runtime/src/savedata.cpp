// cellSaveData: the automatic save and load calls and the delete dialog. Files live in userdata/dev_hdd0/home/00000001/savedata/<name>.
// The engine works in two callbacks: the status callback sees what is on disk and decides, the file callback then asks for one file operation
// after another. Structure offsets were checked against the engine's callbacks (0x2E9120, 0x2E9C38 for saving, 0x2E9FD0, 0x2EA1D0 for loading).
#include "services.h"
#include "save_store.h"
#ifdef __APPLE__
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include "dialogs.h"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include <algorithm>
#include <mutex>
namespace fs = std::filesystem;

enum : u32 { SD_CBRESULT = 0x8002B401, SD_ACCESS = 0x8002B402, SD_PARAM = 0x8002B404, SD_NOSPACE = 0x8002B405, SD_BROKEN = 0x8002B406, SD_FAILURE = 0x8002B407, SD_BUSY = 0x8002B408 };
// guest structures, sizes in bytes
enum : u32 { CB_RESULT = 0x14, STAT_GET = 0x6A8, STAT_SET = 0x0C, FILE_GET = 0x44, FILE_SET = 0x30, FILE_STAT = 56, SYS_PARAM = 0x610 };

static SaveStore& store() {
    static SaveStore s(fs_user_root() / "dev_hdd0/home/00000001/savedata");
    return s;
}
static bool prepare_store() {
    std::error_code ec;
    fs::create_directories(store().dir(""), ec);
    return !ec;
}
#ifdef __APPLE__
static s32 free_kb() {
    std::error_code ec;
    auto space = fs::space(fs_user_root(), ec);
    return ec ? 0 : (s32)std::min<u64>(space.available / 1024, 0x3FFFFFFF);
}
static void put_times(u32 dest, const struct stat& a) {
    st64(P(dest), a.st_atime); st64(P(dest + 8), a.st_mtime); st64(P(dest + 16), a.st_birthtimespec.tv_sec);
}
static bool read_save(const fs::path& path, u32 offset, u32 size, u32 buffer, u32& done) {
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat a{};
    bool ok = !fstat(fd, &a) && S_ISREG(a.st_mode);
    while (ok && done < size) {
        ssize_t n = pread(fd, P(buffer + done), std::min<u32>(size - done, 1 << 24), u64(offset) + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = n == 0; break; }
        done += n;
    }
    close(fd);
    return ok;
}
#else
static u64 unix_time(FILETIME f) { return (u64)(((s64)((u64)f.dwHighDateTime << 32 | f.dwLowDateTime) - 116444736000000000ll) / 10000000); }
static s32 free_kb() { ULARGE_INTEGER f{}; GetDiskFreeSpaceExW(fs_user_root().c_str(), &f, nullptr, nullptr); return (s32)std::min<u64>(f.QuadPart / 1024, 0x3FFFFFFF); }
#endif
static void put_str(u32 a, const std::string& s, u32 cap) { memset(P(a), 0, cap); memcpy(P(a), s.data(), std::min<size_t>(s.size(), cap - 1)); }
static std::string get_str(u32 a, u32 cap) { return std::string((char*)P(a), strnlen((char*)P(a), cap)); }
static u32 kind(const std::string& n) { // files with fixed names have their own type; secure and plain files are kept alike
    static const char* f[] = { "ICON0.PNG", "ICON1.PAM", "PIC1.PNG", "SND0.AT3" }; for (u32 i = 0; i < 4; i++) if (n == f[i]) return 2 + i; return 0;
}

static u32 fill_status(u32 g, const std::string& name, u32 buf, bool& broken) { // returns an error, or 0
    st32(P(g), (u32)free_kb());
#ifdef __APPLE__
    struct stat a{};
    bool have = lstat(store().dir(name).c_str(), &a) == 0;
    if (have ? !S_ISDIR(a.st_mode) : errno != ENOENT) return SD_ACCESS;
    if (have) {
        struct stat meta{};
        if (!lstat((store().dir(name) / "PARAM.SFO").c_str(), &meta) && !S_ISREG(meta.st_mode)) return SD_ACCESS;
    }
#else
    bool have = store().exists(name);
#endif
    SaveInfo inf; broken = have && !store().info(name, inf);
    st32(P(g + 4), !have || broken); put_str(g + 0x20, name, 32); if (!have || broken) return 0;
#ifdef __APPLE__
    put_times(g + 8, a);
#else
    WIN32_FILE_ATTRIBUTE_DATA a{}; GetFileAttributesExW(store().dir(name).c_str(), GetFileExInfoStandard, &a);
    st64(P(g + 8), unix_time(a.ftLastAccessTime)); st64(P(g + 16), unix_time(a.ftLastWriteTime)); st64(P(g + 24), unix_time(a.ftCreationTime));
#endif
    put_str(g + 0x40, inf.title, 128); put_str(g + 0xC0, inf.subtitle, 128); put_str(g + 0x140, inf.detail, 1024); st32(P(g + 0x540), inf.attribute); put_str(g + 0x548, inf.list_param, 8);
    u32 cap = ld32(P(buf + 4)), list = ld32(P(buf + 0x24)), n = 0, total = 0; u64 kb = 0;
    if (ld32(P(buf + 0x20)) < u64(cap) * FILE_STAT || (cap && !list)) return SD_PARAM;
    for (auto& e : fs::directory_iterator(store().dir(name))) {
        std::string fn = e.path().filename().string(); if (!e.is_regular_file() || !SaveStore::valid_file(fn)) continue;
#ifdef __APPLE__
        if (lstat(e.path().c_str(), &a) || !S_ISREG(a.st_mode)) return SD_ACCESS;
        u64 sz = a.st_size;
#else
        GetFileAttributesExW(e.path().c_str(), GetFileExInfoStandard, &a); u64 sz = (u64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
#endif
        kb += (sz + 1023) / 1024; total++; if (n == cap) continue;
        u32 o = list + n++ * FILE_STAT; memset(P(o), 0, FILE_STAT); st32(P(o), kind(fn)); st64(P(o + 8), sz);
#ifdef __APPLE__
        put_times(o + 16, a);
#else
        st64(P(o + 16), unix_time(a.ftLastAccessTime)); st64(P(o + 24), unix_time(a.ftLastWriteTime)); st64(P(o + 32), unix_time(a.ftCreationTime));
#endif
        put_str(o + 40, fn, 13);
    }
    st32(P(g + 0x654), (u32)kb); st32(P(g + 0x658), 4); // PARAM.SFO is all the system adds here
    st32(P(g + 0x65C), total); st32(P(g + 0x660), n); st32(P(g + 0x664), list); return 0;
}

static const char* cb_reason(s32 r) { switch (r) { case -1: return "not enough space"; case -2: return "failure"; case -3: return "damaged"; case -4: return "no data"; case -5: return "own message"; } return "?"; }
static u32 run(PPUContext& ctx, bool saving, const std::string& name, u32 err_dialog, u32 setbuf, u32 stat_fn, u32 file_fn, u32 user) {
    if (!SaveStore::valid_dir(name) || !setbuf || !stat_fn || !file_fn) return SD_PARAM;
    static std::mutex one; std::unique_lock l(one, std::try_to_lock); if (!l) return SD_BUSY;
    if (!prepare_store()) return SD_ACCESS;
    store().recover(name);
    GuestFrame f(ctx, 0x900); u32 res = f.at, get = res + 0x20, set = get + STAT_GET, fget = set + 0x10, fset = fget + 0x50;
    auto call = [&](u32 fn, u32 a, u32 b) { memset(P(res), 0, CB_RESULT); st32(P(res + 16), user); guest_fn(ctx, fn, res, a, b); s32 r = (s32)ld32(P(res)); return r; };
    auto failed = [&](s32 r) { // errDialog asks the console to tell the player; the engine shows its own message for every result, so here it goes to the log
        std::string msg = r == -5 && ld32(P(res + 12)) ? get_str(ld32(P(res + 12)), 256) : ""; kz_log("save data %s: the game stopped the %s (%s) %s", name.c_str(), saving ? "save" : "load", cb_reason(r), msg.c_str()); return (u32)SD_CBRESULT; };
    bool broken; if (u32 e = fill_status(get, name, setbuf, broken)) return e;
    if (broken) { kz_log("save data %s: PARAM.SFO is missing or damaged%s", name.c_str(), saving ? ", starting a new save" : ""); if (!saving) return SD_BROKEN; }
    bool fresh = ld32(P(get + 4)) != 0;
    s32 r = call(stat_fn, get, set); if (r < 0) return failed(r);
    u32 param = ld32(P(set)), recreate = ld32(P(set + 4)) & 0xFFFF;                         // 0 and 1 keep the save, 2 and 3 start it over
    if (recreate > 3) return SD_PARAM; if (fresh && !saving) return SD_PARAM;               // nothing to load, yet the game went on
    if (r > 0) return OK;                                                                  // the game is done after the status callback
    if (saving) {
        if (fresh && !param) return SD_PARAM;
        if (!store().begin(name, !fresh && recreate < 2)) return SD_ACCESS;
        if (param) { SaveInfo i; i.title = get_str(param, 128); i.subtitle = get_str(param + 0x80, 128); i.detail = get_str(param + 0x100, 1024); i.attribute = ld32(P(param + 0x500)); i.list_param = get_str(param + 0x508, 8);
            if (!store().set_info(i)) { store().abort(); return SD_ACCESS; } }
    }
    u32 done = 0, count = 0;
    for (;;) {
        st32(P(fget), done); memset(P(fset), 0, FILE_SET); r = call(file_fn, fget, fset);
        if (r < 0) { if (saving) store().abort(); return failed(r); } if (r > 0) break;    // the last call carries no file operation
        u32 op = ld32(P(fset)), off = ld32(P(fset + 0x20)), size = ld32(P(fset + 0x24)), cap = ld32(P(fset + 0x28)), b = ld32(P(fset + 0x2C)), type = ld32(P(fset + 8)), np = ld32(P(fset + 0x1C));
        static const char* fixed[] = { "ICON0.PNG", "ICON1.PAM", "PIC1.PNG", "SND0.AT3" };
        std::string fn = type >= 2 && type <= 5 ? fixed[type - 2] : type < 2 && np ? get_str(np, 13) : "";
        u32 e = 0; done = 0; count++;
        if (!SaveStore::valid_file(fn) || op > 3 || (op != 2 && (!b || (op == 0 ? cap : size) < (op == 0 ? 0 : 1) || size > cap))) e = SD_PARAM;
        else if (op == 0) { // read
#ifdef __APPLE__
            if (!read_save(store().dir(name) / fn, off, size, b, done)) e = SD_FAILURE;
#else
            fs::path p = store().dir(name) / fn; HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr); DWORD n = 0; LARGE_INTEGER o; o.QuadPart = off;
            if (h == INVALID_HANDLE_VALUE || !SetFilePointerEx(h, o, nullptr, FILE_BEGIN) || !ReadFile(h, P(b), size, &n, nullptr)) e = SD_FAILURE; if (h != INVALID_HANDLE_VALUE) CloseHandle(h); done = n;
#endif
        } else if (!saving) e = SD_PARAM;
        else if (op == 2) { if (!store().erase(fn)) e = SD_FAILURE; }
        else if (store().write(fn, P(b), size, off, op == 1)) done = size;
#ifdef __APPLE__
        else e = errno == ENOSPC || errno == EDQUOT ? SD_NOSPACE : SD_ACCESS;
#else
        else e = GetLastError() == ERROR_DISK_FULL ? SD_NOSPACE : SD_ACCESS;
#endif
        kz_log("save data %s: %s %s, %u bytes at %u -> %08X", name.c_str(), op == 0 ? "read" : op == 2 ? "delete" : "write", fn.c_str(), size, off, e);
        if (e) { if (saving) store().abort(); return e; }
    }
    if (saving && !store().commit()) return SD_ACCESS;
    kz_log("save data %s: %s complete, %u file operations", name.c_str(), saving ? "save" : "load", count); (void)err_dialog; return OK;
}
// (version, user id, directory, error dialog, buffer set, status callback, file callback, memory container, user data on the stack)
static void auto_call(PPUContext& ctx, bool saving) {
    u32 user = (u32)ld64(P(ctx.r[1] + 0x70)), v = A32(0); if (v > 1 || !A32(2)) RET(SD_PARAM); std::string name = get_str(A32(2), 32); u32 a[5] = { A32(3), A32(4), A32(5), A32(6), A32(7) };
    u32 r = run(ctx, saving, name, a[0], a[1], a[2], a[3], user); kz_log("save data %s: %s -> %08X", name.c_str(), saving ? "auto save" : "auto load", r); RET(r);
}
HLE(cellSaveDataUserAutoLoad) { auto_call(ctx, false); }
HLE(cellSaveDataUserAutoSave) { auto_call(ctx, true); }

// The console shows a list of saves to delete. The engine opens it when a save does not fit (0x2EB080) and treats "cancelled" as "nothing changed".
HLE(cellSaveDataDelete2) { // (memory container)
    if (!prepare_store()) RET(SD_ACCESS);
#ifdef __APPLE__
    // Headless has no way to obtain consent to delete a save.
    std::error_code ec;
    for (auto& e : fs::directory_iterator(store().dir(""), ec)) {
        if (e.is_directory(ec) && SaveStore::valid_dir(e.path().filename().string())) RET(1);
        if (ec) RET(SD_ACCESS);
    }
    RET(ec ? SD_ACCESS : 0x8002B40B);
#else
    std::vector<std::string> names; std::vector<std::wstring> rows; fs::path root = store().dir("");
    for (auto& e : fs::directory_iterator(root)) {
        std::string n = e.path().filename().string(); if (!e.is_directory() || !SaveStore::valid_dir(n)) continue; store().recover(n); SaveInfo i; store().info(n, i);
        names.push_back(n); rows.push_back(widen(i.title + "  -  " + i.subtitle + "  (" + n + ")"));
    }
    if (names.empty()) RET(0x8002B40B); // no data
    int k = dialog_pick(L"Delete saved data", L"There is not enough space to save. Choose a save to move to the recycle bin:", rows, L"Delete", L"Cancel");
    if (k < 0) RET(1); // cancelled by the player
    bool ok = recycle(store().dir(names[k])); kz_log("save data %s: %s", names[k].c_str(), ok ? "moved to the recycle bin" : "could not be deleted"); RET(ok ? OK : SD_ACCESS);
#endif
}
