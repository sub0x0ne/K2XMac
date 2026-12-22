#include "runtime.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr,"%d: %s\n",__LINE__,#x); std::exit(1); } } while (0)
int main() {
    mem_init(); mem_commit(0x20000, 0x20000);
    PPUContext c{};
    auto call = [&](const char* name, std::initializer_list<u64> args) {
        auto fn = import_lookup(name);
        if (!fn) { std::fprintf(stderr,"missing %s\n",name); std::exit(2); }
        std::fill_n(c.r+3,8,0); std::copy(args.begin(),args.end(),c.r+3);
        fn(c,g_mem); return u32(c.r[3]);
    };
    const u32 p = 0x30000, len = p+64, uri = p+128;
    REQUIRE(call("cellHttpCreateClient",{p})==0x80710002);
    REQUIRE(!call("cellHttpInit",{0x20000,65536}));
    REQUIRE(call("cellHttpInit",{0x20000,65536})==0x80710001);
    REQUIRE(!call("cellHttpCreateClient",{p}));
    u32 client = ld32(g_mem+p);
    REQUIRE(!call("cellHttpClientSetSendTimeout",{client,50000}));
    std::memcpy(g_mem+p+32,"GET",4); st32(g_mem+uri+4,p+40);
    std::memcpy(g_mem+p+40,"offline.invalid",16);
    REQUIRE(!call("cellHttpCreateTransaction",{p+4,client,p+32,uri}));
    u32 tx = ld32(g_mem+p+4);
    REQUIRE(!call("cellHttpRequestSetContentLength",{tx,0}));
    st32(g_mem+len,55);
    REQUIRE(call("cellHttpSendRequest",{tx,0,0,len})==0x80710532 && !ld32(g_mem+len));
    REQUIRE(call("cellHttpRecvResponse",{tx,p,16,len})==0x80710013);
    REQUIRE(call("cellHttpResponseGetStatusCode",{tx,p})==0x80710013);
    REQUIRE(call("cellHttpResponseGetContentLength",{tx,p})==0x80710013);
    REQUIRE(!call("cellHttpDestroyTransaction",{tx}));
    REQUIRE(call("cellHttpDestroyTransaction",{tx})==0x80710011);
    REQUIRE(!call("cellHttpDestroyClient",{client})); REQUIRE(!call("cellHttpEnd",{}));
    const auto sock = call("socket",{2,1,6});
    st32(g_mem+len,4);
    REQUIRE(!call("getsockopt",{sock,65535,0x1008,p,len}) && ld32(g_mem+p)==1);
    REQUIRE(!call("sys_net_get_sockinfo",{sock,p,1}) && ld32(g_mem+p)==sock && ld32(g_mem+p+4)==6);
    REQUIRE(call("getpeername",{sock,p,len})==~0u);
    REQUIRE(ld32(g_mem+call("_sys_net_errno_loc",{}))==57);
    REQUIRE(call("shutdown",{sock,2})==~0u);
    REQUIRE(!call("gethostbyaddr",{p,4,2}));
    st32(g_mem+p,sock); st16(g_mem+p+4,1);
    REQUIRE(!call("socketpoll",{p,1,0}) && !ld16(g_mem+p+6));
    REQUIRE(!call("socketclose",{sock}));
    REQUIRE(call("socketpoll",{p,1,0})==1 && ld16(g_mem+p+6)==0x20);
}
