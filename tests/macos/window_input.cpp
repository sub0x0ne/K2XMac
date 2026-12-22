#include "runtime.h"
#include "macos/window.h"
#include <cstdio>
#include <cstdlib>
#include <string_view>

static bool hardware;
static constexpr u32 data=0x20000;
static u32 call(const char* name,u32 first,u32 second=0) {
    PPUContext c{}; c.r[3]=first; c.r[4]=second;
    auto fn=import_lookup(name); if (!fn) std::abort();
    fn(c,g_mem); return u32(c.r[3]);
}
void check_input(unsigned d1,unsigned d2,int lx=128,int ly=128) {
    auto word=[](unsigned i){return ld16(g_mem+data+4+2*i);};
    const u32 result=call("cellPadGetData",0,data);
    if (result || ld32(g_mem+data)!=24 || word(2)!=d1 || word(3)!=d2 || word(6)!=lx || word(7)!=ly) {
        std::fprintf(stderr,"expected %x/%x %d,%d; read %08x %x/%x %d,%d\n",d1,d2,lx,ly,result,word(2),word(3),word(6),word(7));
        std::_Exit(1);
    }
}
void check_native(bool hardware);
int main(int argc,char** argv) {
    hardware=argc==2 && std::string_view(argv[1])=="--hardware";
    mem_init(); mem_commit(data,65536);
    run_metal_window([](void*) {
        if (call("cellPadInit",7)!=0) std::_Exit(1);
        check_native(hardware);
        if (call("cellPadEnd",0)!=0) std::_Exit(1);
    },true);
    std::fprintf(stderr,"native window input test passed\n");
}
