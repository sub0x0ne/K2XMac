// Native headless cellFs. Walk relative to pinned directory descriptors. Guest
// names never become absolute host paths, including the target of a rename.
#include "services.h"
#include <fstream>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
namespace {
constexpr u32 bad_fd = 0x8001002A, read_only = 0x80010026;
u32 error() {
    switch (errno) {
    case ENOENT: case ELOOP: case ENOTDIR: return ENOENT_;
    case EBADF: return bad_fd;
    case EINVAL: return EINVAL_;
    case EISDIR: return 0x80010012;
    case EEXIST: return 0x80010014;
    case ENOSPC: return 0x80010023;
    case EROFS: return read_only;
    case EACCES: case EPERM: return 0x80010029;
    case ENOTEMPTY: return 0x80010036;
    default: return 0x8001002B;
    }
}
struct Handle {
    int fd = -1;
    DIR* dir = nullptr;
    bool writable = false;
    std::mutex lock;
    ~Handle() { if (dir) closedir(dir); else if (fd >= 0) close(fd); }
};
struct Mount { std::string prefix; std::shared_ptr<Handle> root; fs::path host; };
std::vector<Mount> mounts;
std::mutex table_lock;
std::map<u32, std::shared_ptr<Handle>> handles;
constexpr int directory = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
void mount_at(std::string prefix, const fs::path& host, bool writable = false) {
    auto h = std::make_shared<Handle>();
    h->fd = open(host.c_str(), directory);
    if (h->fd < 0) kz_fatal(nullptr, "cannot mount %s: %s", host.c_str(), strerror(errno));
    h->writable = writable;
    mounts.push_back({std::move(prefix), h, host});
}
struct Path {
    int parent = -1;
    std::string name = ".";
    bool writable = false;
    fs::path host;        // the mount root plus the walked components; for host-side lookups only
    ~Path() { if (parent >= 0) close(parent); }
};
u32 resolve(u32 addr, Path& out, bool change = false) {
    if (!addr || addr > UINT32_MAX - 1024) return EFAULT_;
    auto p = reinterpret_cast<const char*>(P(addr));
    std::string_view path(p, strnlen(p, 1024));
    if (path.size() == 1024 || path.find_first_of("\\:") != path.npos) return ENOENT_;
    for (auto& m : mounts) {
        if (!path.starts_with(m.prefix)) continue;
        auto tail = path.substr(m.prefix.size());
        if (!tail.empty() && tail.front() != '/') continue;
        if (change && !m.root->writable) return read_only;
        out.writable = m.root->writable;
        out.host = m.host;
        out.parent = dup(m.root->fd);
        if (out.parent < 0) return error();
        while (!tail.empty()) {
            auto slash = tail.find('/');
            auto part = tail.substr(0, slash);
            tail.remove_prefix(slash == tail.npos ? tail.size() : slash + 1);
            if (part.empty() || part == ".") continue;
            if (part == ".." || part.size() > 255) return ENOENT_;
            if (out.name != ".") {
                auto next = openat(out.parent, out.name.c_str(), directory);
                if (next < 0) return error();
                close(out.parent);
                out.parent = next;
            }
            out.name = part;
            out.host /= part;
        }
        if (change && out.name == ".") return EPERM_;
        return OK;
    }
    return ENOENT_;
}
void publish(std::shared_ptr<Handle> h, u32 output) {
    std::lock_guard guard(table_lock);
    u32 id = 3;
    while (handles.contains(id)) ++id;
    handles.emplace(id, std::move(h));
    st32(P(output), id);
}
std::shared_ptr<Handle> lookup(u32 id, bool dir = false) {
    std::lock_guard guard(table_lock);
    auto it = handles.find(id);
    return it != handles.end() && bool(it->second->dir) == dir ? it->second : nullptr;
}
u32 release(u32 id, bool dir) {
    std::lock_guard guard(table_lock);
    auto it = handles.find(id);
    if (it == handles.end() || bool(it->second->dir) != dir) return bad_fd;
    handles.erase(it);
    return OK;
}
void stat_out(u32 dst, const struct stat& s, bool writable) {
    const bool dir = S_ISDIR(s.st_mode);
    st32(P(dst), (dir ? 0040000 : 0100000) | (writable ? 0777 : 0555));
    st32(P(dst+4), 0); st32(P(dst+8), 0);
    st64(P(dst+12), s.st_atime); st64(P(dst+20), s.st_mtime); st64(P(dst+28), s.st_ctime);
    st64(P(dst+36), dir ? 4096 : s.st_size); st64(P(dst+44), 4096);
}
u32 transfer(PPUContext& ctx, bool writing) {
    auto h = lookup(A32(0));
    if (!h) return bad_fd;
    if (A(2) > (1ull << 32) - A32(1)) return EFAULT_;
    std::lock_guard guard(h->lock);
    u64 done = 0;
    while (done < A(2)) {
        auto* data = P(A32(1) + done);
        size_t amount = std::min<u64>(A(2) - done, 1 << 24);
        ssize_t n = writing ? write(h->fd, data, amount) : read(h->fd, data, amount);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return error();
        if (!n) break;
        done += n;
    }
    if (A32(3)) st64(P(A32(3)), done);
    return OK;
}
} // namespace

