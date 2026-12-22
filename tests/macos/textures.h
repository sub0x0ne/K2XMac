// Synthetic RSX textures. Expected pixels come from the authored palette,
// not from decoding the data with the renderer.
#pragma once
namespace textures {
constexpr u32 base=0x1400000;
void bind(u32 fmt,u32 width,u32 height,u32 stride=0,u32 levels=1,u32 control=0x80078000,
          u32 filter=0x01012000,u32 unit=0,u32 address=base,u32 wrap=0x30303) {
    u32 reg=0x1a00+32*unit;
    set(reg,address); set(reg+4,levels<<16|fmt<<8|0x29); set(reg+8,wrap);
    set(reg+12,control); set(reg+16,0xaae4); set(reg+20,filter);
    set(reg+24,width<<16|height); set(reg+28,0); set(0x1840+4*unit,0x100000|stride);
}
void render() {
    vertices.clear(); indices.clear();
    quad(0,0,w,h,.5f,0); submit(true);
    set(0x1d94,0xf3);
}
void expect(u32 x,u32 y,u32 want,int tolerance=0) {
    auto got=pixel(x,y);
    for (int shift=0;shift<32;shift+=8) {
        if (std::abs(int(got>>shift&255)-int(want>>shift&255))<=tolerance) continue;
        std::fprintf(stderr,"frame %u at %u,%u: got %08x expected %08x\n",mvk_completed_draws(),x,y,got,want);
        CHECK(false);
    }
}
// Fragment microcode: sample the listed units using TEX0 coordinates, then
// multiply the layers. Use sparse unit IDs, not compacted descriptor slots.
void multiply(u32 mask) {
    CHECK(mask && mask<=0xffff);
    u32 p=local+shader+1024;
    auto word=[&](u32 v){ st32(g_mem+p,std::rotl(v,16)); p+=4; };
    constexpr u32 sw=0xe4u<<9, cond=(7u<<18)|(0xe4u<<21);
    bool first=true;
    for (u32 unit=0;unit<16;++unit) if (mask&(1u<<unit)) {
        mask&=~(1u<<unit);
        word(0x17000000u | unit<<17 | 4u<<13 | 15u<<9 | (first ? 0u : 2u) | (first && !mask));
        word(1|sw|cond); word(sw); word(sw);
        if (!first) {
            word(0x02000000u | 15u<<9 | (mask==0));
            word(sw|cond); word(4|sw); word(sw);
        }
        first=false;
    }
    set(0x8e4,(shader+1024)|1); set(0x1d60,0x440);
}
void layers() {
    init(); program(true); multiply((1u<<3)|(1u<<15));
    auto* data=g_mem+local+base;
    st32(data,0xff804020); st32(data+4,0xff1030ff);
    constexpr u32 maskAddress=base+0x1000;
    auto* mask=g_mem+local+maskAddress;
    // White BC3 block with half alpha. Only the high-numbered unit changes.
    std::memset(mask,0,16); mask[0]=128; mask[8]=mask[9]=255;
    bind(0xa5,2,1,64,1,0x80078000,0x01012000,3);
    bind(0x88,4,4,0,1,0x80078000,0x01012000,15,maskAddress);
    render();
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x) expect(x,y,x<w/2 ? 0x80804020 : 0x801030ff);
    auto before=mvk_stats(); CHECK(before.uploads==2);
    mask[0]=60; render();
    expect(0,0,0x3c804020); expect(w-1,h-1,0x3c1030ff);
    CHECK(mvk_stats().uploads==before.uploads+1 && mvk_stats().allocations==before.allocations);
    // Changing just one sampler must not alter the other's data or reupload.
    bind(0x88,4,4,0,1,0x80078000,0x02022000,15,maskAddress); render();
    expect(0,h-1,0x3c804020);
    CHECK(mvk_stats().uploads==before.uploads+1 && mvk_stats().pipelines==before.pipelines);
    multiply(0xffff);
    for (u32 i=0;i<16;++i) {
        u32 address=base+0x2000+i*128;
        st32(g_mem+local+address,0xffffffff);
        bind(0xa5,1,1,4,1,0x80078000,0x01012000,i,address);
    }
    render(); expect(0,0,0xffffffff);
    before=mvk_stats();
    for (u32 i=0;i<16;++i) {
        if (i) st32(data+0x2000+(i-1)*128,0xffffffff);
        const u32 tint=0xff842011+i*0x040203;
        st32(data+0x2000+i*128,tint); render();
        expect(0,0,tint); expect(w-1,h-1,tint);
    }
    CHECK(mvk_stats().allocations==before.allocations && mvk_stats().uploads==before.uploads+31);
    // An earlier unit links the producer directly. On the second run a
    // partial alias on the later unit forces both to use guest bytes.
    for (bool alias : {false,true}) {
        before=mvk_stats();
        constexpr u32 intermediate=0x2400000;
        vertices.clear(); indices.clear();
        set(0x210,intermediate); set(0x1d94,0xf3);
        program(); quad(0,0,w/2,h,.5f,0xff0000); quad(w/2,0,w,h,.5f,0x00ff00);
        submit(false,false);
        set(0x210,surface); set(0x1d94,0xf3);
        program(true); multiply((1u<<3)|(1u<<15));
        bind(0xa5,w,h,pitch,1,0x80078000,0x01012000,3,intermediate);
        bind(0xa5,alias ? w/2 : w,h,pitch,1,0x80078000,0x01012000,15,intermediate+(alias ? 2*w : 0));
        render();
        auto after=mvk_stats();
        CHECK(after.directSamples==before.directSamples+(alias ? 0 : 2));
        CHECK(after.uploads==before.uploads+(alias ? 2 : 0));
        for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x)
            expect(x,y,x>=w/2 ? 0xff00ff00 : alias ? 0xff000000 : 0xffff0000);
    }
    std::fprintf(stderr,"16 simultaneous samplers, sparse BC3/RGBA layers, independent updates and alias fallback verified\n");
    std::_Exit(0);
}
// Each quad points at a constant direction inside one face. The four
// directions per face hit different corners, catching swaps and inversions.
struct Direction { float x,y,z; };
Direction direction(u32 face,float s,float t) {
    const Direction dirs[]={{1,-t,-s},{-1,-t,s},{s,1,t},{s,-1,-t},{s,-t,1},{-s,-t,-1}};
    return dirs[face];
}
void cube_test() {
    init(); program(true);
    auto* data=g_mem+local+base;
    const auto color=[](u32 face,u32 k){return 0xff112234+(face<<20)+(k<<10);};
    for (u32 face=0;face<6;++face) {
        for (u32 k=0;k<5;++k) st32(data+128*face+k*4,color(face,k));
        for (u32 k=0;k<4;++k) {
            const float x=(face%3)*32+(k%2)*16, y=(face/3)*32+(k/2)*16;
            const auto dir=direction(face,(k&1) ? .5f : -.5f,(k&2) ? .5f : -.5f);
            const auto n=vertices.size(); quad(x,y,x+16,y+16,.5f,0);
            for (auto i=n;i<n+4;++i) {vertices[i].u=dir.x; vertices[i].v=dir.y; vertices[i].r=dir.z;}
        }
    }
    // Same TEX instruction with a 2D image first: shader and view must both
    // change when the binding becomes a cube, not just the pixel bytes.
    bind(0x85,2,2,0,2); submit(true,true,true); expect(0,0,color(0,3));
    auto before=mvk_stats();
    for (u32 lod : {0u,256u,0u}) {
        set(0x1d94,0xf3);
        bind(0x85,2,2,0,2,0x80000000|(lod<<19)|(lod<<7),0x01032000);
        set(0x1a04,0x2852d); submit(true,true,true);
        for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x)
            expect(x,y,color((y/32)*3+x/32,lod ? 4 : (y/16%2)*2+x/16%2));
    }
    CHECK(mvk_stats().uploads==before.uploads+1 && mvk_stats().pipelines==before.pipelines+1);
    st32(data+5*128+12,0xffab45c1); set(0x1d94,0xf3); submit(true,true,true);
    expect(w-1,h-1,0xffab45c1); expect(0,0,color(0,0));
    std::fprintf(stderr,"cube views: 6 faces, 24 corners, 2 mip levels and isolated update verified\n");
    std::_Exit(0);
}
void blocks() {
    init(); program(true);
    auto* data=g_mem+local+base;
    // BC1: red and blue endpoints, one selector per row. Second block
    // uses the three-colour mode with fully transparent selector 3.
    const u8 stripes[]={0x00,0xf8,0x1f,0,0,0x55,0xaa,0xff, 0,0,0xff,0xff,0xff,0xff,0xff,0xff};
    std::memcpy(data,stripes,sizeof stripes);
    bind(0x86,8,4); render();
    const u32 colors[]={0xffff0000,0xff0000ff,0xffaa0055,0xff5500aa};
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x) expect(x,y,x<w/2 ? colors[y*4/h] : 0,1);
    // Pitched BC2 and BC3 at the SAME dimensions, address and block size.
    // Reinterpret identical bytes: BC2 explicit nibbles vs BC3 endpoints.
    std::memset(data,0xbd,128);
    for (int row : {0,64}) {
        std::memset(data+row,0,16); data[row]=0x80;
        data[row+8]=row ? 0xe0 : 0x1f; data[row+9]=row ? 0x07 : 0;
    }
    for (u32 fmt : {0xa7u,0xa8u}) {
        bind(fmt,4,8,64); render();
        for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x) {
            u32 alpha=fmt==0xa7 ? ((y*8/h)%4==0 && x*4/w==1 ? 136 : 0) : 128;
            expect(x,y,alpha<<24|(y<h/2 ? 0xff : 0xff00));
        }
    }
    auto before=mvk_stats(); bind(0xa8,4,8,64); render();
    CHECK(mvk_stats().uploads==before.uploads && mvk_stats().allocations==before.allocations);
    data[64]=0xee; render();
    CHECK(mvk_stats().uploads==before.uploads+1 && mvk_stats().allocations==before.allocations);
    expect(0,h-1,0xee00ff00); expect(0,0,0x800000ff);
    std::fprintf(stderr,"BC1 selectors, BC2/BC3 alpha, padded blocks and upload reuse verified\n");
    std::_Exit(0);
}
// Independent rectangular 8x4 Morton address table, in screen order.
constexpr u32 addresses[]={0,1,4,5,16,17,20,21, 2,3,6,7,18,19,22,23,
                            8,9,12,13,24,25,28,29, 10,11,14,15,26,27,30,31};
