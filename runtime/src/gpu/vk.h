// Vulkan layer: device, memory, images, batches of commands and the thread that records them.
//
// Two threads take part. The front end (the RSX command-queue thread) decides everything, in order: it appends commands to the
// current Batch and tracks image layouts. The recorder thread turns finished batches into command buffers, submits and presents.
// A batch is owned by exactly one of them at a time, so there are no locks on the hot path.
#pragma once
#include "shader.h"
#include <vulkan/vulkan.h>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace rsx {
struct MemBlock;
struct Mem { VkDeviceMemory m = VK_NULL_HANDLE; VkDeviceSize off = 0, size = 0; u8* map = nullptr; MemBlock* block = nullptr; };
struct Buffer { VkBuffer b = VK_NULL_HANDLE; Mem mem; VkDeviceSize size = 0; };

struct Image {
    VkImage i = VK_NULL_HANDLE; Mem mem; VkFormat fmt{}; VkImageAspectFlags aspect = 0;
    u32 w = 0, h = 0, d = 1, levels = 1, layers = 1, samples = 1; bool cube = false, mutable_fmt = false;
    bool general = false;                                                     // vk.depth_general: this depth image is drawn to and read in VK_IMAGE_LAYOUT_GENERAL (image_layout)
    bool listed = false; VkFormat twin{};                                     // vk.view_lists: the driver was told that only fmt and twin (its sRGB or plain counterpart, if any) are viewed
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; bool written = false;   // front end's view: state after all commands so far
    u64 last_batch = 0; u32 uid = 0, gen = 0;                                 // gen: goes up when the image is taken from the texture it belonged to
    std::map<u64, VkImageView> views;
};
struct ImageDesc { VkFormat fmt; u32 w, h, d = 1, levels = 1, layers = 1, samples = 1; bool cube = false, mutable_fmt = false; VkImageUsageFlags usage = 0; };

struct Device {
    VkInstance inst; VkPhysicalDevice phys; VkDevice dev; VkQueue queue; u32 family;
    VkPhysicalDeviceProperties props; VkPhysicalDeviceFeatures feat; VkPhysicalDeviceMemoryProperties mem;
    VkFormat depth24;                                                  // D24S8, or D32F+S8 where the former does not exist
    bool eds = false, conditional = false, triangle_fans = true;
    bool depth_general = false;                                        // AMD cards (KZ_DEPTH_GENERAL=0 or 1 decides otherwise): the depth and stencil surfaces stay in VK_IMAGE_LAYOUT_GENERAL. See image_layout
    bool view_lists = false;                                           // images that are viewed with a second format name it (VK_KHR_image_format_list). AMD cards; KZ_VIEW_LISTS=0 or 1 decides otherwise. See image_create
    PFN_vkCmdSetCullModeEXT SetCullMode; PFN_vkCmdSetFrontFaceEXT SetFrontFace; PFN_vkCmdSetPrimitiveTopologyEXT SetPrimitiveTopology;
    PFN_vkCmdSetDepthTestEnableEXT SetDepthTestEnable; PFN_vkCmdSetDepthWriteEnableEXT SetDepthWriteEnable; PFN_vkCmdSetDepthCompareOpEXT SetDepthCompareOp;
    PFN_vkCmdSetDepthBoundsTestEnableEXT SetDepthBoundsTestEnable; PFN_vkCmdSetStencilTestEnableEXT SetStencilTestEnable; PFN_vkCmdSetStencilOpEXT SetStencilOp;
    PFN_vkCmdBeginConditionalRenderingEXT BeginConditional; PFN_vkCmdEndConditionalRenderingEXT EndConditional;
};
extern Device vk;
// The engine draws to the depth surface and reads it as a texture in turn, several times a frame. With the layouts made for each use, AMD's driver packs the depth while it is
// drawn to and unpacks it each time it becomes readable. On an RX 6600 (driver 26.11.2) the second unpacking of a frame left rows 4 to 7 of every packed block of 8x8 pixels
// at one constant value (docs/RENDERER.md, 20 December 2026). In VK_IMAGE_LAYOUT_GENERAL an image has to be readable at any time, so it is never packed and nothing is unpacked.
// The renderer goes on thinking in the three layouts; this is what Vulkan is told.
inline VkImageLayout image_layout(const Image* i, VkImageLayout l) {
    return i->general && (l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL || l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL) ? VK_IMAGE_LAYOUT_GENERAL : l;
}
extern std::atomic<u32> vk_errors;                                     // validation errors seen so far
#define VKC(x) do { VkResult r_ = (x); if (r_ < 0) kz_fatal(nullptr, "vulkan: %s = %d (%s:%d)", #x, (int)r_, __FILE__, __LINE__); } while (0)

