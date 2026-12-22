#include "hle.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unistd.h>

namespace fs = std::filesystem;
constexpr u32 src = 0x20000, dest = 0x20100, fd = 0x20200, buf = 0x20300, count = 0x20400;
static void call(const char* name, std::initializer_list<u64> args, u32 expected = OK) {
    auto fn = import_lookup(name);
    if (!fn) { std::fprintf(stderr, "missing %s\n", name); std::exit(2); }
    PPUContext c{};
    std::copy(args.begin(), args.end(), c.r + 3);
    fn(c, g_mem);
    if (u32(c.r[3]) != expected) {
        std::fprintf(stderr, "%s returned %08X, expected %08X\n", name, u32(c.r[3]), expected);
        std::exit(3);
    }
}
static void path(const char* p) { std::strcpy(reinterpret_cast<char*>(g_mem + src), p); }
// Opt-in disc test: compare both guest mounts against direct, read-only
// host reads. In particular exercise seeks above the 32-bit offset limit.
static int check_disc(const fs::path& root) {
    const auto app = root / "PS3_GAME/USRDIR";
    std::ifstream archive(app / "data_ps3.psarc", std::ios::binary | std::ios::ate);
    if (!archive || archive.tellg() < 64) return 11;
    const auto size = u64(archive.tellg());
    if (setenv("KZ_DISC", root.c_str(), 1)) return 12;
    mem_init(); mem_commit(src, 0x10000);
    fs_init((app / "EBOOT.BIN").c_str(), nullptr);
    for (const char* name : {"/dev_bdvd/PS3_GAME/USRDIR/data_ps3.psarc", "/app_home/data_ps3.psarc"}) {
        path(name);
        call("cellFsStat", {src, buf});
        if (ld64(g_mem + buf + 36) != size) return 13;
        call("cellFsOpen", {src, 0, fd});
        const auto file = ld32(g_mem + fd);
        for (u64 off : {u64(0), size / 2, size - 64}) {
            char expected[64];
            if (!archive.seekg(off) || !archive.read(expected, sizeof expected)) return 14;
            call("cellFsLseek", {file, off, 0, count});
            if (ld64(g_mem + count) != off) return 15;
            call("cellFsRead", {file, buf, sizeof expected, count});
            if (ld64(g_mem + count) != sizeof expected || std::memcmp(expected, g_mem + buf, sizeof expected)) return 16;
            if (!off && std::memcmp(expected, "PSAR", 4)) return 17;
        }
        call("cellFsRead", {file, buf, 1, count});
        if (ld64(g_mem + count)) return 18;
        call("cellFsClose", {file});
        std::printf("%s: %llu bytes; start, middle, end and EOF match\n", name, size);
    }
    return 0;
}
int main(int argc, char** argv) {
    if (argc == 4 && !std::strcmp(argv[1], "--update")) {
        mem_init(); mem_commit(src, 0x10000);
        fs_init(argv[2], nullptr);
        std::string guest = std::string("/dev_hdd0/game/") + argv[3] + "/USRDIR/";
        if (guest.size() > 128) return 19;
        for (auto name : {"added_data_ps3.psarc", "patch_data_ps3"}) {
            path((guest + name).c_str());
            call("cellFsStat", {src, buf});
            if (!ld64(g_mem + buf + 36)) return 20;
        }
        call("cellGameBootCheck", {buf, buf+4, 0, 0});
        if (ld32(g_mem+buf) != 1 || ld32(g_mem+buf+4) != 1) return 23;
        call("cellGameContentPermit", {src, dest});
        if (std::strcmp((char*)g_mem + dest, "/dev_bdvd/PS3_GAME/USRDIR")) return 24;
        call("cellGamePatchCheck", {0, 0});
        call("cellGameContentPermit", {src, dest});
        if (std::string((char*)g_mem + dest) + "/" != guest) return 25;
        call("cellGameGetParamString", {100, buf, 32});
        if (std::strcmp((char*)g_mem + buf, argv[3])) return 21;
        call("cellGameGetParamString", {106, buf, 32});
        return std::strcmp((char*)g_mem + buf, "01.29") ? 22 : 0;
    }
    if (argc == 3 && !std::strcmp(argv[1], "--disc")) return check_disc(argv[2]);
    if (argc != 2 || !std::strcmp(argv[1], "--disc")) return 1;
    const fs::path root = argv[1], disc = root / "disc", app = disc / "PS3_GAME/USRDIR";
    const auto user = root / "user";
    fs::create_directories(app);
    std::ofstream(app / "hello") << "hello";
    { std::ofstream locked(app / "locked", std::ios::binary); locked.write("NPD\0", 4); }
    fs::create_symlink("hello", app / "linked");
    setenv("KZ_DISC", disc.c_str(), 1);
    mem_init(); mem_commit(src, 0x10000);
    fs_init((app / "EBOOT.elf").c_str(), user.c_str());
    call("_sys_process_atexitspawn", {0});
    call("_sys_process_at_Exitspawn", {0});
    call("sys_process_is_stack", {0xd0010000}, 1);
    path("boot-cache");
    call("cellSysCacheMount", {src});
    call("cellSysCacheMount", {src}, 1);
    if (!fs::is_directory(user / "dev_hdd1/boot-cache")) return 26;
    path("/dev_bdvd/PS3_GAME/USRDIR/hello");
    call("cellFsOpen", {src, 1, fd}, 0x80010026);
    call("cellFsOpen", {src, 0, fd});
    auto file = ld32(g_mem + fd);
    call("cellFsRead", {file, buf, 8, count});
    if (ld64(g_mem + count) != 5 || std::memcmp(g_mem+buf, "hello", 5)) return 4;
    call("cellFsLseek", {file, 1, 0, count});
    if (ld64(g_mem+count) != 1) return 5;
    call("cellFsClose", {file});
    call("cellFsRead", {file, buf, 8, count}, 0x8001002a);
    path("/app_home/hello");
    call("cellFsStat", {src, buf});
    if (ld64(g_mem+buf+36) != 5) return 6;
    // sceNpDrmIsAvailable(key, path): a plain file of this copy is, encrypted content and
    // paths the walk rejects are not (offline.cpp answers 0x80010006 for both)
    path("/app_home/hello");
    call("sceNpDrmIsAvailable", {0, src});
    path("/app_home/locked");
    call("sceNpDrmIsAvailable", {0, src}, 0x80010006);
    path("/app_home/linked");
    call("sceNpDrmIsAvailable", {0, src}, 0x80010006);
    path("/app_home/missing");
    call("sceNpDrmIsAvailable", {0, src}, 0x80010006);
    path("/dev_hdd0/save");
    call("cellFsMkdir", {src, 0777});
    path("/dev_hdd0/save/data");
    call("cellFsOpen", {src, 0102, fd});
    file = ld32(g_mem+fd);
    st32(g_mem+buf, 123);
    call("cellFsWrite", {file, buf, 4, count});
    call("cellFsFsync", {file});
    call("cellFsChmod", {src, 0600});
    st64(g_mem + count, 1700000000); st64(g_mem + count + 8, 1700000001);
    call("cellFsUtime", {src, count});
    call("cellFsStat", {src, buf});
    if (ld64(g_mem+buf+20) != 1700000001) return 27;
    call("cellFsFstat", {file, buf});
    if (ld64(g_mem+buf+36) != 4) return 7;
    call("cellFsClose", {file});
    std::strcpy(reinterpret_cast<char*>(g_mem+dest), "/dev_hdd0/save/renamed");
    PPUContext ctx{}; ctx.r[3] = src; ctx.r[4] = dest;
    fs_rename(ctx);
    if (ctx.r[3] || fs::file_size(user / "dev_hdd0/save/renamed") != 4) return 8;
    path("/dev_hdd0/save");
    call("cellFsOpendir", {src, fd});
    file = ld32(g_mem+fd);
    call("cellFsReaddir", {file, buf, count});
    if (ld64(g_mem+count) != 258 || std::strcmp((char*)g_mem+buf+2, "renamed")) return 9;
    call("cellFsClosedir", {file});
    call("cellFsUnlink", {dest}); call("cellFsRmdir", {src});
    fs::create_directory_symlink(disc, user / "dev_hdd0/link");
    for (auto bad : {"/dev_hdd0/../escape", "/dev_hdd0/link/escape", "/dev_hdd0x/escape"}) {
        path(bad); call("cellFsOpen", {src, 0101, fd}, ENOENT_);
    }
    return fs::exists(disc / "escape") ? 10 : 0;
}
