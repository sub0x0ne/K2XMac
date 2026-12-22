#include "services.h"
#include "save_store.h"
#include "trophy_store.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <unistd.h>

namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); throw 1; } } while (0)

static std::string contents(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    CHECK(in);
    return {std::istreambuf_iterator<char>(in), {}};
}

static void files(const fs::path& root) {
    auto path = root / "progress";
    CHECK(write_file_synced(path, "first", 5));
    CHECK(contents(path) == "first");
    CHECK(replace_file(path, "a\0b", 3));
    CHECK(contents(path) == std::string("a\0b", 3));
    CHECK(!replace_file(root / "missing/file", "x", 1));
    fs::create_directory(root / "dir");
    CHECK(!replace_file(root / "dir", "x", 1));
    CHECK(fs::is_directory(root / "dir"));
    CHECK(std::distance(fs::directory_iterator(root), fs::directory_iterator{}) == 2);
}

static void recovery(const fs::path& root) {
    SaveStore store(root);
    CHECK(store.begin("SLOT", false));
    CHECK(store.set_info({"old", "sub", "detail", "list", 3}));
    CHECK(store.write("A.BIN", "abcde", 5, 0, true));
    CHECK(store.write("B.BIN", "x", 1, 0, true));
    CHECK(store.commit());
    CHECK(store.begin("SLOT", true));
    CHECK(store.write("A.BIN", "X", 1, 1, true));
    CHECK(contents(root / "SLOT.tmp/A.BIN") == "aX");
    store.abort();
    CHECK(contents(root / "SLOT/A.BIN") == "abcde");
    CHECK(store.begin("SLOT", true));
    CHECK(store.erase("B.BIN"));
    CHECK(store.write("A.BIN", "X", 1, 1, false));
    struct Interrupted {};
    SaveStore::step = [](const char* op) { if (!strcmp(op, "recover: new in place")) throw Interrupted{}; };
    try { store.commit(); CHECK(false); } catch (Interrupted&) {}
    SaveStore::step = nullptr;
    SaveStore restarted(root);
    restarted.recover("SLOT");
    SaveInfo info;
    CHECK(restarted.info("SLOT", info) && info.title == "old" && info.attribute == 3);
    CHECK(contents(root / "SLOT/A.BIN") == "aXcde");
    CHECK(!fs::exists(root / "SLOT/B.BIN"));
    CHECK(std::distance(fs::directory_iterator(root), fs::directory_iterator{}) == 1);
}

constexpr u32 opd = 0x20000, dir = 0x20100, file = 0x20200, buffer = 0x20300;
constexpr u32 list = 0x20400, data = 0x20500, param = 0x21000, user = 0xABCD1234;
static PPUContext cpu{};
static void call(const char* name, std::initializer_list<u64> args, u32 expected = OK) {
    auto fn = import_lookup(name);
    CHECK(fn);
    std::copy(args.begin(), args.end(), cpu.r + 3);
    fn(cpu, g_mem);
    if (u32(cpu.r[3]) != expected)
        std::fprintf(stderr, "%s returned %08X, expected %08X\n", name, u32(cpu.r[3]), expected);
    CHECK(u32(cpu.r[3]) == expected);
    CHECK(cpu.r[1] == 0x2f000 && cpu.r[2] == 0x1234);
}