struct InitOptions { bool window = true, validate = false; std::string cache_dir; };
void vk_init(const InitOptions& o);
void vk_shutdown();                                                    // waits for everything, joins the recorder; used by tools and tests

Buffer buffer_create(VkDeviceSize size, VkBufferUsageFlags usage, bool host, bool cached = false);
void buffer_destroy(Buffer& b);
Image* image_create(const ImageDesc& d);
void image_destroy_now(Image* i);
enum : u32 { SW_R, SW_G, SW_B, SW_A, SW_0, SW_1 };
constexpr u32 sw(u32 r, u32 g, u32 b, u32 a) { return r | g << 3 | b << 6 | a << 9; }
constexpr u32 SW_ID = SW_R | SW_G << 3 | SW_B << 6 | SW_A << 9;
VkImageView image_view(Image* i, VkImageViewType type, VkFormat fmt, VkImageAspectFlags aspect, u32 swizzle = SW_ID, u32 first_level = 0, u32 levels = 0); // swizzle: 3 bits per channel, see SW_*

// ---- commands
struct Pipeline { std::atomic<VkPipeline> p{ VK_NULL_HANDLE }; std::atomic<bool> ready{ false }; };
VkPipeline pipeline_wait(Pipeline* p);                                 // pipeline.cpp: waits, or compiles on the spot if nobody has started

struct DrawState {                                                     // everything that is dynamic
    VkRect2D scissor; float z_min, z_max, bias_const, bias_slope, blend[4], bounds_min, bounds_max, line_width;
    u32 st_cmp_mask[2], st_write_mask[2], st_ref[2];
    // the rest needs VK_EXT_extended_dynamic_state; without it the same values are part of the pipeline key
    u8 cull, front, topology, depth_test, depth_write, depth_func, bounds_test, stencil_test; u8 st_fail[2], st_zfail[2], st_pass[2], st_func[2];
};
struct DrawCmd {
    Pipeline* pipe; VkDescriptorSet tex; u32 vs_off, fs_off, vs_set;   // vs_set: which vertex/uniform descriptor set (always 0 for now)
    u32 count, first, index_off; u8 index;                             // index: 0 none, 2 or 4 bytes
    DrawState s;
};
struct PassBegin { VkRenderPass rp; VkFramebuffer fb; u32 w, h; u32 target, depth, formats; }; // the last three: addresses and number of colour targets, for KZ_GPU_PASSES
struct Present { Image* src = nullptr; VkRect2D rect{}; bool filter = true; Image* overlay = nullptr; VkDescriptorSet overlay_set = VK_NULL_HANDLE; VkPipeline overlay_pipe = VK_NULL_HANDLE; }; // overlay: the FPS counter (counter.cpp), top right

// A copy out of the game's memory into upload memory that has been put off: the recorder does it before it records the batch, so that the queue thread, which everything waits for, does
// not have to. The game may use that memory again once a label behind the draw says so, so chores_settle() comes before every label.
struct Chore { void (*run)(const Chore&); u8* dst; const u8* src; u32 n; u32 a = 0, b = 0, c = 0; u64 more[4]{}; void (*then)(const Chore&) = nullptr; u64 sum = 0, when = 0; }; // then, sum, when: KZ_CHORE_CHECK
struct Cmd { enum Type : u8 { DRAW, PASS, END, FN, QUERY, QUERY_END } type; u32 index; };
using Fn = std::function<void(VkCommandBuffer)>;

