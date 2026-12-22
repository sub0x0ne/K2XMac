#pragma once
#include "runtime.h"
#include <vector>
#include <memory>
#include <compare>

struct MvkPrograms { std::vector<u32> vs, fs; };
// Immutable state used to select a pipeline. Dynamic state lives on the draw.
struct MvkStencilOps {
    u32 func=0x207, fail=0x1e00, depthFail=0x1e00, pass=0x1e00;
    auto operator<=>(const MvkStencilOps&) const = default;
};
struct MvkStencilMasks { u32 ref=0, read=255, write=255; };
struct MvkRaster {
    u32 writeMask=0x01010101, src=0x00010001, dst=0, equation=0x80068006;
    MvkStencilOps ops[2];
    u32 targets=1, mrtMask=0xfff0, mrtBlend=0;
    bool blend=false, stencil=false, msaa=false;
    bool counterClockwise=true, cull=false, bounds=false;
    u32 cullFace=0x405;
    auto operator<=>(const MvkRaster&) const = default;
};

inline constexpr u32 mvkTextureUnits=16;
struct MvkTexture {
    u32 unit=0;
    enum class Encoding { RGBA, BC1, BC2, BC3 } encoding=Encoding::RGBA;
    std::vector<u8> texture; // packed RGBA or native BC blocks
    u32 texWidth=0, texHeight=0;
    u32 levels=1;
    bool cube=false, srgb=false;
    u32 mipOffset[13]{}; // tightly packed staging offsets, 4096 down to 1
    struct Filter {
        u32 min=1, mag=1, minLod=0, maxLod=0, wrapU=3, wrapV=3;
        bool operator==(const Filter&) const = default;
    } filter;
    int sourceSlot=-1; // otherwise sample the previous pass's resolved colour image
};

// Snapshot guest buffers when a draw ends: the producer may reuse them before flip.
struct MvkDraw {
    std::shared_ptr<const MvkPrograms> programs;
    std::vector<u32> uniforms, indices;
    MvkRaster raster;
    u32 left=0,top=0,width=0,height=0,blendColor=0;
    MvkStencilMasks stencil[2];
    float fragmentParams[8+4*mvkTextureUnits]={1,1,0,0,1,0,0,0};
    std::vector<u8> vertices;
    std::vector<MvkTexture> textures; // active fragment units in binding order
    u32 compare;
    bool depthTest, depthWrite;
    float slope=0, minDepth=0, maxDepth=1;
    bool countSamples=false;
    u64 samples=0; // GPU result after the submission fence
};
struct MvkFrame {
    u8* guest = nullptr;
    u32 pitch, width, height, argb, depth;
    std::vector<MvkDraw> draws;
    bool msaa=false;
    u32 targets=1;
    struct Output { u8* guest; u32 pitch; } extra[3]{};
    struct Report { size_t afterDraw; u32 address; u64 timestamp; }; // address zero resets the tally
    std::vector<Report> reports;
    Output zeta{}; // guest Z24S8; null for a pass-local attachment
    u32 loadMask=0; // 1 = colour, 2 = depth, 4 = stencil from guest memory
    bool scanout=false; // present already synchronized guest bytes without writing them back
    Output output(u32 slot) const { return slot ? extra[slot-1] : Output{guest,pitch}; }
};
// Optional CAMetalLayer. Set on startup before creating the FIFO thread.
void mvk_set_layer(void* layer);
// Only opt in for a displayed surface that will not be read by the guest.
void mvk_display_only(bool enable);
void mvk_layer_changed();
bool mvk_has_window();
u32 mvk_swapchains();
u32 mvk_presentations();
void mvk_render(MvkFrame& frame, bool present=false, MvkFrame* producer=nullptr);
u32 mvk_completed_clears();
u32 mvk_completed_draws();
struct MvkStats { u32 allocations, uploads, pipelines, readbacks, submissions, directSamples; };
MvkStats mvk_stats();