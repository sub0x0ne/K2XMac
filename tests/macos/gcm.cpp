// A real guest command stream. The queue, not the test, must write colour and reference.
#include "gcm.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <thread>

#if defined(KZ_MOLTENVK) && !defined(KZ_UPSTREAM_GPU)
#include "macos/moltenvk.h"
#endif
#define CHECK(v) do { if (!(v)) { fprintf(stderr,"failed: %s\n", #v); std::_Exit(1); } } while (0)
int main() {
    mem_init();
    constexpr u32 out = 0x10000, io = 0x100000, local = 0xc0000000;
    mem_commit(out, 65536); mem_commit(io, 1 << 20);
    PPUFunc* table[8]{};
    PPUImportEntry imports[] = {{"test",0,0,0x10000},{"test",0,0,0x10010}};
    kz_game.text_begin = 0x10000; kz_game.text_end = 0x10020;
    kz_game.imports = imports; kz_game.import_count = 2; kz_func_table = table;
    PPUContext c{};
    auto call = [&](const char* name, std::initializer_list<u64> args) {
        auto f = import_lookup(name); CHECK(f);
        std::copy(args.begin(), args.end(), c.r+3); f(c, g_mem); return u32(c.r[3]);
    };
    CHECK(call("_cellGcmInitBody", {out,0x20000,0x100000,io}) == 0);
    const auto ctl = call("cellGcmGetControlRegister", {});
    CHECK(ctl && ld32(g_mem+out));
    CHECK(call("cellGcmSetTileInfo", {0,0,1,65536,256,0,0,0}) == 0x80210004);
    CHECK(call("cellGcmSetTileInfo", {0,0,0,65536,256,0,0,0}) == 0);
    CHECK(call("cellGcmBindTile", {0}) == 0);
    CHECK(call("cellGcmUnbindTile", {0}) == 0);
    CHECK(call("cellGcmBindTile", {99}) == 0x80210003);
    CHECK(call("cellGcmBindZcull", {99}) == 0x80210003);
    CHECK(call("cellGcmMapMainMemory", {0x400000,0x200000,out+8}) == 0);
    CHECK(call("cellGcmAddressToOffset", {0x500004,out+12}) == 0);
    CHECK(ld32(g_mem+out+12) == ld32(g_mem+out+8) + 0x100004);
    CHECK(call("cellGcmUnmapEaIoAddress", {0x400000}) == 0);
    CHECK(call("cellGcmAddressToOffset", {0x500004,out+12}) != 0);
    constexpr u32 w = 64, h = 32, pitch = 320, offset = 0x10000;
    CHECK(call("cellGcmSetDisplayBuffer", {0,offset,pitch,w,h}) == 0);
    auto reg = [=](u32 i) { return std::atomic_ref<u32>(*reinterpret_cast<u32*>(g_mem+ctl+i)); };
    u32 at = 0x1000;
    auto send = [&](u32 v) { st32(g_mem+io+at,v); at += 4; };
    auto set = [&](u32 method, u32 value) { send(1u<<18 | method); send(value); };
    set(0x194, 0xfeed0000); set(0x200, w<<16); set(0x204, h<<16);
    set(0x208, 0x108); set(0x20c, pitch); set(0x210, offset); set(0x220,1);
    for (u32 color : {0xff13579bu, 0xffc97b08u}) {
        send(2u<<18 | 0x1d90); send(color); send(0xf0);
        set(0xe944,0); set(0x50,color);
        reg(0).store(bs(at));
        while (reg(8).load() != bs(color)) std::this_thread::yield();
        for (u32 y=0; y<h; ++y) {
            u8* row = g_mem+local+offset+y*pitch;
            for (u32 x=0; x<w; ++x) CHECK(ld32(row+4*x)==color);
            CHECK(ld32(row+4*w) == 0);
        }
    }
    CHECK(gcm_flips()==2);
#if defined(KZ_MOLTENVK) && !defined(KZ_UPSTREAM_GPU)
    CHECK(mvk_completed_clears()==2);
#endif
    fprintf(stderr,"two FIFO clears, %u pixels verified; row padding preserved\n", 2*w*h);
    std::_Exit(0); // driver threads live for the lifetime of the host
}