struct Upload { VkImage i; VkImageAspectFlags aspect; VkImageLayout from, to; bool waits; std::vector<VkBufferImageCopy> regions; }; // waits: an earlier batch may still read the image
struct Batch {
    u64 id = 0; VkCommandPool pool = VK_NULL_HANDLE; VkCommandBuffer pre_cb, cb; VkFence fence = VK_NULL_HANDLE; std::atomic<bool> submitted{ false };
    std::vector<Cmd> cmds; std::vector<DrawCmd> draws; std::vector<PassBegin> passes; std::vector<Fn> fns, pre; std::vector<Upload> uploads; bool pre_waits = false; /* pre overwrites vertices that an earlier batch may still read */
    VkQueryPool queries = VK_NULL_HANDLE, times = VK_NULL_HANDLE; u64 sent_ns = 0; u32 query_count = 0; std::vector<u64> marks; std::vector<std::pair<const char*, u32>> fn_names; /* what each time stamp behind the first two ends */
    Present present;
    std::vector<std::function<void()>> done;                           // run on the front end once the GPU has finished the batch
    u64 ring_end = 0, vring_begin = 0, vring_end = 0;
    std::vector<Chore> chores; std::atomic<u32> chores_taken{ 0 }, chores_done{ 0 };
};
constexpr u32 QUERIES_PER_BATCH = 2048;
void chore(const Chore& c);                                            // n: bytes read at src, which lies in guest memory
void chores_settle();                                                  // on return all of them are done; the queue thread helps
void chores_before_write(u32 ea, u32 size);                            // the same, if one of them reads these pages
extern Batch* cur;                                                     // the batch being filled; never null after vk_init
extern u64 stat_gpu_ns;                                                // time the GPU spent in finished batches
void batch_submit();                                                   // hands cur to the recorder and opens a new one
extern void (*batch_closing)();                                        // called before a batch is handed over, to finish its commands
void batch_wait(u64 id);                                               // returns once batch id is finished and its done list has run
void batch_poll();                                                     // runs done lists of finished batches without waiting
bool batch_busy();                                                     // anything submitted and not finished?
u64 batch_finished();                                                  // id of the last finished batch
extern const bool marks_on;                                             // KZ_GPU_PASSES
inline void cmd_fn(Fn f, const char* what = __builtin_FUNCTION(), u32 line = __builtin_LINE()) { cur->cmds.push_back({ Cmd::FN, (u32)cur->fns.size() }); cur->fns.push_back(std::move(f)); if (marks_on) { cur->fn_names.resize(cur->fns.size()); cur->fn_names.back() = { what, line }; } }
void image_release(Image* i);                                          // destroyed when the GPU no longer needs it
void release_later(std::function<void()> f);                           // the same for anything else

// Ring for data copied from the guest: uniforms, indices, staging. Valid until the current batch has finished.
// ring_room() must come first: it may submit the current batch and wait, after which older ring pointers are void.
struct RingPtr { u8* p; u32 off; };
extern Buffer ring;
void ring_room(u64 bytes, u64 vertex_bytes);                            // includes alignment losses
RingPtr ring_alloc(u32 size, u32 align);
// Vertex memory: one device-local buffer that holds a mirror of RSX-local memory followed by a ring for changing vertices. The ring
// is written through host memory and copied before the batch's own draws.
extern Buffer vmem; extern VkDeviceSize vmem_ring_base;
RingPtr vring_alloc(u32 size, u32 phase);                              // off is relative to vmem; off % 4 == phase

// Layout transitions, with a full dependency on earlier writes. Must be called outside a render pass.
void image_use(Image* i, VkImageLayout to, bool will_write);
void pre_upload(Image* i, std::vector<VkBufferImageCopy> regions);     // ring -> image, before the batch's draws; the image must be new to this batch
extern VkDescriptorSetLayout set_state, set_tex, set_capture; extern VkPipelineLayout pipe_layout;
extern VkDescriptorSet state_set;
extern u64 stat_waits, stat_wait_us;                                   // times the front end had to wait for the GPU
void set_window_title(const char* s);
#ifdef __APPLE__
void vk_set_metal_layer(void* layer, void (*set_title)(const char*) = nullptr);
void vk_metal_layer_resized();
#endif
}
