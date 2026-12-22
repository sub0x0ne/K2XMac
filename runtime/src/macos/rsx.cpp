// Linear RSX render targets. Unsupported state must stop here, not
// silently turn into a different draw in the Metal pipeline. Without MoltenVK
// nothing is drawn at all: state that cannot change a fill is accepted and
// ignored (clears do not consult it), draw calls are consumed, and pixel-count
// reports are answered with a fixed, logged value (rsx_null.cpp's policy).
#include "gcm.h"
#include "gpu/methods.h"
#include "gpu/post.h"
#include "rsx_backend.h"
#include <algorithm>
#include <cstdlib>
#ifdef KZ_MOLTENVK
#include "moltenvk.h"
#include "frame_capture.h"
#include "gpu/shader.h"
#include <bit>
#include <cstring>
#include <map>
#endif

namespace rsx { std::atomic<bool> post_on_gpu{false}; }
namespace {
using namespace rsx;
constexpr u32 localSize = 0x0f900000;
struct Target {
    u32 dma, horizontal, vertical, format, pitch, offset, enabled, color;
    u32 depth = 0xffffff00;
} target{};
#ifdef KZ_MOLTENVK
MvkFrame frame{};
struct ColorSlot { u32 dma, pitch, offset; } extra[3]{}, zeta{};
u32 targetCount() {
    switch (target.enabled) {
    case 1: return 1;
    case 0x13: return 2;
    case 0x17: return 3;
    case 0x1f: return 4;
    default: kz_fatal(nullptr,"unsupported render target mask %x",target.enabled);
    }
}
struct Geometry {
    u32 vertexOffset[16]{}, vertexFormat[16]{};
    u8 vp[512*16]{};
    u32 vpAt=0, vpStart=0, fp=0, control=0, indexOffset=0, indexFormat=0;
    struct Unit { u32 regs[8]{}, control3=0; } texture[mvkTextureUnits];
    bool active=false, depthTest=false, depthWrite=false;
    u32 primitive=5, window=0, packer=0, centroid=0;
    u32 viewport[2]={0xffff0000,0xffff0000};
    float scale[4]={0,0,.5f,0}, origin[4]={0,0,.5f,0};
    float clipMin=0, clipMax=1;
    bool transform=false;
    u32 depthFunc=0x201;
    bool offsetFill=false;
    float bias=0, slope=0, minDepth=0, maxDepth=1;
    u32 constants[512*4]{}, constAt=0;
    MvkRaster raster;
    u32 scissorH=0xffff0000, scissorV=0xffff0000, blendColor=0;
    bool twoSided=false;
    MvkStencilMasks stencil[2];
    u32 alphaFunc=0x207, alphaRef=0;
    bool alphaTest=false;
    std::vector<u32> indices;
} geo;
const u8* checkedLocal(u64 offset, u64 bytes) {
    if (offset >= localSize || bytes > localSize-offset)
        kz_fatal(nullptr,"RSX local address out of range: %llx + %llx",offset,bytes);
    return g_mem + gcm_local(u32(offset));
}
// Retain at most one finished pass across a full clear. Guest-visible
// release, sync and flip drain both. CPU reads of an aliased range must
// first materialize the producer, including any earlier linked draws.
MvkFrame previous{};
u32 reportDma=0x66626660;
bool counting=false;
u64 tally=0;
void publish(const MvkFrame::Report& report) {
    if (!report.address) { tally=0; return; }
    u8* out=g_mem+report.address;
    st32(out+8,u32(std::min<u64>(tally,0xffffffffu)));
    st32(out+12,0);
    st64(out,report.timestamp);
}
void reportCommand(u32 address) {
    MvkFrame::Report event{frame.draws.size(),address,gcm_time_ns()};
    if (frame.guest) frame.reports.push_back(event);
    else publish(event);
}
// Apply reports in FIFO order, even for several snapshots and resets in
// the same render pass. Labels are signalled only after these writes.
void publishResults(const MvkFrame& pass) {
    size_t i=0;
    for (const auto& event : pass.reports) {
        while (i<event.afterDraw) tally+=pass.draws[i++].samples;
        publish(event);
    }
    while (i<pass.draws.size()) tally+=pass.draws[i++].samples;
}
void unpack(MvkTexture& d,const u8* source,u32 pitch) {
    d.texture.resize(d.texWidth*d.texHeight*4);
    auto* p=d.texture.data();
    for (u32 y=0;y<d.texHeight;++y) for (u32 x=0;x<d.texWidth;++x,p+=4) {
        const auto* texel=source+pitch*y+x*4;
        p[0]=texel[1]; p[1]=texel[2]; p[2]=texel[3]; p[3]=texel[0];
    }
}
void flushPrevious() {
    if (!previous.guest) return;
    mvk_render(previous);
    publishResults(previous);
    for (auto& draw : frame.draws) for (auto& tex : draw.textures) {
        if (tex.sourceSlot<0) continue;
        const auto out=previous.output(tex.sourceSlot);
        unpack(tex,out.guest,out.pitch);
        tex.sourceSlot=-1;
    }
    previous={};
}
const u8* local(u64 offset,u64 bytes) {
    auto* p=checkedLocal(offset,bytes);
    if (previous.guest) for (u32 i=0;i<previous.targets;++i) {
        const auto out=previous.output(i);
        if (p<out.guest+u64(previous.height)*out.pitch && out.guest<p+bytes) {
            flushPrevious();
            break;
        }
    }
    return p;
}
bool usesPrevious() {
    for (const auto& draw : frame.draws) for (const auto& tex : draw.textures)
        if (tex.sourceSlot>=0) return true;
    return false;
}
void finish(bool present) {
    if (!frame.guest) return;
    const bool linked=usesPrevious();
    if (!linked) flushPrevious();
    mvk_render(frame,present,linked ? &previous : nullptr);
    if (linked) publishResults(previous);
    publishResults(frame);
    previous={}; frame={};
}
// The high bit on a vertex stream selects GCM-mapped main memory. Resolve
// every 1 MiB page rather than assuming successive pages map contiguously.
void copyIO(std::vector<u8>& out,u64 offset,u64 bytes,bool partial=false) {
    constexpr u64 end=512ull<<20;
    const size_t start=out.size();
    if (offset>=end || (!partial && bytes>end-offset)) kz_fatal(nullptr,"invalid RSX IO span");
    while (bytes && offset<end) {
        const u32 ea=gcm_io_to_ea(u32(offset));
        if (!ea && partial && out.size()!=start) break;
        if (!ea) kz_fatal(nullptr,"unmapped RSX IO address %08x",u32(offset));
        const u64 n=std::min<u64>(bytes,0x100000-(offset&0xfffff));
        out.insert(out.end(),g_mem+ea,g_mem+ea+n);
        offset+=n; bytes-=n;
    }
}
void batch(u32 v, bool indexed) {
    if (!geo.active) kz_fatal(nullptr,"RSX batch outside BEGIN_END");
    const u32 start = v & 0xffffff, count = (v>>24) + 1;
    if (geo.indices.size()+count > 1u<<22) kz_fatal(nullptr,"RSX batch too large");
    if (!indexed) {
        for (u32 i=0; i<count; ++i) geo.indices.push_back(start+i);
        return;
    }
    const u32 bytes = (geo.indexFormat & 0x10) ? 2 : 4;
    if ((geo.indexFormat & ~0x11u) || geo.indexOffset % bytes)
        kz_fatal(nullptr,"unsupported RSX index format or alignment");
    std::vector<u8> mapped;
    const u64 offset=u64(geo.indexOffset)+start*bytes;
    if (geo.indexFormat&1) copyIO(mapped,offset,count*bytes);
    const auto* data=mapped.empty() ? local(offset,count*bytes) : mapped.data();
    for (u32 i=0; i<count; ++i) {
        const auto* p = data + i*bytes;
        geo.indices.push_back(bytes == 2 ? (u32(p[0])<<8 | p[1]) :
            (u32(p[0])<<24 | u32(p[1])<<16 | u32(p[2])<<8 | p[3]));
    }
}
// Morton coordinates are interleaved until one axis runs out of bits.
// Increment only the bits belonging to each axis, including rectangular mips.
void mortonRGBA(u8* dst,const u8* src,u32 width,u32 height) {
    u32 mx=0, my=0, bit=1;
    for (u32 n=1;n<width || n<height;n<<=1) {
        if (n<width) { mx|=bit; bit<<=1; }
        if (n<height) { my|=bit; bit<<=1; }
    }
    u32 row=0;
    for (u32 y=0;y<height;++y,row=(row-my)&my) {
        u32 col=0;
        for (u32 x=0;x<width;++x,col=(col-mx)&mx,dst+=4) {
            const auto* pixel=src+4*(row|col);
            dst[0]=pixel[1]; dst[1]=pixel[2]; dst[2]=pixel[3]; dst[3]=pixel[0];
        }
    }
}
void snapshot_texture(MvkTexture& d) {
    const auto& unit=geo.texture[d.unit];
    const auto* t=unit.regs;
    const u32 fmt=(t[1]>>8)&255, baseFmt=fmt&~0x60u;
    const bool pitched=fmt&0x20, bc=baseFmt!=0x85;
    const u32 location=t[1]&3;
    const bool mainMemory=location==2;
    d.levels=t[1]>>16;
    d.texWidth=t[6]>>16; d.texHeight=t[6]&65535;
    d.cube=(t[1]&4)!=0;
    const u32 gamma=(t[2]>>20)&15;
    if (gamma && gamma!=7) kz_fatal(nullptr,"unsupported texture gamma mask %u",gamma);
    d.srgb=gamma==7;
    if ((location!=1 && location!=2) || (t[1]&0xf8)!=0x28 || (d.cube && d.texWidth!=d.texHeight) ||
        baseFmt<0x85 || baseFmt>0x88 || !(t[3]&0x80000000) ||
        t[4]>0xffff || (bc && t[4]!=0xaae4) || t[7] || (unit.control3>>20)!=1)
        kz_fatal(nullptr,"unsupported texture %u: format=%08x remap=%x border=%x depth/pitch=%x",d.unit,t[1],t[4],t[7],unit.control3);
    if (!d.texWidth || !d.texHeight || d.texWidth>4096 || d.texHeight>4096 ||
        !d.levels || d.levels>std::bit_width(std::max(d.texWidth,d.texHeight)))
        kz_fatal(nullptr,"invalid texture dimensions or mip count");
    if (!pitched && !bc && (!std::has_single_bit(d.texWidth) || !std::has_single_bit(d.texHeight)))
        kz_fatal(nullptr,"Morton RGBA textures require power-of-two dimensions");
    auto& f=d.filter;
    f.min=t[5]>>16&255; f.mag=t[5]>>24;
    f.wrapU=t[2]&15; f.wrapV=t[2]>>8&15;
    if ((t[5]&65535)!=0x2000 || f.min<1 || f.min>6 || f.mag<1 || f.mag>2 ||
        (t[2]&0x0f00f000) || f.wrapU<1 || f.wrapU>3 || f.wrapV<1 || f.wrapV>3)
        kz_fatal(nullptr,"unsupported texture filter %08x or wrap %08x",t[5],t[2]);
    if (d.levels>1 && f.min>=3) {
        f.minLod=t[3]>>19&0xfff;
        f.maxLod=std::max(f.minLod,t[3]>>7&0xfff);
    }
    d.encoding=static_cast<MvkTexture::Encoding>(baseFmt-0x85);
    const u32 pitch=unit.control3&0xfffff;
    if (!mainMemory && !bc && pitched && !d.cube && d.levels==1 && !d.srgb && t[4]==0xaae4) {
        if (pitch<4*d.texWidth) kz_fatal(nullptr,"invalid texture stride");
        const u64 bytes=u64(pitch)*(d.texHeight-1)+4*d.texWidth;
        const auto* source=checkedLocal(t[0],bytes);
        // Only an exact layout match can link directly to a previous pass.
        if (previous.guest && previous.width==d.texWidth && previous.height==d.texHeight) {
            for (u32 i=0;i<previous.targets;++i) {
                const auto out=previous.output(i);
                if (source==out.guest && pitch==out.pitch) { d.sourceSlot=int(i); return; }
            }
        }
        unpack(d,local(t[0],bytes),pitch);
        return;
    }
    // DXT endpoints and indices are already native BC blocks. Non-pitched
    // BC textures are sequential block rows, not Morton-swizzled texels.
    // The RSX pads each face's entire mip chain to a 128-byte boundary.
    // Staging packs the faces tightly, with identical mip offsets per face.
    // cellVdec RGBA bytes with the 0xaa93 selector are already in Vulkan
    // channel order. Copy the mapped frame once instead of swizzling twice.
    const bool readyRGBA=mainMemory && pitched && !bc && t[4]==0xaa93;
    std::vector<u8> mapped;
    u64 address=t[0];
    for (u32 face=0;face<(d.cube ? 6u : 1u);++face) {
        const auto faceStart=address;
        for (u32 level=0;level<d.levels;++level) {
            const u32 w=std::max(1u,d.texWidth>>level), h=std::max(1u,d.texHeight>>level);
            const u32 row=bc ? ((w+3)/4)*(baseFmt==0x86 ? 8 : 16) : w*4;
            const u32 rows=bc ? (h+3)/4 : h, stride=pitched ? pitch : row;
            if (stride<row) kz_fatal(nullptr,"invalid texture stride %u at level %u",stride,level);
            const u32 start=u32(d.texture.size());
            if (face==0) d.mipOffset[level]=start;
            // The IO mapping can change at any 1 MiB boundary, even within a
            // row. Only copy actual texels: padding need not be mapped.
            const u8* src=nullptr;
            if (mainMemory) {
                mapped.clear();
                auto& out=readyRGBA ? d.texture : mapped;
                out.reserve(out.size()+size_t(rows)*row);
                if (stride==row) copyIO(out,address,u64(rows)*row);
                else for (u32 y=0;y<rows;++y) copyIO(out,address+u64(y)*stride,row);
                src=out.data();
            } else src=local(address,u64(stride)*(rows-1)+row);
            address+=u64(rows)*stride;
            if (readyRGBA) continue;
            d.texture.resize(start+row*rows);
            auto* dst=d.texture.data()+start;
            if (!bc && !pitched) mortonRGBA(dst,src,w,h);
            else for (u32 y=0;y<rows;++y, dst+=row) {
                auto* in=src+size_t(y)*(mainMemory ? row : stride);
                if (bc) std::memcpy(dst,in,row);
                else for (u32 x=0;x<row;x+=4) {
                    dst[x]=in[x+1]; dst[x+1]=in[x+2]; dst[x+2]=in[x+3]; dst[x+3]=in[x];
                }
            }
        }
        address=faceStart+((address-faceStart+127)&~u64(127));
    }
    // RSX remap selectors index ARGB, whereas the staging bytes are RGBA.
    // Apply the map before hardware sRGB conversion to preserve linear alpha.
    if (!readyRGBA && t[4]!=0xaae4) {
        u32 map[4];
        for (u32 ch=0;ch<4;++ch) {
            const u32 op=(t[4]>>(8+2*ch))&3;
            if (op==3) kz_fatal(nullptr,"invalid texture remap %x",t[4]);
            map[(ch+3)&3]=op==2 ? (t[4]>>(2*ch))&3 : 4+op;
        }
        for (size_t i=0;i<d.texture.size();i+=4) {
            auto* p=d.texture.data()+i;
            const u8 input[]={p[3],p[0],p[1],p[2],0,255};
            for (u32 j=0;j<4;++j) p[j]=input[map[j]];
        }
    }
}
// Only translation inputs belong to the key. Uniform values and guest pointers
// may change without changing the shader. Compare the full microcode, not a hash.
std::shared_ptr<const MvkPrograms> programs(const u8* vertex, const VpInfo& vi, const VpOptions& vo,
                                            const u8* fragment, const FpInfo& fi, const FpOptions& fo) {
    static std::map<std::vector<u8>,std::shared_ptr<const MvkPrograms>> cache;
    std::vector<u8> key{u8(vi.count),u8(vi.count>>8),u8(fo.control),fo.alpha_func,fo.outputs};
    key.insert(key.end(),std::begin(fo.tex),std::end(fo.tex));
    key.insert(key.end(),{u8(fo.srgb),u8(fo.centroid),u8(fo.centroid>>8)});
    for (auto a : vo.attr) key.insert(key.end(),{a.type,a.size,a.freq,a.flags});
    key.insert(key.end(),vertex,vertex+vi.count*16);
    key.insert(key.end(),fragment,fragment+fi.size);
    if (auto it=cache.find(key); it!=cache.end()) return it->second;
    auto result=std::make_shared<MvkPrograms>();
    result->vs=vp_translate(vertex,vi,vo);
    result->fs=fp_translate(fragment,fi,{},fo);
    if (cache.size()>=256) cache.clear();
    cache.emplace(std::move(key),result);
    return result;
}
void clear(u32 mask);
void attachDepth() {
    if (!zeta.dma) return; // isolated graphics fixtures use an internal attachment
    if (zeta.dma!=0xfeed0000 || zeta.pitch<frame.width*4 || ((zeta.pitch|zeta.offset)&3) ||
        (target.format&0xe0)!=0x40 || frame.msaa || frame.targets!=1)
        kz_fatal(nullptr,"unsupported depth surface dma=%08x pitch=%u format=%x",zeta.dma,zeta.pitch,target.format);
    const u64 bytes=u64(frame.height)*zeta.pitch;
    checkedLocal(zeta.offset,bytes);
    auto* p=g_mem+gcm_local(zeta.offset);
    if (frame.guest<p+bytes && p<frame.guest+u64(frame.pitch)*frame.height)
        kz_fatal(nullptr,"enabled RSX depth and colour overlap");
    if (frame.zeta.guest && (frame.zeta.guest!=p || frame.zeta.pitch!=zeta.pitch))
        kz_fatal(nullptr,"depth changed inside active pass");
    if (!frame.zeta.guest) {
        frame.zeta={p,zeta.pitch};
        frame.loadMask|=6;
    }
}
void draw() {
    if (geo.indices.empty()) return;
    if (geo.primitive==8) {
        auto quads=std::move(geo.indices);
        geo.indices.clear(); geo.indices.reserve(quads.size()/4*6);
        for (size_t i=0;i+3<quads.size();i+=4) {
            for (u32 j : {0,1,2,0,2,3}) geo.indices.push_back(quads[i+j]);
        }
        if (geo.indices.empty()) return;
    } else if (geo.primitive==6 || geo.primitive==7) {
        if (geo.indices.size()<3) return;
        auto strip=std::move(geo.indices);
        geo.indices.clear(); geo.indices.reserve((strip.size()-2)*3);
        for (size_t i=2;i<strip.size();++i) {
            u32 a=geo.primitive==7 ? strip[0] : strip[i-2], b=strip[i-1], c=strip[i];
            if (geo.primitive==6 && (i&1)) std::swap(a,b);
            geo.indices.insert(geo.indices.end(),{a,b,c});
        }
    }
    // Surface changes and guest releases need not be followed by a clear.
    if (!frame.guest || target.offset>=localSize || frame.guest!=g_mem+gcm_local(target.offset) ||
        frame.pitch!=target.pitch || frame.width!=(target.horizontal>>16) || frame.height!=(target.vertical>>16) ||
        frame.targets!=targetCount() || frame.msaa!=(target.format==0x4148)) clear(0);
    if (geo.depthTest || geo.raster.stencil || geo.raster.bounds) attachDepth();
    if (!frame.guest || frame.guest != g_mem+gcm_local(target.offset) || frame.pitch != target.pitch ||
        frame.width != target.horizontal>>16 || frame.height != target.vertical>>16 ||
        frame.targets!=targetCount() || frame.msaa!=(target.format==0x4148) || target.dma != 0xfeed0000 || geo.indices.size()%3)
        kz_fatal(nullptr,"RSX triangles require a cleared, unchanged target and complete triples");
    for (u32 i=0;i+1<frame.targets;++i) {
        if (extra[i].dma!=0xfeed0000 || extra[i].pitch!=frame.extra[i].pitch ||
            extra[i].offset>=localSize || g_mem+gcm_local(extra[i].offset)!=frame.extra[i].guest)
            kz_fatal(nullptr,"RSX output changed without a new clear");
    }
    if (geo.depthTest && ((target.format & 0xe0) != 0x40 || geo.depthFunc<0x200 || geo.depthFunc>0x207))
        kz_fatal(nullptr,"unsupported RSX depth state");
    if (((geo.fp & 3) != 1 && (geo.fp & 3) != 2) || geo.vpStart >= 512 || geo.vpAt <= geo.vpStart*4)
        kz_fatal(nullptr,"invalid VP or non-local fragment program");
    const auto* vertex = geo.vp + geo.vpStart*16;
    const u32 fpAddress=geo.fp & ~3u;
    std::vector<u8> fpIO;
    if ((geo.fp&3)==2) copyIO(fpIO,fpAddress,65536,true);
    if (fpIO.empty() && fpAddress>=localSize) kz_fatal(nullptr,"invalid RSX fragment address");
    const u32 fpLimit=fpIO.empty() ? std::min(65536u,localSize-fpAddress) : u32(fpIO.size());
    const auto* fragment=fpIO.empty() ? local(fpAddress,fpLimit) : fpIO.data();
    const auto vi = vp_scan(vertex,geo.vpAt/4-geo.vpStart);
    const auto fi = fp_scan(fragment,fpLimit,geo.control);
    if (vi.tex_mask) kz_fatal(nullptr,"unsupported RSX vertex texture fetch");
    MvkDraw d{};
    d.left=std::min(geo.scissorH&65535,frame.width);
    d.top=std::min(geo.scissorV&65535,frame.height);
    d.width=std::min(geo.scissorH>>16,frame.width-d.left);
    d.height=std::min(geo.scissorV>>16,frame.height-d.top);
    const u32 x=geo.viewport[0]&65535, y=geo.viewport[1]&65535;
    const u32 right=std::min(d.left+d.width,x+(geo.viewport[0]>>16));
    const u32 bottom=std::min(d.top+d.height,y+(geo.viewport[1]>>16));
    d.left=std::max(d.left,x); d.top=std::max(d.top,y);
    if (right<=d.left || bottom<=d.top) return;
    d.width=right-d.left; d.height=bottom-d.top;
    const bool inverted=geo.window&0x1000;
    const float center=(geo.window&0x10000) ? -.5f : 0;
    d.fragmentParams[1]=d.fragmentParams[4]=inverted ? -1.f : 1.f;
    d.fragmentParams[2]=center; d.fragmentParams[3]=(inverted ? float(geo.window&4095) : 0.f)+center;
    d.raster=geo.raster; d.raster.msaa=frame.msaa; d.raster.targets=frame.targets; d.blendColor=geo.blendColor;
    d.stencil[0]=geo.stencil[0]; d.stencil[1]=geo.stencil[geo.twoSided];
    d.raster.ops[1]=geo.raster.ops[geo.twoSided];
    d.indices.swap(geo.indices);
    auto [lo,hi] = std::minmax_element(d.indices.begin(),d.indices.end());
    const u32 first = *lo;
    const u64 count = u64(*hi)-first+1;
    for (auto& i : d.indices) i -= first;
    VpOptions vo{}; vo.reads = fi.in_mask & 0x3ffe;
    // Full-target viewport: invert Y and map clip Z from [-w,+w] to [0,+w].
    // The guest's fixed 24-bit constant bias is independent of the D32
    // exponent. Apply it in clip space; hardware handles the slope term.
    const float zOffset=geo.origin[2]+(geo.offsetFill ? geo.bias/16777216.f : 0.f);
    d.slope=geo.offsetFill ? geo.slope : 0.f;
    d.minDepth=geo.minDepth; d.maxDepth=geo.maxDepth;
    if (d.raster.bounds && !(d.minDepth>=0 && d.maxDepth<=1 && d.minDepth<=d.maxDepth))
        kz_fatal(nullptr,"invalid depth bounds");
    const float sx=geo.transform ? 2*geo.scale[0]/frame.width : 1.f;
    const float sy=geo.transform ? 2*geo.scale[1]/frame.height : -1.f;
    const float ox=geo.transform ? 2*geo.origin[0]/frame.width-1 : 0.f;
    const float oy=geo.transform ? 2*geo.origin[1]/frame.height-1 : 0.f;
    if (geo.origin[2]-geo.scale[2]<geo.clipMin-1e-5f || geo.origin[2]+geo.scale[2]>geo.clipMax+1e-5f)
        kz_fatal(nullptr,"unsupported RSX depth clip range");
    for (float f : {sx,sy,geo.scale[2],1.f,ox,oy,zOffset,1.f}) d.uniforms.push_back(std::bit_cast<u32>(f));
    for (u32 n=0; n<16; ++n) if (vi.in_mask & (1u<<n)) {
        const u32 fmt = geo.vertexFormat[n], type = fmt&15, size = fmt>>4 & 15, stride = fmt>>8 & 255;
        if ((fmt>>16)>1 || !size || size>4 || !stride || (type!=VT_F && type!=VT_UB))
            kz_fatal(nullptr,"unsupported RSX vertex layout %08x for attribute %u",fmt,n);
        const u32 base = u32(d.vertices.size());
        const u64 bytes = (count-1)*stride + size*(type==VT_F ? 4 : 1);
        if (base+bytes > (64u<<20)) kz_fatal(nullptr,"RSX vertex snapshot exceeds 64 MiB");
        const u64 address=u64(geo.vertexOffset[n]&0x7fffffffu)+u64(first)*stride;
        if (geo.vertexOffset[n]&0x80000000) copyIO(d.vertices,address,bytes);
        else {
            const auto* source=local(address,bytes);
            d.vertices.insert(d.vertices.end(),source,source+bytes);
        }
        d.vertices.resize((d.vertices.size()+3)&~size_t(3));
        vo.attr[n] = {u8(type),u8(size),0,u8((stride&3)==0)};
        d.uniforms.insert(d.uniforms.end(),{base,stride,1,0});
    }
    FpOptions fo{}; fo.control = geo.control & 0x4e; fo.outputs = u8((1u<<frame.targets)-1);
    fo.srgb=(geo.packer&1) && (!(fo.control&0x40) || geo.raster.blend);
    if (frame.msaa) fo.centroid=u16(geo.centroid);
    if (vi.indexed) d.uniforms.insert(d.uniforms.end(),std::begin(geo.constants),std::end(geo.constants));
    else for (u32 slot : vi.consts) {
        auto* data=geo.constants+4*slot;
        d.uniforms.insert(d.uniforms.end(),data,data+4);
    }
    if (geo.alphaTest) {
        if (geo.alphaFunc<0x200 || geo.alphaFunc>0x207) kz_fatal(nullptr,"invalid alpha compare");
        if (geo.alphaFunc!=0x207) fo.alpha_func=u8(geo.alphaFunc-0x200+1);
        d.fragmentParams[5]=float(geo.alphaRef&255)/255;
    }
    u32 scaleAt=8;
    for (u32 mask=fi.tex_mask;mask;mask&=mask-1) {
        const auto unit=std::countr_zero(mask);
        const auto* regs=geo.texture[unit].regs;
        if (regs[1]&4) fo.tex[unit]=TK_CUBE;
        if (regs[1]&0x4000) {
            if ((regs[1]&4) || !(regs[6]>>16) || !(regs[6]&65535))
                kz_fatal(nullptr,"invalid unnormalized texture %u",unit);
            fo.tex[unit]|=TK_UNNORM;
            d.fragmentParams[scaleAt++]=1.f/(regs[6]>>16);
            d.fragmentParams[scaleAt++]=1.f/(regs[6]&65535);
            d.fragmentParams[scaleAt++]=1.f/frame.width;
            d.fragmentParams[scaleAt++]=1.f/frame.height;
        }
    }
    d.programs=programs(vertex,vi,vo,fragment,fi,fo);
    d.depthTest = geo.depthTest; d.depthWrite = geo.depthTest && geo.depthWrite;
    d.compare = geo.depthFunc & 7;
    d.countSamples=counting;
    // Keep this draw visible to flushPrevious: a later unit can alias part
    // of a surface that an earlier unit had linked for direct sampling.
    auto& textures=frame.draws.emplace_back(std::move(d)).textures;
    textures.reserve(std::popcount(fi.tex_mask));
    for (u32 mask=fi.tex_mask;mask;mask&=mask-1) {
        auto& tex=textures.emplace_back();
        tex.unit=std::countr_zero(mask);
        snapshot_texture(tex);
    }
}
bool geometry(u32 m, u32 v) {
    if (m>=VIEWPORT_OFFSET && m<VIEWPORT_SCALE+16) {
        auto* dst=m<VIEWPORT_SCALE ? geo.origin : geo.scale;
        dst[(m&15)/4]=std::bit_cast<float>(v); geo.transform=true;
        return true;
    }
    if (m>=TEXCOORD_CONTROL && m<TEXCOORD_CONTROL+40) {
        const u32 bit=1u<<((m-TEXCOORD_CONTROL)/4);
        geo.centroid=(geo.centroid&~bit) | ((v&16) ? bit : 0);
        return true;
    }
    if (m>=STENCIL_MASK && m<=STENCIL_ZPASS+0x20 && m!=STENCIL_BACK) {
        const u32 side=m>STENCIL_BACK;
        auto& ops=geo.raster.ops[side];
        auto& masks=geo.stencil[side];
        switch (m-side*0x20) {
        case STENCIL_MASK: masks.write=v&255; break;
        case STENCIL_FUNC: ops.func=v; break;
        case STENCIL_REF: masks.ref=v&255; break;
        case STENCIL_FUNC_MASK: masks.read=v&255; break;
        case STENCIL_FAIL: ops.fail=v; break;
        case STENCIL_ZFAIL: ops.depthFail=v; break;
        case STENCIL_ZPASS: ops.pass=v; break;
        default: return false;
        }
        return true;
    }
    if (m>=TEX && m<TEX+32*mvkTextureUnits) {
        geo.texture[(m-TEX)/32].regs[((m-TEX)%32)/4]=v; return true;
    }
    if (m>=TEX_CONTROL3 && m<TEX_CONTROL3+4*mvkTextureUnits) {
        geo.texture[(m-TEX_CONTROL3)/4].control3=v; return true;
    }
    if (m>=VTXBUF && m<VTXBUF+64) { geo.vertexOffset[(m-VTXBUF)/4] = v; return true; }
    if (m>=VTXFMT && m<VTXFMT+64) { geo.vertexFormat[(m-VTXFMT)/4] = v; return true; }
    if (m>=CONST_DATA && m<CONST_DATA+0x80) {
        if (geo.constAt>=2048) kz_fatal(nullptr,"RSX VP constant upload overflow");
        geo.constants[geo.constAt++]=v; return true;
    }
    if (m>=VP_UPLOAD && m<VP_UPLOAD+0x80) {
        if (geo.vpAt>=2048) kz_fatal(nullptr,"RSX VP overflow");
        st32(geo.vp+4*geo.vpAt++,v); return true;
    }
    switch (m) {
    case SHADER_WINDOW:
        if (v&~0x11fffu) kz_fatal(nullptr,"invalid shader window %08x",v);
        geo.window=v; break;
    case VIEWPORT_H: case VIEWPORT_V: geo.viewport[(m-VIEWPORT_H)/4]=v; break;
    case CLIP_MIN: geo.clipMin=std::bit_cast<float>(v); break;
    case CLIP_MAX: geo.clipMax=std::bit_cast<float>(v); break;
    case SHADER_PACKER: geo.packer=v; break;
    case AA_CONTROL:
        if (v!=0xffff0000) kz_fatal(nullptr,"unsupported AA control %08x",v);
        break;
    case DMA_REPORT: reportDma=v; break;
    case COUNT_ENABLE: counting=v&1; break;
    case CLEAR_REPORT: reportCommand(0); break;
    case GET_REPORT:
        if (v>>24!=1 || (v&15)) kz_fatal(nullptr,"unsupported RSX report %08x",v);
        reportCommand(gcm_report_ea(reportDma,v&0xffffff)); break;
    case CONST_LOAD:
        if (v>=512) kz_fatal(nullptr,"invalid VP constant index");
        geo.constAt=v*4; break;
    case FRONT_FACE:
        if (v!=0x900 && v!=0x901) kz_fatal(nullptr,"invalid front face %x",v);
        geo.raster.counterClockwise=v==0x901; break;
    case CULL_ENABLE: geo.raster.cull=v&1; break;
    case CULL_FACE:
        if (v!=0x404 && v!=0x405 && v!=0x408) kz_fatal(nullptr,"invalid cull mode %x",v);
        geo.raster.cullFace=v; break;
    case POLY_MODE_FRONT: case POLY_MODE_BACK:
        if (v!=0x1b02) kz_fatal(nullptr,"unsupported polygon mode %x",v);
        break; // rasterization is always solid fill
    case SCISSOR_H: geo.scissorH=v; break;
    case SCISSOR_V: geo.scissorV=v; break;
    case COLOR_MASK: geo.raster.writeMask=v; break;
    case COLOR_MASK_MRT: geo.raster.mrtMask=v; break;
    case BLEND_ENABLE_MRT: geo.raster.mrtBlend=v; break;
    case DMA_ZETA: zeta.dma=v; break;
    case OFFSET_ZETA: zeta.offset=v; break;
    case PITCH_ZETA: zeta.pitch=v; break;
    case DMA_COLOR_B: extra[0].dma=v; break;
    case DMA_COLOR_C: extra[1].dma=v; break;
    case DMA_COLOR_D: extra[2].dma=v; break;
    case OFFSET_B: extra[0].offset=v; break;
    case OFFSET_C: extra[1].offset=v; break;
    case OFFSET_D: extra[2].offset=v; break;
    case PITCH_B: extra[0].pitch=v; break;
    case PITCH_C: extra[1].pitch=v; break;
    case PITCH_D: extra[2].pitch=v; break;
    case BLEND_ENABLE: geo.raster.blend=v&1; break;
    case BLEND_SRC: geo.raster.src=v; break;
    case BLEND_DST: geo.raster.dst=v; break;
    case BLEND_EQUATION: geo.raster.equation=v; break;
    case BLEND_COLOR: geo.blendColor=v; break;
    case ALPHA_TEST: geo.alphaTest=v&1; break;
    case ALPHA_FUNC: geo.alphaFunc=v; break;
    case ALPHA_REF: geo.alphaRef=v; break;
    case STENCIL_TEST: geo.raster.stencil=v&1; break;
    case STENCIL_BACK: geo.twoSided=v&1; break;
    case VP_LOAD: if (v>=512) kz_fatal(nullptr,"invalid VP upload"); geo.vpAt=v*4; break;
    case VP_START: geo.vpStart=v; break;
    case SHADER_PROGRAM: geo.fp=v; break;
    case SHADER_CONTROL: geo.control=v; break;
    case INDEX_OFFSET: geo.indexOffset=v; break;
    case INDEX_FORMAT: geo.indexFormat=v; break;
    case POLY_OFFSET_FILL: geo.offsetFill=v&1; break;
    case POLY_OFFSET_FACTOR: geo.slope=std::bit_cast<float>(v); break;
    case POLY_OFFSET_UNITS: geo.bias=std::bit_cast<float>(v); break;
    case BOUNDS_TEST: geo.raster.bounds=v&1; break;
    case BOUNDS_MIN: geo.minDepth=std::bit_cast<float>(v); break;
    case BOUNDS_MAX: geo.maxDepth=std::bit_cast<float>(v); break;
    case DEPTH_FUNC: geo.depthFunc=v; break;
    case DEPTH_TEST: geo.depthTest=bool(v); break;
    case DEPTH_WRITE: geo.depthWrite=bool(v); break;
    case ELEMENT_U16: case ELEMENT_U32:
        if (!geo.active || geo.indices.size()>(1u<<22)-2) kz_fatal(nullptr,"invalid inline index");
        if (m==ELEMENT_U16) { geo.indices.push_back(v&65535); geo.indices.push_back(v>>16); }
        else geo.indices.push_back(v);
        break;
    case INDEX_BATCH: batch(v,true); break;
    case VERTEX_BATCH: batch(v,false); break;
    case BEGIN_END:
        if (v>=5 && v<=8 && !geo.active) { geo.primitive=v; geo.active=true; geo.indices.clear(); }
        else if (!v && geo.active) {
            geo.active=false;
            try { draw(); }
            catch (const Unhandled& e) { kz_fatal(nullptr,"RSX shader: %s",e.what()); }
        } else kz_fatal(nullptr,"unsupported RSX primitive or nested begin: %u",v);
        break;
    default: return false;
    }
    return true;
}
#endif
void clear(u32 mask) {
    const auto& t = target;
    u32 w = t.horizontal >> 16, h = t.vertical >> 16;
    bool supported = mask == 0xf0 && t.format == 0x108;
#ifdef KZ_MOLTENVK
    const u32 count=targetCount();
    supported |= mask == 0xf3 && (t.format == 0x148 || (t.format == 0x4148 && count==1));
    supported |= count==1 && (t.format==0x148 || t.format==0x108) && !(mask&~0xf3u) &&
                 (!(mask&0xf0) || (mask&0xf0)==0xf0);
#else
    // 0x108 and 0x148 are the same linear A8R8G8B8 colour target; 0x148 only adds the
    // D24S8 field, which the colour fill never touches.
    supported |= (mask & 0xf0) == 0xf0 && (t.format == 0x108 || t.format == 0x148);
    // No depth surface exists here, and no draw ever writes or reads one: the depth and
    // stencil bits of a clear are consumed, said once, and nothing else happens with
    // them. A clear of depth alone fills nothing at all.
    if (mask & 3) {
        static bool said; if (!said) { said = true; kz_log("headless RSX: a depth or stencil clear is consumed; there is no depth surface without a renderer"); }
        if (!(mask & 0xf0)) return;
    }
    supported &= t.enabled==1;
#endif
    if (!supported || t.dma != 0xfeed0000 ||
        !w || !h || ((t.horizontal | t.vertical) & 0xffff) || t.pitch < w * 4 ||
        ((t.pitch | t.offset) & 3) || u64(t.offset) + u64(t.pitch)*h > localSize)
        kz_fatal(nullptr,"unsupported RSX clear (format=%x mask=%x)",t.format,mask);
    auto* dst = g_mem + gcm_local(t.offset);
#ifdef KZ_MOLTENVK
    // A load observes prior GPU writes. Resolve them before taking a snapshot.
    if (usesPrevious() || !(mask&0xf0) || (zeta.dma && (mask&3)!=3 && frame.zeta.guest)) finish(false);
    else flushPrevious();
    if (frame.guest) previous=std::move(frame);
    frame = {dst,t.pitch,w,h,t.color,t.depth,{},t.format==0x4148,count};
    if (!(mask&0xf0)) frame.loadMask|=1;
    if (mask&3) {
        attachDepth();
        frame.loadMask&=~((mask&3)<<1);
    }
    for (u32 i=0;i+1<count;++i) {
        const auto& slot=extra[i];
        u64 end=u64(slot.offset)+u64(slot.pitch)*h;
        if (slot.dma!=0xfeed0000 || slot.pitch<w*4 || ((slot.offset|slot.pitch)&3) || end>localSize)
            kz_fatal(nullptr,"invalid RSX colour target %u",i+1);
        for (u32 j=0;j<=i;++j) {
            const auto start=j ? extra[j-1].offset : t.offset;
            const auto pitch=j ? extra[j-1].pitch : t.pitch;
            if (start<end && slot.offset<u64(start)+u64(pitch)*h) kz_fatal(nullptr,"overlapping RSX outputs");
        }
        frame.extra[i]={g_mem+gcm_local(slot.offset),slot.pitch};
    }
#else
    for (u32 y = 0; y < h; ++y)
        std::fill_n(reinterpret_cast<u32*>(dst + size_t(y)*t.pitch),w,bs(t.color));
#endif
}
#ifndef KZ_MOLTENVK
// Nothing is drawn here, so drawing cannot change a fill: draw calls are consumed, and
// GPU pixel counts are answered as the PC runtime's no-renderer mode answers them
// (rsx_null.cpp): a FIXED value, logged as such, or exactly zero when no draw has
// happened since the counter was cleared. Whatever the engine decides from such a
// count (light visibility, occlusion, coronas) is meaningless without a renderer.
// State that cannot change a fill is accepted too; the full renderer's clear does not
// consult the write mask (vkCmdClearAttachments semantics), and the classification is
// the renderer's own table (gpu/methods.h). An expectation whose value the renderer
// has not implemented is logged once, not fatal, because nothing is drawn with it
// here. A method the table does not know still stops.
constexpr u32 FAKE_PIXELS = 1000;
u32 draws, since_clear, dma_report = 0x66626660;
void expected_value(u32 m, u32 v) {
    static bool said[0x800];
    const auto* n = table_note(m);
    if (n->k == EXPECT && n->value != v && !said[m >> 2]) {
        said[m >> 2] = true;
        kz_log("headless RSX: %s: %04X = %08X, the renderer implements %08X", n->what ? n->what : "method", m, v, n->value);
    }
}
void consumed(u32 m, u32 v) {
    switch (m) {
    case BEGIN_END: if (v) { draws++; since_clear++; } return;
    case VERTEX_BATCH: case INDEX_BATCH: case INLINE_ARRAY: case ELEMENT_U16: case ELEMENT_U32: return;   // consumed with the draw
    case DMA_REPORT: dma_report = v; return;
    case CLEAR_REPORT: since_clear = 0; return;
    case GET_REPORT: { // report {u64 time in ns, u32 value, u32 0}; type 1 counts pixels that passed the depth test
        if (v >> 24 != 1) kz_fatal(nullptr, "headless RSX: report type %u needs a renderer", v >> 24);
        u32 ea = gcm_report_ea(dma_report, v & 0xFFFFFF), px = since_clear ? FAKE_PIXELS : 0;
        static u64 fakes; if (px && (++fakes <= 5 || fakes % 1000 == 0))
            kz_log("headless RSX: report at %08X answered with the FIXED value %u pixels (fake answer %llu)", ea, px, fakes);
        st32(g_mem + ea + 8, px); st32(g_mem + ea + 12, 0); st64(g_mem + ea, gcm_time_ns());
        return; }
    }
    if (const auto* n = table_note(m)) { expected_value(m, v); return; }
    kz_fatal(nullptr, "unsupported headless RSX method %04X = %08X", m, v);
}
#endif
}
void rsx_init() {
#ifdef KZ_MOLTENVK
    kz_log("RSX: MoltenVK, translated VP/FP, triangles/strips/fans");
#else
    kz_log("headless RSX: linear A8R8G8B8 clears only; no presentation");
#endif
}
void rsx_method(u32 m, u32 v) {
    using namespace rsx;
    // Optional bounded state trace, no vertex/fragment program data or texture contents.
    static const bool trace=std::getenv("KZ_RSX_STATE")!=nullptr;
    if (trace) {
        static unsigned logged=0;
        const auto* n=table_note(m);
        if (logged<4096 && (m==CLEAR_BUFFERS || m==BEGIN_END || (n && n->k==STATE))) {
            ++logged; kz_log("rsx-state %04X %08X",m,v);
        }
    }
    switch (m) {
    case DMA_COLOR_A: target.dma = v; break;
    case RT_HORIZ: target.horizontal = v; break;
    case RT_VERT: target.vertical = v; break;
    case RT_FORMAT: target.format = v; break;
    case PITCH_A: target.pitch = v; break;
    case OFFSET_A: target.offset = v; break;
    case RT_ENABLE: target.enabled = v; break;
    case CLEAR_COLOR: target.color = v; break;
    case CLEAR_DEPTH: target.depth = v; break;
    case CLEAR_BUFFERS: clear(v); break;
    default:
#ifdef KZ_MOLTENVK
        if (geometry(m,v)) break;
        // As in the shared renderer, NOTED registers need no draw state.
        // Only accept EXPECT registers at the actual supported value.
        if (const auto* note=table_note(m)) {
            if (note->k==NOTED || (note->k==EXPECT && v==note->value)) break;
            if (note->k==EXPECT) kz_fatal(nullptr,"MoltenVK: %s (%04X) = %08X, expected %08X",
                                         note->what,m,v,note->value);
        }
        kz_fatal(nullptr,"unsupported MoltenVK RSX method %04X = %08X",m,v);
#else
        consumed(m, v);
#endif
        break;
    }
}
void rsx_methods(u32 m, const u32* data, u32 n, bool same) {
    for (u32 i=0; i<n; ++i) rsx_method(m+(same ? 0 : 4*i), bs(data[i]));
}
void rsx_sync() {
#ifdef KZ_MOLTENVK
    finish(false);
#endif
}
bool rsx_release(u32, u32) { rsx_sync(); return false; }
bool rsx_aside_begin(const u32*, u32) { return false; }
void rsx_aside_play(bool) { kz_fatal(nullptr,"deferred RSX playback unavailable"); }
void rsx_flip(u32 offset, u32 pitch, u32 width, u32 height) {
#ifdef KZ_MOLTENVK
    static const bool stats=std::getenv("KZ_RSX_STATS")!=nullptr;
    const bool pending=frame.guest!=nullptr;
    if (!width || !height || u64(width)*4>pitch || u64(offset)+u64(height)*pitch>localSize)
        kz_fatal(nullptr,"invalid display surface %08x %ux%u pitch %u",offset,width,height,pitch);
    auto* display=g_mem+gcm_local(offset);
    if (frame.guest==display && frame.width==width && frame.height==height && frame.pitch==pitch) {
        finish(true);
    } else {
        // A label can complete the render before FLIP. The display may also
        // differ from the last offscreen target. Scan out the selected buffer.
        finish(false);
        if (mvk_has_window()) {
            MvkFrame image{};
            image.guest=display; image.width=width; image.height=height; image.pitch=pitch;
            image.loadMask=1; image.scanout=true;
            mvk_render(image,true);
        }
    }
    mvk_capture_frame(display,pitch,width,height);
    if (stats && (gcm_flips()<10 || gcm_flips()%30==0)) {
        kz_log("RSX stats: flip=%llu pending=%u draws=%u presented=%u submissions=%u",gcm_flips()+1,
               unsigned(pending),mvk_completed_draws(),mvk_presentations(),mvk_stats().submissions);
    }
#endif
    if (gcm_flips()<2) kz_log("RSX flip: %ux%u pitch %u at %08X", width, height, pitch, offset);
}
void rsx_tick(int) {}
void rsx_report() {
    kz_log("offscreen flips: %llu", gcm_flips());
#ifndef KZ_MOLTENVK
    kz_log("draw calls consumed, nothing drawn: %u", draws);
#endif
}