enum Mode { create_save, abandon_save, load_save };
static Mode mode;
static int calls;
static PPU_FUNC(status_cb) {
    const u32 res = A32(0), get = A32(1), set = A32(2);
    CHECK(calls++ == 0 && ctx.r[2] == 0x4321 && ld32(P(res + 16)) == user);
    CHECK(ld32(P(get)) && !strcmp((char*)P(get + 0x20), "SLOT"));
    CHECK(ld32(P(get + 4)) == (mode == create_save));
    if (mode == create_save) {
        st32(P(set), param);
        return;
    }
    CHECK(!strcmp((char*)P(get + 0x40), "Test title"));
    CHECK(ld64(P(get + 16)) > 0 && ld32(P(get + 0x540)) == 7);
    CHECK(ld32(P(get + 0x65c)) == 1 && ld32(P(get + 0x660)) == 1);
    CHECK(ld32(P(get + 0x664)) == list && ld64(P(list + 8)) == 5);
    CHECK(ld64(P(list + 24)) > 0 && !strcmp((char*)P(list + 40), "GAME.DAT"));
}
static PPU_FUNC(file_cb) {
    const u32 res = A32(0), get = A32(1), set = A32(2);
    CHECK(ld32(P(res + 16)) == user);
    if (++calls == 3) {
        CHECK(ld32(P(get)) == (mode == load_save ? 3 : 5));
        st32(P(res), mode == abandon_save ? u32(-2) : 1);
        return;
    }
    CHECK(calls == 2 && !ld32(P(get)));
    st32(P(set), mode == load_save ? 0 : 1);
    st32(P(set + 0x1c), file);
    st32(P(set + 0x20), mode == load_save ? 2 : 0);
    st32(P(set + 0x24), 5);
    st32(P(set + 0x28), 5);
    st32(P(set + 0x2c), data);
}

static PPU_FUNC(trophy_cb) {
    CHECK(A32(0) == ld32(P(0x22010)) && A32(1) == 2 && !A32(2) && !A32(3) && A32(4) == user);
    ctx.r[3] = calls++ ? 0 : u32(-1);
}

static void guest_saves(const fs::path& root) {
    CHECK(!setenv("KZ_DISC", root.c_str(), 1));
    auto app = root / "PS3_GAME/USRDIR";
    fs::create_directories(app);
    mem_init(); mem_commit(0x20000, 0x10000);
    fs_init((app / "synthetic").c_str(), (root / "user").c_str());
    static PPUFunc* table[] = {status_cb, file_cb, trophy_cb};
    kz_func_table = table;
    kz_game.text_begin = 0x10000; kz_game.text_end = 0x10000 + 4 * std::size(table);
    for (u32 i = 0; i < std::size(table); ++i) {
        st32(P(opd + 8*i), 0x10000 + 4*i);
        st32(P(opd + 8*i + 4), 0x4321);
    }
    cpu.r[1] = 0x2f000; cpu.r[2] = 0x1234;
    st64(P(cpu.r[1] + 0x70), user);
    strcpy((char*)P(dir), "SLOT"); strcpy((char*)P(file), "GAME.DAT");
    strcpy((char*)P(param), "Test title"); st32(P(param + 0x500), 7);
    st32(P(buffer + 4), 1); st32(P(buffer + 0x20), 56); st32(P(buffer + 0x24), list);
    std::initializer_list<u64> args = {1, 0, dir, 0, buffer, opd, opd + 8, 0};
    auto saves = root / "user/dev_hdd0/home/00000001/savedata";
    fs::create_directories(saves.parent_path());
    CHECK(write_file_synced(saves, "blocked", 7));
    call("cellSaveDataUserAutoSave", args, 0x8002B402);
    CHECK(fs::remove(saves));
    call("cellSaveDataDelete2", {0}, 0x8002B40B);
    for (auto m : {create_save, abandon_save, load_save}) {
        calls = 0; mode = m;
        memcpy(P(data), m == create_save ? "hello" : "-----", 5);
        call(m == load_save ? "cellSaveDataUserAutoLoad" : "cellSaveDataUserAutoSave", args,
             m == abandon_save ? 0x8002B401 : OK);
        CHECK(calls == 3);
        CHECK(contents(root / "user/dev_hdd0/home/00000001/savedata/SLOT/GAME.DAT") == "hello");
    }
    CHECK(!memcmp(P(data), "llo--", 5));
    call("cellSaveDataDelete2", {0}, 1); // no UI: never confirm deletion
    fs::create_directory_symlink(saves / "SLOT", saves / "LINK");
    strcpy((char*)P(dir), "LINK");
    call("cellSaveDataUserAutoLoad", args, 0x8002B402);
    strcpy((char*)P(dir), "../X");
    call("cellSaveDataUserAutoSave", args, 0x8002B404);
}