// The post-gamma decoder produces RGBA in main memory. The texture starts
// partway into an IO page and spans four intentionally disjoint guest pages.
void movie() {
    w=1280; h=720; init(); program(true);
    constexpr u32 page=1u<<20, start=0x31680;
    const u32 addresses[]={0x1200000,0x1b00000,0x1400000,0x2100000};
    auto map=import_lookup("cellGcmMapMainMemory"); CHECK(map);
    for (u32 i=0;i<4;++i) {
        mem_commit(addresses[i],page);
        PPUContext ctx{};
        ctx.r[3]=addresses[i]; ctx.r[4]=page; ctx.r[5]=0x10010;
        map(ctx,g_mem); CHECK(!ctx.r[3]);
        CHECK(ld32(g_mem+0x10010)==page*(i+1));
    }
    const auto pixelAt=[&](u32 offset){
        CHECK(offset<4*page);
        return g_mem+addresses[offset/page]+offset%page;
    };
    const u32 pattern[]={0xf03154af,0x123456ff,0x94e54270,0x2244f9cc};
    for (u32 off=start;off<start+4*w*h;off+=4) st32(pixelAt(off),pattern[off/page]);
    bind(0xa5,w,h,5120,1,0x80078000,0x01012000,0,page+start);
    set(0x1a04,0x0001a52a); set(0x1a10,0xaa93);
    render();
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x) {
        const u32 off=start+4*(y*w+x);
        expect(x,y,std::rotr(pattern[off/page],8));
    }
    auto baseline=mvk_stats();
    st32(pixelAt(start+4*(w*h-1)),0x467390c3);
    render(); expect(w-1,h-1,0xc3467390); expect(0,0,0xaff03154);
    CHECK(mvk_stats().allocations==baseline.allocations && mvk_stats().uploads==baseline.uploads+1);
    // Change only the layout to ordinary pitched ARGB; the second row starts
    // on the next page, not at the end of the first row's visible texels.
    st32(pixelAt(page-8),0xff4071d3); st32(pixelAt(page+8),0xff249911);
    bind(0xa5,1,2,16,1,0x80078000,0x01012000,0,2*page-8);
    set(0x1a04,0x1a52a); render();
    expect(0,0,0xff4071d3); expect(w-1,h-1,0xff249911);
    std::fprintf(stderr,"movie: %u RGBA pixels across four IO pages, frame update and pitched ARGB verified\n",w*h);
    std::_Exit(0);
}
void remap() {
    init(); program(true);
    auto* data=g_mem+local+base;
    for (u32 i=0;i<4;++i) st32(data+4*i,0xc04080ff);
    // Retail-style B/G/R swizzle and RGB-only gamma, leaving alpha linear.
    bind(0x85,2,2,0,1,0x80078000,0x02022000,0,base,0x60730303);
    set(0x1a10,0xaa6c); render(); expect(0,0,0xc0ff370d,1);
    set(0x1a08,0x60030303); render(); expect(w-1,h-1,0xc0ff8040);
    set(0x1a10,0xaae4); render(); expect(0,0,0xc04080ff);
    // Constant-one alpha, zero blue with identity red/green.
    set(0x1a10,0x29e4); render(); expect(0,0,0xff408000);
    // Unnormalized coordinates are in texels rather than fractions.
    // Reuse the same shader at unit 15 to exercise compact scale slots.
    multiply(1u<<15);
    for (u32 i=0;i<4;++i) st32(data+i*4,0xff402000+i);
    bind(0xe5,2,2,8,1,0x80078000,0x01012000,15);
    vertices.clear(); indices.clear(); quad(0,0,w,h,.5f,0);
    for (auto& vertex:vertices) { vertex.u=2*vertex.x/w; vertex.v=2*vertex.y/h; }
    submit(true,true,true);
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x)
        expect(x,y,0xff402000+2*(y>=h/2)+(x>=w/2));
    std::fprintf(stderr,"texture remap, sRGB and unnormalized sampling verified\n");
    std::_Exit(0);
}
void mips() {
    init(); program(true);
    auto* data=g_mem+local+base;
    for (u32 i=0;i<32;++i) st32(data+i*4,0xff010103u+i*0x050302u);
    bind(0x85,8,4); render();
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x)
        expect(x,y,0xff010103u+addresses[(y*4/h)*8+x*8/w]*0x050302u);
    // 4x4, 2x2, 1x1. Constrain min and max LOD to the same 8.8 number.
    const u32 levels[]={0xffff0000,0xff00ff00,0xff0000ff};
    auto select=[](u32 lod){ return 0x80000000u|(lod<<19)|(lod<<7); };
    for (u32 layout : {0x85u,0xa5u,0x86u,0xa8u}) {
        bool pitched=layout&32, compressed=(layout&31)!=5;
        u32 pos=0;
        for (u32 l=0;l<3;++l) {
            const u32 n=4>>l;
            if (compressed) {
                const u16 endpoints[]={0xf800,0x07e0,0x001f};
                u32 alpha=layout==0xa8 ? 8 : 0;
                std::memset(data+pos,0,alpha+8);
                if (alpha) data[pos]=255;
                data[pos+alpha]=u8(endpoints[l]); data[pos+alpha+1]=endpoints[l]>>8;
                pos+=pitched ? 64 : alpha+8;
            } else {
                for (u32 y=0;y<n;++y) {
                    for (u32 x=0;x<n;++x) st32(data+pos+4*x,levels[l]);
                    pos+=pitched ? 64 : n*4;
                }
            }
        }
        auto before=mvk_stats();
        for (u32 l=0;l<3;++l) {
            bind(layout,4,4,pitched ? 64 : 0,3,select(l*256),0x01032000); render();
            expect(0,0,levels[l]); expect(w-1,h-1,levels[l]);
        }
        bind(layout,4,4,pitched ? 64 : 0,3,select(384),0x02062000); render();
        expect(w/2,h/2,0xff008080,2);
        // The pitched RGBA case follows packed RGBA with exactly the same
        // decoded mip texels. Changing only layout must reuse the image.
        CHECK(mvk_stats().uploads==before.uploads+(layout==0xa5 ? 0u : 1u));
        if (layout==0xa5) {
            CHECK(mvk_stats().allocations==before.allocations);
            st32(data+6*64,0xffea9551); // change only the pitched 1x1 tail
            bind(layout,4,4,64,3,select(512),0x01032000); render();
            expect(0,0,0xffea9551);
            CHECK(mvk_stats().uploads==before.uploads+1 && mvk_stats().allocations==before.allocations);
        }
    }
    data[128]=0x5a; bind(0xa8,4,4,64,3,select(512),0x01032000); render();
    expect(0,0,0x5a0000ff);
    std::fprintf(stderr,"8x4 Morton order, pitched and packed mip chains, trilinear interpolation and tail update verified\n");
    std::_Exit(0);
}
}