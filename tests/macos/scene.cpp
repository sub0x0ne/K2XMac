// Original geometry, submitted through the same guest memory and FIFO as GCM.
#include "gcm.h"
#include "macos/moltenvk.h"
#include <string_view>
#include <algorithm>
#include <cmath>
#include <chrono>
#include <ImageIO/ImageIO.h>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "scene:%d: %s\n", __LINE__, #x); std::_Exit(1); } } while (0)
namespace {
constexpr u32 io = 0x100000, local = 0xc0000000, surface = 0x10000;
constexpr u32 vb = 0x1000000, ib = 0x1200000, shader = 0x1300000;
u32 w = 96, h = 64, pitch, ctl, at = 0x1000;
auto reg(u32 i) { return std::atomic_ref<u32>(*reinterpret_cast<u32*>(g_mem + ctl + i)); }
void emit(u32 value) { CHECK(at < 0x100000); st32(g_mem+io+at,value); at += 4; }
void set(u32 m, u32 value) { emit((1u << 18) | m); emit(value); }
void init() {
    mem_init(); mem_commit(0x10000,65536); mem_commit(io,1<<20);
    static PPUFunc* table[8]{};
    static PPUImportEntry imports[] = {{"test",0,0,0x10000},{"test",0,0,0x10010}};
    kz_game.text_begin=0x10000; kz_game.text_end=0x10020;
    kz_game.imports=imports; kz_game.import_count=2; kz_func_table=table;
    auto call = [](const char* name, std::initializer_list<u64> args) {
        PPUContext c{}; auto f = import_lookup(name); CHECK(f);
        std::copy(args.begin(),args.end(),c.r+3); f(c,g_mem); return u32(c.r[3]);
    };
    CHECK(!call("_cellGcmInitBody",{0x10000,0x100000,0x100000,io}));
    ctl = call("cellGcmGetControlRegister",{}); CHECK(ctl);
    pitch = w*4+64;
    CHECK(!call("cellGcmSetDisplayBuffer",{0,surface,pitch,w,h}));
    set(0x194,0xfeed0000); set(0x200,w<<16); set(0x204,h<<16);
    set(0x208,0x148); set(0x20c,pitch); set(0x210,surface); set(0x220,1);
    set(0xa6c,0x201); set(0xa70,1); set(0xa74,1);
    set(0x1d8c,0xffffff00); set(0x1d90,0xff0b1933); set(0x1d94,0xf3);
}
// NV40 pass-through vertex program and a MOV of interpolated COL0 to R0.
void program(bool sampled=false) {
    set(0x1e9c,0);
    auto move = [](u32 dst, u32 input, bool last) {
        set(0xb80,0x401f9c6c); set(0xb80,0x0040000d | input<<8);
        set(0xb80,0x8106c083); set(0xb80,0x6041ff80 | dst<<2 | last);
    };
    move(0,0,false); move(sampled ? 7 : 1,sampled ? 8 : 3,true); set(0x1ea0,0);
    const u32 swizzle = 0xe4u<<9;
    u32 words[] = {((sampled ? 0x17u : 1u)<<24) | ((sampled ? 4u : 1u)<<13) | (15u<<9) | 1u,
        1u | swizzle | (7u<<18) | (0xe4u<<21),swizzle,swizzle};
    const u32 address=shader+(sampled ? 64 : 0);
    for (int i=0;i<4;++i) st32(g_mem+local+address+i*4, std::rotl(words[i],16));
    set(0x8e4,address|1); set(0x1d60,0x440);
}
struct Vertex { float x,y,z; u32 rgb; float u=0,v=0,r=0; };
std::vector<Vertex> vertices;
std::vector<u16> indices;
void quad(float x, float y, float right, float bottom, float z, u32 rgb) {
    const u32 n = vertices.size();
    vertices.insert(vertices.end(), {{x,y,z,rgb},{right,y,z,rgb},{right,bottom,z,rgb},{x,bottom,z,rgb}});
    for (u32 i : {0,1,2,2,3,0}) indices.push_back(u16(n+i));
}
void submit(bool sampled=false, bool flip=true, bool customUV=false, u32 bank=0) {
    CHECK(vertices.size() <= 65535 && indices.size()*2 < shader-ib);
    // Multiple queued draws may use separate geometry before the FIFO runs.
    const u32 vertexBase = (sampled ? 0x1500000 : vb)+bank*0x400000;
    const u32 indexBase = (sampled ? 0x1700000 : ib)+bank*0x400000;
    u32 p = local+vertexBase;
    for (auto v : vertices) {
        float fields[] = {2*v.x/w-1, 1-2*v.y/h, 2*v.z-1, 1,
            ((v.rgb>>16)&255)/255.f, ((v.rgb>>8)&255)/255.f, (v.rgb&255)/255.f, 1};
        if (sampled) { fields[4] = v.x/w; fields[5] = v.y/h; fields[6] = 0; }
        if (customUV) { fields[4]=v.u; fields[5]=v.v; fields[6]=v.r; }
        for (float f : fields) { st32(g_mem+p,std::bit_cast<u32>(f)); p+=4; }
    }
    for (u32 i=0;i<indices.size();++i) st16(g_mem+local+indexBase+2*i, indices[i]);
    set(0x1680,vertexBase); set(sampled ? 0x16a0 : 0x168c,vertexBase+16); set(0x1740,0x2042); set(sampled ? 0x1760 : 0x174c,0x2042);
    set(0x181c,indexBase); set(0x1820,0x10); set(0x1808,5);
    for (u32 start=0;start<indices.size();start+=256) {
        auto count=std::min<u32>(256,indices.size()-start);
        set(0x1824,((count-1)<<24)|start);
    }
    set(0x1808,0);
    if (!flip) { vertices.clear(); indices.clear(); return; }
    set(0xe944,0); set(0x50,at);
    reg(0).store(bs(at));
    while (reg(8).load()!=bs(at-8)) std::this_thread::yield();
}
u32 pixel(u32 x,u32 y) { return ld32(g_mem+local+surface+pitch*y+4*x); }
}
#include "textures.h"
void texture_test() {
    init(); program(true);
    constexpr u32 texture = 0x1400000;
    const u32 colors[] = {0xfffc4336,0xff128a29,0xff1133dd,0x88f0c010};
    for (u32 i=0;i<4;++i) st32(g_mem+local+texture+(i/2)*64+(i%2)*4,colors[i]);
    set(0x1a00,texture); set(0x1a04,0x1a529); set(0x1a08,0x00030303);
    set(0x1a0c,0x80078000); set(0x1a10,0xaae4); set(0x1a14,0x01012000);
    set(0x1a18,0x20002); set(0x1a1c,0); set(0x1840,0x100040);
    quad(0,0,w,h,.5f,0);
    submit(true);
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x)
        CHECK(pixel(x,y) == colors[2*(y>=h/2)+(x>=w/2)]);
    const auto initial = mvk_stats();
    st32(g_mem+local+texture,0xff349ab2);
    set(0x1d94,0xf3); submit(true);
    CHECK(pixel(0,0)==0xff349ab2 && pixel(w-1,h-1)==colors[3]);
    CHECK(mvk_completed_draws()==2 && mvk_stats().uploads==initial.uploads+1);
    CHECK(mvk_stats().allocations==initial.allocations);
    std::fprintf(stderr,"padded texture: %u samples verified\n",w*h);
    std::_Exit(0);
}
static void mrt_test() {
    w=95; init(); program();
    constexpr u32 extra=0x80000;
    const u32 dma[]={0x18c,0x1b4,0x1b8}, pitches[]={0x21c,0x280,0x284}, offsets[]={0x218,0x288,0x28c};
    for (u32 n=0;n<3;++n) {
        set(dma[n],0xfeed0000); set(pitches[n],pitch+16*n); set(offsets[n],extra+n*0x10000);
    }
    set(0x220,0x1f); set(0x1d90,0x00112233); set(0x1d94,0xf3);
    // Four independent MOVs to R0, R2, R3 and R4. Target C keeps clear alpha.
    u32 p=local+shader+256;
    auto word=[&](u32 v){st32(g_mem+p,std::rotl(v,16));p+=4;};
    const u32 registers[]={0,2,3,4};
    for (u32 i=0;i<4;++i) {
        word(0x01001e00 | (registers[i]<<1) | (i==3));
        word(2 | 0xe4u<<9 | 7u<<18 | 0xe4u<<21); word(0xe4u<<9); word(0xe4u<<9);
        for (u32 c=0;c<4;++c) word(std::bit_cast<u32>((c==i || c==3) ? 1.f : 0.f));
    }
    set(0x8e4,(shader+256)|1); set(0x370,0xfef0);
    quad(0,0,w,h,.5f,0); submit();
    const u32 expected[]={0xffff0000,0xff00ff00,0x000000ff,0xff000000};
    for (u32 i=0;i<4;++i) {
        auto* data=g_mem+local+(i ? extra+(i-1)*0x10000 : surface);
        const auto stride=pitch+(i ? 16*(i-1) : 0);
        for (u32 y=0;y<h;++y) {
            for (u32 x=0;x<w;++x) CHECK(ld32(data+stride*y+x*4)==expected[i]);
            for (u32 x=w*4;x<stride;++x) CHECK(!data[stride*y+x]);
        }
    }
    CHECK(mvk_completed_draws()==1);
    // Reconfigure the same microcode for 2 and 3 attachments before going
    // back to one. Outputs must not be inherited from the previous pipeline.
    for (u32 en : {0x13u,0x17u}) {
        set(0x220,en); set(0x1d94,0xf3); submit();
        CHECK(pixel(w-1,h-1)==expected[0] && ld32(g_mem+local+extra)==expected[1]);
        if (en==0x17) CHECK(ld32(g_mem+local+extra+0x10000)==expected[2]);
    }
    set(0x220,1); set(0x1d94,0xf3); program(); submit();
    CHECK(pixel(w-1,h-1)==0xff000000 && ld32(g_mem+local+extra)==expected[1]);
    // Switch between B and C without changing dimensions or programs.
    // This checks that reused descriptors point at the current output and
    // report counts stay in FIFO order across a combined submission.
    for (u32 slot : {1u,2u,1u}) {
        const auto before=mvk_stats();
        vertices.clear(); indices.clear(); program();
        set(0x17c8,1); set(0x17cc,1);
        set(0x220,0x1f); set(0x1d94,0xf3); set(0x8e4,(shader+256)|1);
        quad(0,0,w,h,.5f,0); submit(false,false);
        set(0x1800,0x1000040);
        set(0x220,1); set(0x1d94,0xf3); program(true);
        set(0x1a00,extra+(slot-1)*0x10000); set(0x1a04,0x1a529); set(0x1a08,0x30303);
        set(0x1a0c,0x80078000); set(0x1a10,0xaae4); set(0x1a14,0x02022000);
        set(0x1a18,w<<16|h); set(0x1a1c,0); set(0x1840,0x100000+pitch+16*(slot-1));
        quad(0,0,w,h,.5f,0); submit(true,false);
        set(0x1800,0x1000050); set(0xe944,0); set(0x50,at); reg(0).store(bs(at));
        while (reg(8).load()!=bs(at-8)) std::this_thread::yield();
        auto* reports=g_mem+gcm_report_ea(0x66626660,0x40);
        CHECK(ld32(reports+8)==w*h && ld32(reports+24)==2*w*h);
        for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x) CHECK(pixel(x,y)==expected[slot]);
        auto after=mvk_stats();
        CHECK(after.directSamples==before.directSamples+1 && after.uploads==before.uploads);
        CHECK(after.submissions==before.submissions+1);
    }
    std::fprintf(stderr,"four independent outputs: %u pixels and padding verified; direct B/C/B sampling passed\n",4*w*h);
    std::_Exit(0);
}
// Resolve an antialiased surface, then use its pixels as a texture in a
// separate pass. The sample centre of column 30 lies on the edge.
static void multipass_test() {
    init(); program();
    constexpr u32 intermediate = 0x1400000;
    const auto stride = 8*w+64;
    set(0x208,0x4148); set(0x20c,stride); set(0x210,intermediate);
    set(0x1d90,0xff000000); set(0x1d94,0xf3);
    quad(0,0,30.5f,h,.5f,0xffffff); submit(false,false);
    set(0x208,0x148); set(0x20c,pitch); set(0x210,surface);
    set(0x1d90,0xffaa0000); set(0x1d94,0xf3);
    program(true);
    set(0x1a00,intermediate); set(0x1a04,0x1a529); set(0x1a08,0x30303);
    set(0x1a0c,0x80078000); set(0x1a10,0xaae4); set(0x1a14,0x01012000);
    set(0x1a18,w<<16|h); set(0x1a1c,0); set(0x1840,0x100000|stride);
    quad(0,0,w,h,.5f,0); submit(true);
    CHECK(mvk_completed_draws()==2);
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x) {
        const auto p=pixel(x,y);
        CHECK(p==ld32(g_mem+local+intermediate+stride*y+x*4));
        if (x==30) CHECK(p==0xff808080 || p==0xff7f7f7f);
        else CHECK(p==(x<30 ? 0xffffffffu : 0xff000000u));
    }
    // The resolved image must be consumed by the shader, not round-tripped
    // through an upload. Both surfaces still need guest-visible contents.
    CHECK(mvk_stats().uploads==0);
    auto initial=mvk_stats();
    CHECK(initial.directSamples==1 && initial.submissions==2 && initial.readbacks==3); // init clear + linked pair
    // Alternate between single sample and MSAA at the same address. Change
    // the source each time, then switch to an overlapping subregion and a
    // post-reference CPU update. Neither may sample the old attachment.
    for (u32 i=0;i<5;++i) {
        vertices.clear(); indices.clear();
        auto before=mvk_stats();
        const u32 rgb=0x12601b+i*0x130207;
        set(0x208,i==2 ? 0x4148 : 0x148); set(0x20c,stride); set(0x210,intermediate);
        set(0x1d90,0xff000000); set(0x1d94,0xf3);
        program(); quad(0,0,w/2,h,.5f,rgb); submit(false,false);
        if (i==4) {
            set(0x50,at); reg(0).store(bs(at));
            while (reg(8).load()!=bs(at-8)) std::this_thread::yield();
            CHECK(ld32(g_mem+local+intermediate)==(0xff000000|rgb));
            st32(g_mem+local+intermediate,0xff1122ee);
        }
        set(0x208,0x148); set(0x20c,pitch); set(0x210,surface); set(0x1d94,0xf3);
        program(true);
        set(0x1a00,intermediate+(i==3 ? w*2 : 0));
        set(0x1a18,((i==3 ? w/2 : w)<<16)|h);
        quad(0,0,w,h,.5f,0); submit(true);
        const auto after=mvk_stats();
        CHECK(after.directSamples-before.directSamples==(i<3 ? 1 : 0));
        CHECK(after.submissions-before.submissions==(i<3 ? 1 : 2));
        CHECK(after.uploads-before.uploads==(i<3 ? 0 : 1));
        CHECK(after.readbacks-before.readbacks==2);
        if (i==1) CHECK(after.allocations==before.allocations);
        for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x) {
            const auto expected=i==4 && !x && !y ? 0xff1122eeu :
                i==3 || x>=w/2 ? 0xff000000u : 0xff000000u|rgb;
            if (pixel(x,y)!=expected) std::fprintf(stderr,"pair %u (%u,%u): got %08x expected %08x\n",i,x,y,pixel(x,y),expected);
            CHECK(pixel(x,y)==expected);
        }
    }
    std::fprintf(stderr,"single and 4x MSAA pass links, alias fallback and reference visibility verified\n");
    std::_Exit(0);
}
static void visibility_test() {
    init(); program();
    const u32 reportDma=0x66626660;
    set(0x1a8,reportDma);
    auto request=[](u32 offset){ set(0x1800,0x01000000|offset); };
    auto check=[&](u32 offset,u32 expected){
        auto* p=g_mem+gcm_report_ea(reportDma,offset);
        CHECK(ld64(p)!=0 && ld32(p+12)==0);
        if (ld32(p+8)!=expected) std::fprintf(stderr,"report %x: got %u expected %u\n",offset,ld32(p+8),expected);
        CHECK(ld32(p+8)==expected);
    };
    set(0x17c8,1); set(0x17cc,1);
    // Identical vertices and depth compare LESS. First draw is clipped,
    // second draw is entirely hidden, third exposes just the other half.
    set(0x8c0,w/2<<16);
    auto draw=[] { quad(0,0,w,h,.5f,0xff2222); submit(false,false); };
    draw(); request(0x40);
    set(0x17c8,1); draw(); request(0x50);
    set(0x8c0,w<<16); draw(); request(0x60);
    set(0x17cc,0); set(0xa74,0); draw(); request(0x70);
    set(0x17cc,1); draw(); request(0x80);
    set(0x17c8,1); request(0x90);
    set(0xe944,0); set(0x50,at); reg(0).store(bs(at));
    while (reg(8).load()!=bs(at-8)) std::this_thread::yield();
    check(0x40,w*h/2); check(0x50,0); check(0x60,w*h/2);
    check(0x70,w*h/2); check(0x80,w*h*3/2); check(0x90,0);
    CHECK(mvk_completed_draws()==5);
    std::fprintf(stderr,"verified GPU visibility: clipped %u, hidden 0, cumulative %u, reset 0\n",w*h/2,w*h*3/2);
    std::_Exit(0);
}
static void winding_test() {
    init(); program();
    // Default output routing and cache invalidation used at startup.
    set(0x1fcc,0x6f); set(0x1fd8,1); set(0x1ff0,9); set(0x368,0x1d01);
    quad(0,0,w/2,h,.5f,0xff6622); // clockwise in the framebuffer
    quad(w/2,0,w,h,.5f,0x11bbff);
    for (size_t i=6;i<indices.size();i+=3) std::swap(indices[i],indices[i+1]);
    struct Case { u32 front,face,enabled; bool left,right; };
    constexpr Case cases[]={ {0x901,0x405,1,false,true}, {0x900,0x405,1,true,false},
        {0x901,0x404,1,true,false}, {0x900,0x404,1,false,true},
        {0x901,0x408,1,false,false}, {0x901,0x408,0,true,true} };
    for (auto t:cases) {
        set(0x1834,t.front); set(0x1830,t.face); set(0x183c,t.enabled);
        submit();
        for (u32 x=0;x<w;++x) for (u32 y=0;y<h;++y) {
            u32 expected=x<w/2 ? (t.left ? 0xffff6622 : 0xff0b1933) : (t.right ? 0xff11bbff : 0xff0b1933);
            CHECK(pixel(x,y)==expected);
        }
        set(0x1d94,0xf3);
    }
    // With CCW as front, the left half is the back face. Use a different
    // compare op, mask and reference there. Disabling it reuses front state.
    set(0x328,1); set(0x330,0x207); set(0x348,1);
    set(0x350,0x202); set(0x358,15); set(0x354,0x31); submit();
    CHECK(pixel(0,0)==0xff0b1933 && pixel(w-1,0)==0xff11bbff);
    set(0x1d94,0xf3); set(0x354,0x30); submit();
    CHECK(pixel(0,0)==0xffff6622 && pixel(w-1,0)==0xff11bbff);
    set(0x1d94,0xf3); set(0x350,0x200); set(0x348,0); submit();
    CHECK(pixel(0,0)==0xffff6622 && pixel(w-1,0)==0xff11bbff);
    std::fprintf(stderr,"both windings, face culling and independent back-face stencil verified\n");
    std::_Exit(0);
}
static void startup_test() {
    init(); program(true);
    // Same transform and memory types as the startup blits. Guest I/O
    // addresses are offsets into the main-memory mapping, not local VRAM.
    set(0x1d88,0x1000|h); set(0x1d7c,0xffff0000); set(0x1fec,0);
    set(0xa00,w<<16); set(0xa04,h<<16); set(0x394,0); set(0x398,0x3f800000);
    const float transform[]={w*.5f,h*.5f,.5f,0,w*.5f,-.5f*h,.5f,0};
    for (u32 i=0;i<8;++i) set(0xa20+4*i,std::bit_cast<u32>(transform[i]));
    for (u32 i=0;i<10;++i) set(0xb40+i*4,1);
    set(0xa74,0); set(0x214,surface); set(0x22c,pitch); set(0x198,0xfeed0000);
    set(0x1d90,0xff263449); set(0x1d94,0xf0);
    constexpr u32 code=0x40000, data=0x50000, tex=0x420000;
    std::memcpy(g_mem+io+code,g_mem+local+shader+64,16);
    set(0x8e4,code|2);
    const u32 colors[]={0xfff05d44,0xff44bedd,0xff1122ee,0xff558821};
    for (u32 i=0;i<4;++i) st32(g_mem+local+tex+4*i,colors[i]);
    textures::bind(0xa5,2,2,8,1,0x80078000,0x01012000,0,tex,0x60010101);
    auto* p=g_mem+io+data;
    for (u32 j=0;j<4;++j) {
        float x=j%2,y=j/2;
        for (float f:{2*x-1,1-2*y,0.f,1.f,x,y}) { st32(p,std::bit_cast<u32>(f)); p+=4; }
    }
    set(0x1740,0x1842); set(0x1680,0x80000000|data);
    set(0x1760,0x1822); set(0x16a0,0x80000000|(data+16));
    set(0x1808,6); set(0x1814,0x03000000); set(0x1808,0);
    set(0xe944,0); set(0x50,at); reg(0).store(bs(at));
    while (reg(8).load()!=bs(at-8)) std::this_thread::yield();
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x)
        textures::expect(x,y,colors[2*(y>=h/2)+(x>=w/2)]);
    // Same rectangle expressed as an inline indexed quad, then a fan.
    for (u32 primitive : {8u,7u}) {
        set(0x1d94,0xf0); set(0x1808,primitive);
        if (primitive==8) { set(0x180c,1u<<16); set(0x180c,2u<<16|3); }
        else for (u32 ix:{0u,1u,3u,2u}) set(0x1810,ix);
        set(0x1808,0); set(0xe944,0); set(0x50,at); reg(0).store(bs(at));
        while (reg(8).load()!=bs(at-8)) std::this_thread::yield();
        for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x)
            textures::expect(x,y,colors[2*(y>=h/2)+(x>=w/2)]);
    }
    std::fprintf(stderr,"mapped vertex/fragment data: strip, inline quad, fan and viewport verified\n");
    std::_Exit(0);
}
static void zeta_test() {
    init(); program();
    auto sync=[] {
        set(0x50,at); reg(0).store(bs(at));
        while (reg(8).load()!=bs(at-8)) std::this_thread::yield();
    };
    // The intro initially aliases the colour surface with disabled Z.
    set(0x214,surface); set(0x22c,pitch); set(0x198,0xfeed0000);
    set(0xa74,0); set(0x1d90,0xff345678); set(0x1d94,0xf0); sync();
    CHECK(pixel(1,1)==0xff345678);
    constexpr u32 zeta=0x200000, stride=512;
    auto* z=g_mem+local+zeta;
    std::memset(z,0x5c,stride*h);
    set(0x214,zeta); set(0x22c,stride); set(0xa74,1);
    set(0x1d8c,0xffffff36); set(0x1d94,3); sync();
    CHECK(pixel(1,1)==0xff345678 && ld32(z)==0xffffff36);
    // Draw without a clear, preserving the background and writing guest Z.
    quad(0,0,w/2,h,.25f,0x128543); submit(false,false); sync();
    for (u32 y=0;y<h;++y) {
        for (u32 x=0;x<w;++x) {
            CHECK(pixel(x,y)==(x<w/2 ? 0xff128543 : 0xff345678));
            CHECK(ld32(z+stride*y+4*x)==(x<w/2 ? 0x40000036 : 0xffffff36));
        }
        CHECK(ld32(z+stride*y+4*w)==0x5c5c5c5c);
    }
    // Update just the stencil byte and test the preserved depth on the next draw.
    set(0x1d8c,0x000000ab); set(0x1d94,2); sync();
    CHECK(ld32(z)==0x400000ab && ld32(z+4*(w-1))==0xffffffab);
    quad(0,0,w,h,.5f,0xff5555); submit();
    CHECK(pixel(0,0)==0xff128543 && pixel(w-1,0)==0xffff5555);
    set(0x1d8c,0x60000000); set(0x1d94,1); sync();
    CHECK(ld32(z)==0x600000ab && pixel(w-1,0)==0xffff5555);
    std::fprintf(stderr,"guest Z24S8: pitched clear, load, depth rejection, isolated aspect writes verified\n");
    std::_Exit(0);
}
static void offset_test() {
    init(); program();
    // Draw the exact same triangles twice with strict LESS. A negative bias
    // on only the second draw must turn a failed comparison into a pass.
    for (int mode=0;mode<4;++mode) {
        set(0xa68,0); set(0x380,0);
        set(0x1d94,0xf3); vertices.clear(); indices.clear();
        quad(0,0,w,h,.5f,0x118844); submit(false,false);
        set(0xa68,1); set(0xa78,0);
        set(0xa7c,std::bit_cast<u32>(mode==0 ? 48.f : -48.f));
        if (mode>=2) {
            set(0x380,1); set(0x384,std::bit_cast<u32>(mode==2 ? .6f : .1f));
            set(0x388,std::bit_cast<u32>(.9f));
        }
        set(0x324,0x00010000); // keep green and blue, replace red if closer
        quad(0,0,w,h,.5f,0xff8844); submit(false,true,false,1);
        set(0x324,0x01010101);
        CHECK(pixel(w/2,h/2)==(mode==1 || mode==3 ? 0xffff8844 : 0xff118844));
    }
    std::fprintf(stderr,"signed polygon offset and depth bounds verified\n");
    std::_Exit(0);
}
static void raster_test() {
    init(); program();
    set(0xa74,0);
    // VP outputs attribute 0 for position and constant 5 for colour.
    set(0x1e9c,0);
    for (u32 word : {0x401f9c6cu,0x0040000du,0x8106c083u,0x6041ff80u,
                     0x401f9c6cu,0x0040500du,0x8186c083u,0x6041ff85u}) set(0xb80,word);
    auto draw = [](float alpha, bool last=false) {
        set(0x1efc,5);
        for (float f : {1.f,1.f,0.f,alpha}) set(0x1f00,std::bit_cast<u32>(f));
        quad(0,0,w,h,0.5f,0); submit(false,last);
    };
    // Replace only the low nibble of the stencil within a clipped rectangle.
    set(0x8c0,72u<<16|8); set(0x8c4,40u<<16|12);
    set(0x324,0); set(0x328,1); set(0x32c,15); set(0x330,0x207);
    set(0x334,0x25); set(0x344,0x1e01); draw(1);
    // Compare against that stencil, blend the red channel only.
    set(0x8c0,w<<16); set(0x8c4,h<<16); set(0x334,5); set(0x330,0x202); set(0x344,0x1e00);
    set(0x324,0x00010000); set(0x310,1); set(0x314,0x00010302);
    set(0x318,0x0303); set(0x320,0x80068006); draw(.5f);
    // Rejected by the translated fragment program, including outside stencil.
    set(0x328,0); set(0x310,0); set(0x324,0x1010101);
    set(0x304,1); set(0x308,0x204); set(0x30c,128); draw(.25f);
    // New alpha and an oversized scissor clipped against the bottom-right edge.
    set(0x8c0,300u<<16|84); set(0x8c4,200u<<16|48); set(0x324,0x100); draw(1,true);
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x) {
        auto p=pixel(x,y);
        if (x>=8 && x<80 && y>=12 && y<52) CHECK(p==0xff851933 || p==0xff861933);
        else if (x>=84 && y>=48) CHECK(p==0xff0bff33);
        else CHECK(p==0xff0b1933);
    }
    CHECK(mvk_completed_draws()==4);
    std::fprintf(stderr,"scissor, stencil, vertex constants, masks, blend and alpha test: %u pixels verified\n",w*h);
    std::_Exit(0);
}
#include "landscape.h"
#include "transit.h"