static void guest_trophies(const fs::path& root) {
    const auto set = root / "PS3_GAME/TROPDIR/TEST00001_00";
    fs::create_directories(set);
    const std::string conf = R"(<trophy id="000" ttype="P" pid="-1"/><trophy id="001" ttype="B" pid="000"/>)";
    const std::string text = R"(<trophy id="001"><name>A &amp; B</name><detail>First</detail></trophy>)";
    const size_t begin = 64 + 2 * 64;
    std::vector<u8> trp(begin + conf.size() + text.size());
    st32(trp.data(), 0xDCA24D00); st32(trp.data() + 4, 1); st64(trp.data() + 8, trp.size());
    st32(trp.data() + 16, 2); st32(trp.data() + 20, 64);
    auto entry = [&](size_t pos, const char* name, size_t offset, const std::string& value) {
        strcpy((char*)trp.data() + pos, name);
        st64(trp.data() + pos + 32, offset); st64(trp.data() + pos + 40, value.size());
        memcpy(trp.data() + offset, value.data(), value.size());
    };
    entry(64, "TROPCONF.SFM", begin, conf);
    entry(128, "TROP.SFM", begin + conf.size(), text);
    CHECK(write_file_synced(set / "TROPHY.TRP", trp.data(), trp.size()));
    constexpr u32 id = 0x22000, context = id + 16, handle = id + 20, flags = id + 24, count = id + 40;
    strcpy((char*)P(id), "TEST00001");
    auto progress = root / "user/dev_hdd0/home/00000001/trophy/TEST00001_00.txt";
    for (int pass = 0; pass < 2; ++pass) {
        call("sceNpTrophyInit", {});
        call("sceNpTrophyCreateContext", {context,id,0,0});
        call("sceNpTrophyCreateHandle", {handle});
        u32 c = ld32(P(context)), h = ld32(P(handle));
        calls = 0;
        call("sceNpTrophyRegisterContext", {c,h,opd + 16,user,0}, 0x8002290F);
        call("sceNpTrophyGetTrophyUnlockState", {c,h,flags,count}, 0x80022904);
        call("sceNpTrophyRegisterContext", {c,h,opd + 16,user,0});
        CHECK(calls == 2);
        call("sceNpTrophyGetTrophyUnlockState", {c,h,flags,count});
        CHECK(ld32(P(count)) == 2 && ld32(P(flags)) == (pass ? 3 : 0));
        if (!pass) {
            fs::create_directories(progress); // rename must fail, leaving both trophies locked
            call("sceNpTrophyUnlockTrophy", {c,h,1,count}, 0x80022909);
            call("sceNpTrophyGetTrophyUnlockState", {c,h,flags,count});
            TrophyNotice notice;
            CHECK(!ld32(P(flags)) && !trophy_take_notice(notice));
            CHECK(fs::remove(progress));
            call("sceNpTrophyUnlockTrophy", {c,h,1,count});
            CHECK(ld32(P(count)) == 0 && contents(progress).starts_with("0 "));
            CHECK(trophy_take_notice(notice) && notice.id == 1 && notice.name == "A & B");
            CHECK(trophy_take_notice(notice) && notice.id == 0 && notice.grade == 'P');
        }
        call("sceNpTrophyUnlockTrophy", {c,h,1,count}, 0x80022915);
        strcpy((char*)P(id), "../BADSET");
        call("sceNpTrophyCreateContext", {context,id,0,0}, 0x80022906);
        strcpy((char*)P(id), "TEST00001");
        call("sceNpTrophyTerm", {});
    }
}

int main() {
    auto pattern = (fs::temp_directory_path() / "kz-storage-XXXXXX").string();
    if (!mkdtemp(pattern.data())) return 1;
    fs::path root(pattern);
    int result = 0;
    try {
        files(root);
        recovery(root / "recovery");
        guest_saves(root);
        guest_trophies(root);
    } catch (int error) { result = error; }
    catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); result = 1; }
    fs::remove_all(root);
    return result;
}