static fs::path update_root, disc_root, user_root;
fs::path fs_disc_root() { return disc_root; }
fs::path fs_update_root() { return update_root; }
fs::path fs_user_root() {
    if (user_root.empty()) kz_fatal(nullptr, "persistent storage requires KZ_USER");
    return user_root;
}
static std::string title_id;
bool fs_updated() { return !update_root.empty(); }
const char* fs_title_id() { return title_id.c_str(); }

bool fs_cache_dir(const char* name) {
    for (auto& m : mounts) if (m.prefix == "/dev_hdd1") {
        if (!mkdirat(m.root->fd, name, 0700)) return true;
        struct stat s{};
        if (errno == EEXIST && !fstatat(m.root->fd, name, &s, AT_SYMLINK_NOFOLLOW) && S_ISDIR(s.st_mode))
            return false;
        kz_fatal(nullptr, "cannot create cache directory %s", name);
    }
    kz_fatal(nullptr, "cache requires KZ_USER");
}
// Host-side services may look at a game file (sceNpDrmIsAvailable asks about the game's own
// archives). The same walk as the guest operations: no "..", no symlinks, a regular file.
// Guest-visible operations still never turn a guest name into a host path.
bool fs_guest_file(u32 guest_path, fs::path& host) {
    Path p;
    if (resolve(guest_path, p) || p.name == ".") return false;
    struct stat s{};
    if (fstatat(p.parent, p.name.c_str(), &s, AT_SYMLINK_NOFOLLOW) || !S_ISREG(s.st_mode)) return false;
    host = std::move(p.host);
    return true;
}
bool read_file(const fs::path& file, std::vector<u8>& out) {
    std::ifstream f(file, std::ios::binary | std::ios::ate);
    if (!f || f.tellg() < 0) return false;
    out.resize(size_t(f.tellg()));
    return bool(f.seekg(0) && f.read(reinterpret_cast<char*>(out.data()), out.size()));
}
#include "game_params.inc"

void fs_init(const char* image, const char* user) {
    const auto app = fs::absolute(image).parent_path();
    const auto top = app.parent_path();
    const char* disc = std::getenv("KZ_DISC");
    if (disc && *disc) disc_root = fs::absolute(disc);
    else if (top.filename() == "PS3_GAME") disc_root = top.parent_path();
    if (!disc_root.empty()) {
        mount_at("/dev_bdvd", disc_root);
        title_id = sfo_string(disc_root / "PS3_GAME/PARAM.SFO", "TITLE_ID");
    }
    if (app.filename() == "USRDIR" && top.filename() != "PS3_GAME") {
        auto id = sfo_string(top / "PARAM.SFO", "TITLE_ID");
        if (id.empty()) id = top.filename().string();
        if (id == "BCES00081" || id == "BCUS98116") {
            if (!title_id.empty() && id != title_id) kz_fatal(nullptr, "disc and update title IDs differ");
            title_id = id;
            update_root = top;
            mount_at("/dev_hdd0/game/" + id, update_root);
            kz_log("mounted update %s for %s", sfo_string(top / "PARAM.SFO", "APP_VER").c_str(), id.c_str());
        }
    }
    mount_at("/app_home", disc_root.empty() ? app : disc_root / "PS3_GAME/USRDIR");
    if (user && *user) {
        user_root = fs::absolute(user);
        for (auto name : {"dev_hdd0", "dev_hdd1"}) {
            auto dir = fs::path(user) / name;
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (ec) kz_fatal(nullptr, "cannot create %s", dir.c_str());
            mount_at(std::string("/") + name, dir, true);
        }
    }
}