static void write_png(const char* path) {
    auto url=CFURLCreateFromFileSystemRepresentation(nullptr,(const UInt8*)path,std::strlen(path),false);
    auto file=CGImageDestinationCreateWithURL(url,CFSTR("public.png"),1,nullptr);
    CHECK(file);
    auto provider=CGDataProviderCreateWithData(nullptr,g_mem+local+surface,size_t(pitch)*h,nullptr);
    auto space=CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    auto image=CGImageCreate(w,h,8,32,pitch,space,kCGBitmapByteOrder32Big | unsigned(kCGImageAlphaNoneSkipFirst),
                             provider,nullptr,false,kCGRenderingIntentDefault);
    CHECK(image);
    CGImageDestinationAddImage(file,image,nullptr);
    CHECK(CGImageDestinationFinalize(file));
    CGImageRelease(image); CGColorSpaceRelease(space); CGDataProviderRelease(provider);
    CFRelease(file); CFRelease(url);
}
// Replay just the generated packets, not the procedural mesh builder. A fresh
// reference after every flip includes queue execution and guest visibility.
struct Replay {
    std::vector<u8> packet;
    u32 reference = 0x40000000, limit = 0x100000, wraps = 0;
    Replay() {
        landscape();
        packet.assign(g_mem+io+0x1000,g_mem+io+at-8);
    }
    void frame() {
        if (at+packet.size()+12 > limit) {
            ++wraps;
            emit(0x20001000); // jump back to the start of the ring
            at=0x1000;
        }
        std::memcpy(g_mem+io+at,packet.data(),packet.size());
        at+=u32(packet.size());
        set(0x50,++reference);
        reg(0).store(bs(at));
        while (reg(8).load()!=bs(reference)) std::this_thread::yield();
    }
};
static void benchmark() {
    using Clock = std::chrono::steady_clock;
    Replay replay;
    // Constrain only the warm-up ring so this covers real FIFO wraparound
    // without adding branches or extra jumps to the timed workload.
    replay.limit=at+u32(replay.packet.size()+8)*4+4;
    constexpr u32 warmup=12, samples=120;
    for (u32 i=0;i<warmup;++i) replay.frame();
    CHECK(replay.wraps>0);
    replay.limit=0x100000;
    const auto before = mvk_stats();
    std::array<double,samples> times{};
    for (double& ms : times) {
        const auto start=Clock::now();
        replay.frame();
        ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
        CHECK(pixel(926,138)==0xffff764c);
    }
    CHECK(mvk_completed_draws()==2*(samples+warmup+1));
    const auto after = mvk_stats();
    std::fprintf(stderr,"steady-state: %u GPU allocations, %u texture uploads, %u pipeline builds, %u readbacks\n",
        after.allocations-before.allocations, after.uploads-before.uploads,
        after.pipelines-before.pipelines, after.readbacks-before.readbacks);
    CHECK(after.allocations==before.allocations && after.uploads==before.uploads);
    CHECK(after.pipelines==before.pipelines && after.readbacks-before.readbacks==samples);
    std::sort(times.begin(),times.end());
    std::fprintf(stderr,"720p replay frames=%u median_ms=%.4f p95_ms=%.4f (includes readback)\n",
                 samples,(times[59]+times[60])*.5,times[113]);
    std::_Exit(0);
}
void show_window(void (*render)(void*,bool), bool test);
void resize_test_window();
bool window_closing();
bool window_paused();
static void preview(void* layer,bool test) {
    using Clock=std::chrono::steady_clock;
    mvk_set_layer(layer);
    if (!test) mvk_display_only(true);
    Replay replay;
    if (test) {
        // A release before a display flip leaves no pending render pass.
        // The game also flips frames in this order: present guest bytes.
        const auto presented=mvk_presentations();
        set(0xe944,0); set(0x50,++replay.reference); reg(0).store(bs(at));
        while (reg(8).load()!=bs(replay.reference)) std::this_thread::yield();
        CHECK(mvk_presentations()==presented+1 && mvk_stats().readbacks==1);
    }
    std::vector<u32> beacon;
    for (u32 i=0;i<vertices.size();++i) if (vertices[i].rgb==0xff764c) beacon.push_back(local+vb+32*i+16);
    CHECK(!beacon.empty());
    // MoltenVK's FIFO swapchain already paces the producer. An additional
    // software sleep can span multiple display periods on macOS.
    const auto start=Clock::now();
    const auto initialStats=mvk_stats();
    const auto initialSwapchains=mvk_swapchains();
    for (u32 frame=2;!window_closing() && (!test || frame<=72);++frame) {
        while (window_paused() && !window_closing()) std::this_thread::sleep_for(std::chrono::milliseconds(40));
        if (window_closing()) break;
        if (test && frame==25) resize_test_window();
        if (test && frame==4) mvk_display_only(true);
        // Vary guest vertex data in-place while reusing the packet and texture.
        const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-start);
        const bool lit=test && frame<=4 ? frame==3 : (elapsed.count()%1000)<330;
        u32 rgb=lit ? 0xff764c : 0x171a36;
        for (auto address : beacon) for (u32 c=0;c<3;++c) {
            float channel=float((rgb>>(16-c*8))&255)/255.f;
            st32(g_mem+address+4*c,std::bit_cast<u32>(channel));
        }
        replay.frame();
        if (test && frame<=3) CHECK(pixel(926,138)==(0xff000000|rgb));
        if (test && frame==4) CHECK(pixel(926,138)==0xffff764c);
    }
    const auto stats=mvk_stats();
    double seconds=std::chrono::duration<double>(Clock::now()-start).count();
    std::fprintf(stderr,"window: %u presentations, %u readbacks, %u swapchains, %.1f paced frames/s\n",
        mvk_presentations(),stats.readbacks,mvk_swapchains(),(mvk_presentations()-1)/seconds);
    if (test) {
        CHECK(mvk_presentations()>=60 && stats.readbacks==3 && mvk_swapchains()>initialSwapchains);
        CHECK(mvk_completed_draws()==144 && initialStats.allocations==stats.allocations);
        CHECK(initialStats.uploads==stats.uploads);
    }
}
int main(int argc, char** argv) {
    if (argc==2 && std::string_view(argv[1])=="--bench") benchmark();
    if (argc==2 && (std::string_view(argv[1])=="--window" || std::string_view(argv[1])=="--window-test")) {
        show_window(preview,std::string_view(argv[1])=="--window-test");
        std::_Exit(0);
    }
    if (argc==3 && std::string_view(argv[1])=="--transit") {
        transit::render();
        CHECK(gcm_flips()==1 && mvk_completed_draws()==4 && mvk_stats().uploads==6);
        CHECK(pixel(20,20)!=pixel(640,360) && pixel(553,280)!=pixel(795,407));
        write_png(argv[2]);
        std::fprintf(stderr,"Transit: %ux%u, two layered cube-map spheres, star field and transparent ring\n",w,h);
        std::_Exit(0);
    }
    if (argc==3 && std::string_view(argv[1])=="--demo") {
        landscape();
        CHECK(gcm_flips()==1 && mvk_completed_draws()==2);
        CHECK(pixel(10,10)!=pixel(w/2,h/2) && pixel(w/2,h/2)!=pixel(w/2,h-4));
        write_png(argv[2]);
        std::fprintf(stderr,"Afterglow: %ux%u, %zu indexed triangles, textured sky + depth-tested geometry\n",w,h,indices.size()/3+2);
        std::_Exit(0);
    }
    if (argc==2 && std::string_view(argv[1])=="--texture") texture_test();
    if (argc==2 && std::string_view(argv[1])=="--raster") raster_test();
    if (argc==2 && std::string_view(argv[1])=="--multipass") multipass_test();
    if (argc==2 && std::string_view(argv[1])=="--mrt") mrt_test();
    if (argc==2 && std::string_view(argv[1])=="--visibility") visibility_test();
    if (argc==2 && std::string_view(argv[1])=="--layers") textures::layers();
    if (argc==2 && std::string_view(argv[1])=="--blocks") textures::blocks();
    if (argc==2 && std::string_view(argv[1])=="--mips") textures::mips();
    if (argc==2 && std::string_view(argv[1])=="--cube") textures::cube_test();
    if (argc==2 && std::string_view(argv[1])=="--winding") winding_test();
    if (argc==2 && std::string_view(argv[1])=="--offset") offset_test();
    if (argc==2 && std::string_view(argv[1])=="--zeta") zeta_test();
    if (argc==2 && std::string_view(argv[1])=="--startup") startup_test();
    if (argc==2 && std::string_view(argv[1])=="--remap") textures::remap();
    if (argc==2 && std::string_view(argv[1])=="--movie") textures::movie();
    CHECK(argc==1);
    init(); program();
    // Near geometry first: without depth testing the second quad hides it.
    quad(30,20,70,55,.2f,0x11c689); quad(10,8,60,42,.8f,0xf84a32);
    submit();
    for (u32 y=0;y<h;++y) {
        for (u32 x=0;x<w;++x) {
            u32 expected = x>=30 && x<70 && y>=20 && y<55 ? 0xff11c689 :
                          x>=10 && x<60 && y>=8 && y<42 ? 0xfff84a32 : 0xff0b1933;
            if (pixel(x,y)!=expected) std::fprintf(stderr,"%u,%u got %08X expected %08X\n",x,y,pixel(x,y),expected);
            CHECK(pixel(x,y)==expected);
        }
        CHECK(!pixel(w,y));
    }
    CHECK(gcm_flips()==1 && mvk_completed_draws()==1);
    std::fprintf(stderr,"indexed geometry and depth: %u pixels verified\n",w*h);
    std::_Exit(0);
}