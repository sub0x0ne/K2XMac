#include "services.h"
#include "save_store.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace fs = std::filesystem;

static bool sync_file(int fd) {
    // Ask the device to drain its cache too, where the volume supports it.
    if (fcntl(fd, F_FULLFSYNC) == 0) return true;
    if (errno != ENOTSUP && errno != EINVAL && errno != ENOTTY) return false;
    return fsync(fd) == 0;
}

static bool write_all(int fd, const void* data, size_t size) {
    auto p = static_cast<const u8*>(data);
    while (size) {
        ssize_t n = write(fd, p, std::min<size_t>(size, 1 << 24));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        size -= n;
        p += n;
    }
    return true;
}

static bool write_and_close(int fd, const void* data, size_t size) {
    if (fd < 0) return false;
    bool ok = write_all(fd, data, size) && sync_file(fd);
    return close(fd) == 0 && ok;
}

bool write_file_synced(const fs::path& path, const void* data, size_t size) {
    return write_and_close(open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600), data, size);
}

bool save_sync(const fs::path& path, bool directory) {
    int flags = directory ? O_RDONLY | O_DIRECTORY : O_WRONLY;
    int fd = open(path.empty() ? "." : path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    bool ok = directory ? fsync(fd) == 0 : sync_file(fd);
    return close(fd) == 0 && ok;
}

bool replace_file(const fs::path& path, const void* data, size_t size) {
    auto temp = path.string() + ".XXXXXX";
    int fd = mkstemp(temp.data());
    if (fd < 0) return false;
    if (!write_and_close(fd, data, size) || rename(temp.c_str(), path.c_str())) {
        unlink(temp.c_str());
        return false;
    }
    return save_sync(path.parent_path(), true);
}

bool SaveStore::write(const std::string& file, const void* data, size_t size, size_t offset, bool truncate) {
    if (!open_) return false;
    if (step) step("write");
    int fd = open((side(".tmp") / file).c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = lseek(fd, offset, SEEK_SET) >= 0;
    if (ok && step) {
        ok = write_all(fd, data, size / 2);
        try { step("half written"); } catch (...) { close(fd); throw; }
        ok = ok && lseek(fd, offset, SEEK_SET) >= 0;
    }
    ok = ok && write_all(fd, data, size) && (!truncate || ftruncate(fd, offset + size) == 0);
    int error = errno;
    if (close(fd)) return false;
    if (!ok) errno = error;
    return ok;
}

bool SaveStore::erase(const std::string& file) {
    if (!open_) return false;
    if (step) step("erase");
    return unlink((side(".tmp") / file).c_str()) == 0;
}
