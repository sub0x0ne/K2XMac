#include "sysutil.h"
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <cstdlib>

static unsigned calls;
static PPU_FUNC(callback) {
    if (ctx.r[3] != 0x131 || ctx.r[4] || ctx.r[5] != 123) std::abort();
    ++calls;
}
int main() {
    mem_init(); mem_commit(0x20000, 0x10000);
    PPUContext c{}; c.r[1] = 0x2f000;
    PPUFunc* table[] = {callback};
    kz_func_table = table;
    kz_game.text_begin = 0x10000; kz_game.text_end = 0x10004;
    st32(g_mem + 0x20000, 0x10000);
    auto call = [&](const char* name, std::initializer_list<u64> args) {
        auto fn = import_lookup(name);
        if (!fn) { std::fprintf(stderr, "missing %s\n", name); std::exit(1); }
        std::copy(args.begin(), args.end(), c.r+3);
        fn(c, g_mem);
        return u32(c.r[3]);
    };
    constexpr u32 info = 0x21000;
    if (call("cellPadGetInfo2", {info}) != 0x80121103) return 8;
    if (call("cellPadInit", {7}) || call("cellPadInit", {7}) != 0x80121101) return 9;
    if (call("cellPadGetInfo2", {info}) || ld32(g_mem+info) != 7 || ld32(g_mem+info+4)) return 10;
    if (call("cellPadSetPortSetting", {0, 2}) || call("cellPadSetPortSetting", {7, 2}) != 0x80121104) return 15;
    if (call("cellPadGetInfo2", {info}) || ld32(g_mem + info + 40) != 2) return 16;
    if (call("cellPadGetData", {0,info}) != 0x80121107 || ld32(g_mem+info)) return 11;
    if (call("cellPadEnd", {})) return 12;
    if (call("cellKbInit", {1}) || call("cellKbGetInfo", {info}) || ld32(g_mem+info+4) || call("cellKbEnd", {})) return 13;
    if (call("cellMouseInit", {1}) || call("cellMouseGetInfo", {info}) || ld32(g_mem+info+4) || call("cellMouseEnd", {})) return 14;
    if (call("sceNpInit", {}) || call("sceNpInit", {}) != 0x8002AA02 || call("sceNpTerm", {})) return 17;
    st32(g_mem + info, 99);
    if (call("cellNetCtlInit", {}) || call("cellNetCtlGetState", {info}) || ld32(g_mem+info) || call("cellNetCtlTerm", {})) return 18;
    if (call("cellSysutilRegisterCallback", {0,0x20000,123})) return 2;
    sysutil_menu(true);
    if (calls || call("cellSysutilCheckCallback", {}) || calls != 1 || c.r[1] != 0x2f000) return 3;
    if (call("cellSysutilUnregisterCallback", {0})) return 4;
    sysutil_menu(false);
    if (call("cellSysutilCheckCallback", {}) || calls != 1) return 5;
    setenv("TZ", "UTC0", 1); tzset();
    if (call("cellRtcGetCurrentTick", {info}) || !ld64(g_mem+info)) return 19;
    st64(g_mem+info, 62135596800000000ull);
    if (call("cellRtcGetWin32FileTime", {info,info+8}) || ld64(g_mem+info+8) != 116444736000000000ull) return 20;
    if (call("cellRtcFormatRfc2822LocalTime", {info+32,info}) ||
        std::strcmp((char*)g_mem+info+32, "Thu, 01 Jan 1970 00:00:00 +0000")) return 21;
    if (call("cellRtcGetDayOfWeek", {1970,1,1}) != 4 || call("cellRtcGetCurrentClockLocalTime", {info})) return 22;
    if (call("cellOskDialogSetKeyLayoutOption", {0}) != 0x8002B105) return 23;
    std::memset(g_mem+info, 0, 64); st32(g_mem+info+8, 32);
    if (call("cellOskDialogLoadAsync", {0,info+16,info}) || call("cellOskDialogUnloadAsync", {info+32}) || ld32(g_mem+info+32) != 1) return 24;
    if (call("cellOskDialogAbort", {}) != 0x8002B102) return 25;
    auto h = call("_sys_heap_create_heap", {0,0x10000,0,0});
    auto ptr = call("_sys_heap_memalign", {h,128,32});
    if (!h || !ptr || (ptr & 127)) return 6;
    if (call("_sys_heap_free", {h,ptr}) || call("_sys_heap_delete_heap", {h})) return 7;
}