HLE(cellFsOpen) {
    auto flags = A32(1), mode = flags & 3;
    if (mode == 3) RET(EINVAL_);
    Path p;
    if (auto e = resolve(A32(0), p, mode || (flags & 03100))) RET(e);
    int opts = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (mode == 0 ? O_RDONLY : mode == 1 ? O_WRONLY : O_RDWR);
    if (flags & 0100) opts |= O_CREAT;
    if (flags & 0200) opts |= O_EXCL;
    if (flags & 01000) opts |= O_TRUNC;
    if (flags & 02000) opts |= O_APPEND;
    auto h = std::make_shared<Handle>();
    h->fd = openat(p.parent, p.name.c_str(), opts, 0600);
    if (h->fd < 0) RET(error());
    struct stat s{};
    if (fstat(h->fd, &s)) RET(error());
    if (!S_ISREG(s.st_mode)) RET(S_ISDIR(s.st_mode) ? 0x80010012 : EINVAL_);
    h->writable = p.writable;
    publish(h, A32(2)); RET(OK);
}
HLE(cellFsClose) { RET(release(A32(0), false)); }
HLE(cellFsRead) { RET(transfer(ctx, false)); }
HLE(cellFsWrite) { RET(transfer(ctx, true)); }
HLE(cellFsFsync) {
    auto h = lookup(A32(0)); if (!h) RET(bad_fd);
    RET(fsync(h->fd) ? error() : OK);
}
HLE(cellFsLseek) {
    auto h = lookup(A32(0)); if (!h) RET(bad_fd);
    if (A32(2) > 2) RET(EINVAL_);
    std::lock_guard guard(h->lock);
    auto pos = lseek(h->fd, s64(A(1)), A32(2));
    if (pos < 0) RET(error());
    st64(P(A32(3)), pos); RET(OK);
}
HLE(cellFsStat) {
    Path p; if (auto e = resolve(A32(0), p)) RET(e);
    struct stat s{};
    if (fstatat(p.parent, p.name.c_str(), &s, AT_SYMLINK_NOFOLLOW)) RET(error());
    if (S_ISLNK(s.st_mode)) RET(ENOENT_);
    stat_out(A32(1), s, p.writable); RET(OK);
}
HLE(cellFsFstat) {
    auto h = lookup(A32(0)); if (!h) RET(bad_fd);
    struct stat s{};
    if (fstat(h->fd, &s)) RET(error());
    stat_out(A32(1), s, h->writable); RET(OK);
}
// Console mode bits are not host permissions. Match the PC runtime: verify
// that this is a writable mount and an existing, non-symlink object.
HLE(cellFsChmod) {
    Path p; if (auto e = resolve(A32(0), p, true)) RET(e);
    struct stat s{};
    if (fstatat(p.parent, p.name.c_str(), &s, AT_SYMLINK_NOFOLLOW)) RET(error());
    RET(S_ISLNK(s.st_mode) ? ENOENT_ : OK);
}
HLE(cellFsUtime) {
    Path p; if (auto e = resolve(A32(0), p, true)) RET(e);
    if (!A32(1)) RET(EFAULT_);
    const timespec ts[] = {{time_t(ld64(P(A32(1)))), 0}, {time_t(ld64(P(A32(1)+8))), 0}};
    RET(utimensat(p.parent, p.name.c_str(), ts, AT_SYMLINK_NOFOLLOW) ? error() : OK);
}
HLE(cellFsMkdir) {
    Path p; if (auto e = resolve(A32(0), p, true)) RET(e);
    RET(mkdirat(p.parent, p.name.c_str(), 0700) ? error() : OK);
}
HLE(cellFsRmdir) {
    Path p; if (auto e = resolve(A32(0), p, true)) RET(e);
    RET(unlinkat(p.parent, p.name.c_str(), AT_REMOVEDIR) ? error() : OK);
}
HLE(cellFsUnlink) {
    Path p; if (auto e = resolve(A32(0), p, true)) RET(e);
    RET(unlinkat(p.parent, p.name.c_str(), 0) ? error() : OK);
}
void fs_rename(PPUContext& ctx) {
    Path src, dst;
    if (auto e = resolve(A32(0), src, true)) RET(e);
    if (auto e = resolve(A32(1), dst, true)) RET(e);
    RET(renameat(src.parent, src.name.c_str(), dst.parent, dst.name.c_str()) ? error() : OK);
}
HLE(cellFsOpendir) {
    Path p; if (auto e = resolve(A32(0), p)) RET(e);
    auto h = std::make_shared<Handle>();
    h->fd = openat(p.parent, p.name.c_str(), directory);
    if (h->fd < 0 || !(h->dir = fdopendir(h->fd))) RET(error());
    publish(h, A32(1)); RET(OK);
}
HLE(cellFsReaddir) {
    auto h = lookup(A32(0), true); if (!h) RET(bad_fd);
    std::lock_guard guard(h->lock);
    errno = 0;
    while (auto* d = readdir(h->dir)) {
        if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..") || d->d_type == DT_LNK) continue;
        auto* out = P(A32(1));
        std::memset(out, 0, 258);
        out[0] = d->d_type == DT_DIR ? 1 : 2;
        out[1] = std::min<size_t>(255, d->d_namlen);
        std::memcpy(out+2, d->d_name, out[1]);
        st64(P(A32(2)), 258); RET(OK);
    }
    if (errno) RET(error());
    st64(P(A32(2)), 0); RET(OK);
}
HLE(cellFsClosedir) { RET(release(A32(0), true)); }
