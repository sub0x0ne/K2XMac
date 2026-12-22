// Programs, pipelines, render passes, framebuffers, samplers and texture sets: everything that is created once and looked up by key.
#pragma once
#include "vk.h"

namespace rsx {
struct VProg { u32 id; u64 hash; std::vector<u8> code; VpInfo info; };
struct FProg { u32 id; u64 hash; std::vector<u8> code; FpInfo info; std::vector<u16> buffered; bool wide, known; }; // code has the buffered quads zeroed
void programs_load(const char* path);                                  // the shipped programs: which constants of each one are patched
VProg* vprog_get(const u8* code, u32 max_instructions);                // big-endian microcode
FProg* fprog_get(u32 ea, u32 control, const u8** code = nullptr);       // microcode in guest memory; a program already seen at ea is only compared. null: no program there. code: where its constants are
extern u32 program_blocks;                                             // advances at the label with which the engine gives a block of its frame memory back
void fprog_constants(const FProg& p, const u8* code, u8* out);         // the buffered quads as host floats

constexpr u32 blend_bits(bool on, u32 sc, u32 dc, u32 oc, u32 sa, u32 da, u32 oa, u32 mask) { return on | sc << 1 | dc << 6 | oc << 11 | sa << 14 | da << 19 | oa << 24 | mask << 27; } // VkBlendFactor, VkBlendOp, VkColorComponentFlags
#pragma pack(push, 1)
struct PipeKey {                                                       // plain bytes: hashed, compared and saved as they are
    u32 vprog = 0, fprog = 0;
    u8 attr[16][4]{}; u32 reads = 0; u8 points = 0;                    // VpOptions
    u32 control = 0; u8 tex[16]{}; u8 alpha_func = 0, srgb = 0, stipple = 0; u16 sprite = 0, centroid = 0; // FpOptions
    u16 color[4]{}; u16 depth = 0; u8 samples = 1;                     // formats as VkFormat, 0 = none
    u32 blend[4]{};
    u8 topology_class = 0, polygon = 0, alpha_to_coverage = 0, alpha_to_one = 0, logic = 0, depth_clamp = 0; u16 sample_mask = 0xFFFF; // class: 0 points, 1 lines, 2 triangles; logic: 0 off, else 1 + VkLogicOp
    u8 fixed[16]{};                                                    // DrawState::cull .. st_func when the driver lacks extended dynamic state
};
#pragma pack(pop)
inline u16 raised_mask(u16 m, u32 n) { const u16 b = n == 8 ? 0xC6 : 0x0A, a = n == 8 ? 0x39 : 0x05; return n <= 2 ? m : (u16)((m & 1 ? b : 0) | (m & 2 ? a : 0)); } // of the engine's two samples; Vulkan's first of two is the engine's second. Halves as in glsl/common.glsl
Pipeline* pipeline_get(const PipeKey& k);                              // starts the compilation in the background if it is new
void pipeline_init(const std::string& cache_dir, u32 threads = 0); // threads that compile; 0: what can be spared while the game runs
void pipelines_for(u32 samples, u32 resolve);                           // MSAA changed: prepares in the background what was drawn so far, for that many samples
void pipeline_save();
u32 pipeline_pending();
int prepare_pipelines(const char* cache_dir, const char* programs, u32 threads, void (*progress)(u32 done, u32 total));
extern u64 stat_pipelines, stat_pipeline_stall_us; extern std::atomic<u64> stat_pipeline_stalls;

constexpr u16 DEPTH_GENERAL = 0x4000; // with TargetKey::depth: the image is in VK_IMAGE_LAYOUT_GENERAL (Image::general)
constexpr u16 DEPTH_READ_ONLY = 0x8000; // with TargetKey::depth: shaders read the depth during the pass, only the stencil is written
struct TargetKey { u16 color[4]{}; u16 depth = 0; u16 samples = 1; bool operator<(const TargetKey& o) const { return memcmp(this, &o, sizeof *this) < 0; } };
VkRenderPass render_pass(const TargetKey& k);
VkFramebuffer framebuffer(VkRenderPass rp, const VkImageView* views, u32 count, u32 w, u32 h);
void framebuffers_drop(Image* i);                                      // before an attachment is released

struct SamplerKey {
    u8 min = 1, mag = 1, mip = 0, wrap[3] = { 3, 3, 3 }, compare = 0, aniso = 0, border = 0, pad = 0; short bias = 0; u16 lod_min = 0, lod_max = 0; // LODs in 1/256; mip: 0 none, 1 nearest, 2 linear; compare: 0 none, else 1 + VkCompareOp
    bool operator<(const SamplerKey& o) const { return memcmp(this, &o, sizeof *this) < 0; }
};
VkSampler sampler_get(const SamplerKey& k);
struct TexBind { VkImageView view; VkSampler sampler; VkImageLayout layout; u32 uid; };
VkDescriptorSet texture_set(const TexBind* t, u32 mask);               // t[unit] for each unit in mask

// Fixed helper pipelines. Layouts and sets are the same as for engine draws; parameters are push constants.
enum Util { U_MS_TO_TEXEL, U_DEPTH_TO_TEXEL, U_MS_DEPTH_TO_TEXEL, U_DEPTH16_TO_TEXEL, U_MS_DEPTH16_TO_TEXEL, U_TEXEL_TO_MS, U_TEXEL_TO_DEPTH, U_TEXEL_TO_STENCIL, U_TEXEL_RESIZE, U_SOLID, U_SOLID4, U_OVERLAY, U_COUNT }; // U_OVERLAY: blends premultiplied alpha
struct UtilPush { s32 ax = 1, ay = 1, flags = 0, bit = 0; float color[4]{}; };
VkPipeline util_pipeline(Util u, const TargetKey& t, u32 color_masks, bool depth_write, u32 stencil_write); // color_masks: 4 bits per target
}
