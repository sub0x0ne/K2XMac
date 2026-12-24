// Vulkan device, memory, batches, recorder thread and swapchain. See vk.h for the threading rules.
#include "../display_sync.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#elif defined(__APPLE__)
#define VK_USE_PLATFORM_METAL_EXT
#include <pthread.h>
#include <sched.h>
#endif
#include "vk.h"
#include "../gcm.h"
#include "../runtime.h"
#include "../port_settings.h"
#include "counter.h"
#include "pipeline.h"
#include "watch.h"
#include <algorithm>
#include <array>
#include <map>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace rsx {
Device vk; std::atomic<u32> vk_errors{ 0 }; Batch* cur; Buffer ring, vmem; VkDeviceSize vmem_ring_base;
VkDescriptorSetLayout set_state, set_tex, set_capture; VkPipelineLayout pipe_layout; VkDescriptorSet state_set; u64 stat_waits, stat_wait_us;
static VkDebugUtilsMessengerEXT messenger;

static constexpr u32 RING_SIZE = 192u << 20, VRING_SIZE = 64u << 20, MIRROR_SIZE = 256u << 20, UBO_SLACK = 65536, BATCHES = 32;

// ---- memory: blocks per memory type, first fit. Images and buffers never share a block (bufferImageGranularity).
struct MemBlock { VkDeviceMemory m; u32 type; bool image; u8* map; VkDeviceSize size; std::map<VkDeviceSize, VkDeviceSize> free; };
static std::vector<MemBlock*> blocks; static std::mutex mem_mutex;
static Mem mem_take(const VkMemoryRequirements& r, VkMemoryPropertyFlags want, VkMemoryPropertyFlags prefer, bool image) {
    std::lock_guard g(mem_mutex); u32 type = ~0u;
    for (int pass = 0; pass < 2 && type == ~0u; pass++) for (u32 i = 0; i < vk.mem.memoryTypeCount; i++) {
        auto f = vk.mem.memoryTypes[i].propertyFlags, need = pass ? want : want | prefer; if (r.memoryTypeBits >> i & 1 && (f & need) == need) { type = i; break; } }
    if (type == ~0u) kz_fatal(nullptr, "vulkan: no memory type with properties %X", want);
    auto fit = [&](MemBlock* b) -> Mem {
        for (auto [o, s] : b->free) {
            VkDeviceSize a = (o + r.alignment - 1) / r.alignment * r.alignment; if (a + r.size > o + s) continue;
            b->free.erase(o); if (a > o) b->free[o] = a - o; if (a + r.size < o + s) b->free[a + r.size] = o + s - a - r.size;
            return { b->m, a, r.size, b->map ? b->map + a : nullptr, b };
        }
        return {};
    };
    for (auto* b : blocks) if (b->type == type && b->image == image) if (Mem m = fit(b); m.block) return m;
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO }; ai.allocationSize = std::max<VkDeviceSize>(r.size, 64 << 20); ai.memoryTypeIndex = type;
    auto* b = new MemBlock{ VK_NULL_HANDLE, type, image, nullptr, ai.allocationSize, {} }; VKC(vkAllocateMemory(vk.dev, &ai, nullptr, &b->m));
    if (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) VKC(vkMapMemory(vk.dev, b->m, 0, VK_WHOLE_SIZE, 0, (void**)&b->map));
    b->free[0] = b->size; blocks.push_back(b); return fit(b);
}
static void mem_give(Mem& m) {
    if (!m.block) return;
    std::lock_guard g(mem_mutex); auto& f = m.block->free; auto it = f.emplace(m.off, m.size).first;
    if (auto n = std::next(it); n != f.end() && it->first + it->second == n->first) { it->second += n->second; f.erase(n); }
    if (it != f.begin()) { auto p = std::prev(it); if (p->first + p->second == it->first) { p->second += it->second; f.erase(it); it = p; } }
    if (it->second == m.block->size && m.block->size > 64 << 20) { vkFreeMemory(vk.dev, m.block->m, nullptr); blocks.erase(std::find(blocks.begin(), blocks.end(), m.block)); delete m.block; } // keep ordinary blocks for reuse
    m = {};
}
Buffer buffer_create(VkDeviceSize size, VkBufferUsageFlags usage, bool host, bool cached) {
    Buffer b; b.size = size; VkBufferCreateInfo ci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; ci.size = size; ci.usage = usage; VKC(vkCreateBuffer(vk.dev, &ci, nullptr, &b.b));
    VkMemoryRequirements r; vkGetBufferMemoryRequirements(vk.dev, b.b, &r);
    b.mem = mem_take(r, host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, cached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0, false);
    VKC(vkBindBufferMemory(vk.dev, b.b, b.mem.m, b.mem.off)); return b;
}
void buffer_destroy(Buffer& b) { if (b.b) { vkDestroyBuffer(vk.dev, b.b, nullptr); mem_give(b.mem); } b = {}; }

static VkImageAspectFlags aspect_of(VkFormat f) {
    switch (f) { case VK_FORMAT_D16_UNORM: case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; default: return VK_IMAGE_ASPECT_COLOR_BIT; }
}
// A view in another format is wanted for one thing only: the same texels read or written as sRGB. An image made with VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT and nothing more may be viewed
// in every format of its size, and AMD's driver then cannot let the texture units read its compressed render targets (DCC): it has to unpack them at every change from target to
// texture. On an RX 6600 with driver 26.11.2 that step left blocks of 8x4 pixels with the contents from before the last draw (docs/RENDERER.md, 20 December 2026). Told which two
// formats there are, the driver treats the image as it does the render targets of every other program. The one other view the engine asks for, a colour surface read as two half
// floats, gets a copy in that format instead (surface_alias).
VkFormat format_twin(VkFormat f) {
    switch (f) { case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB; case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM; case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK; case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK; case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK; case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK; case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK; default: return VK_FORMAT_UNDEFINED; }
}
Image* image_create(const ImageDesc& d) {
    static std::atomic<u32> uid{ 1 }; auto* i = new Image; i->fmt = d.fmt; i->w = d.w; i->h = d.h; i->d = d.d; i->levels = d.levels; i->layers = d.layers; i->samples = d.samples; i->cube = d.cube; i->mutable_fmt = d.mutable_fmt; i->aspect = aspect_of(d.fmt); i->uid = uid++;
    VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO }; ci.imageType = d.d > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D; ci.format = d.fmt; ci.extent = { d.w, d.h, d.d }; ci.mipLevels = d.levels; ci.arrayLayers = d.layers;
    ci.samples = (VkSampleCountFlagBits)d.samples; ci.usage = d.usage; ci.flags = (d.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) | (d.mutable_fmt ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0);
    VkImageFormatListCreateInfo fl{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO }; VkFormat both[2] = { d.fmt, format_twin(d.fmt) };
    if (d.mutable_fmt && vk.view_lists && d.samples == 1) { i->listed = true; i->twin = both[1]; fl.viewFormatCount = both[1] ? 2 : 1; fl.pViewFormats = both; ci.pNext = &fl; if (!both[1]) ci.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; }
    VKC(vkCreateImage(vk.dev, &ci, nullptr, &i->i)); VkMemoryRequirements r; vkGetImageMemoryRequirements(vk.dev, i->i, &r);
    i->mem = mem_take(r, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, true); VKC(vkBindImageMemory(vk.dev, i->i, i->mem.m, i->mem.off)); return i;
}
void image_destroy_now(Image* i) { for (auto& [k, v] : i->views) vkDestroyImageView(vk.dev, v, nullptr); vkDestroyImage(vk.dev, i->i, nullptr); mem_give(i->mem); delete i; }
VkImageView image_view(Image* i, VkImageViewType type, VkFormat fmt, VkImageAspectFlags aspect, u32 swizzle, u32 first, u32 levels) {
    if (!levels) levels = i->levels - first;
    u64 key = (u64)fmt << 32 | (u64)type << 28 | (u64)aspect << 24 | (u64)swizzle << 10 | first << 5 | levels; if (fmt != i->fmt && (!i->mutable_fmt || (i->listed && fmt != i->twin))) kz_fatal(nullptr, "view format %d of an image with format %d", fmt, i->fmt);
    VkImageView& v = i->views[key]; if (v) return v;
    static const VkComponentSwizzle s[] = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE };
    VkImageViewCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO }; ci.image = i->i; ci.viewType = type; ci.format = fmt; ci.subresourceRange = { aspect, first, levels, 0, i->layers };
    if (swizzle != SW_ID) ci.components = { s[swizzle & 7], s[swizzle >> 3 & 7], s[swizzle >> 6 & 7], s[swizzle >> 9 & 7] };
    VKC(vkCreateImageView(vk.dev, &ci, nullptr, &v)); return v;
}

// ---- batches
static Batch batches[BATCHES]; static u64 next_id = 1, finished = 0; static u64 ring_head, ring_tail, vring_head, vring_tail; static Buffer vstage;
static std::deque<Batch*> work; static std::mutex work_mutex; static std::condition_variable work_cv, sent_cv; static std::thread recorder; static bool quit;
u64 batch_finished() { return finished; }
bool batch_busy() { return finished + 1 < cur->id; }
static void batch_open() { // next_id - 1 is the newest batch
    Batch& b = batches[next_id % BATCHES]; if (next_id > BATCHES) batch_wait(next_id - BATCHES);
    b.id = next_id++; b.cmds.clear(); b.draws.clear(); b.passes.clear(); b.fns.clear(); b.pre.clear(); b.uploads.clear(); b.chores.clear(); b.chores_taken = b.chores_done = 0; b.pre_waits = false; b.query_count = 0; b.present = {}; b.submitted = false; b.ring_end = ring_head; b.vring_begin = b.vring_end = vring_head; cur = &b;
}
// ---- copies that are put off
static u64 settled;                                                    // all chores of the batches up to this one are done
static std::vector<u64> read_by;                                       // per 4 KB page of guest memory: the last batch with a chore that reads it
// On, for testing by the player (KZ_CHORES=0 turns it off). The engine may reuse memory as soon as the queue has read past a draw (the get pointer), without a label, and a copy put
// off until then could read what the engine has already written there. No such case has been seen (the white ground of 15 December was the IO mapping), and no gain was measurable either.
static bool chores_on = [] { const char* e = getenv("KZ_CHORES"); return !e || *e != '0'; }();
static void chores_run(Batch& b) { const u32 n = (u32)b.chores.size(); for (u32 k; (k = b.chores_taken.fetch_add(8, std::memory_order_relaxed)) < n;) { const u32 e = std::min(k + 8, n); for (u32 i = k; i < e; i++) b.chores[i].run(b.chores[i]); b.chores_done.fetch_add(e - k, std::memory_order_release); } }
static void chores_wait(const Batch& b) {
    const u32 n = (u32)b.chores.size();
    for (u32 i = 0; b.chores_done.load(std::memory_order_acquire) < n; i++) {
        if (i < 2000) {
#if defined(__aarch64__)
            asm volatile("yield");
#elif defined(_WIN32) || defined(__x86_64__)
            _mm_pause();
#endif
        } else {
#ifdef _WIN32
            SwitchToThread();
#else
            sched_yield();
#endif
        }
    }
}
// KZ_CHORE_CHECK=1: was the memory still what it was when the copy was put off? Says how late the copy came.
static const bool check = [] { const char* e = getenv("KZ_CHORE_CHECK"); return e && *e == '1'; }();
static void checked(const Chore& c) {
    static std::atomic<u64> all, wrong, worst; const double late = (gcm_time_ns() - c.when) / 1e6; all++; if ((u64)late > worst) worst = (u64)late;
    if (hash_bytes(c.src, c.n) != c.sum) { const u64 n = ++wrong; if (n <= 40 || n % 1000 == 0) kz_log("chores: %08llX, %u bytes (%s) changed before they were copied, %.1f ms late; %llu of %llu copies wrong", (unsigned long long)(c.src - g_mem), c.n, c.a ? "texture" : "vertices", late, (unsigned long long)n, (unsigned long long)all.load()); }
    else if (const u64 n = all; n % 200000 == 0) kz_log("chores: %llu copies, %llu wrong, at most %llu ms late", (unsigned long long)n, (unsigned long long)wrong.load(), (unsigned long long)worst.load());
    c.then(c);
}
void chore(const Chore& given) {
    // Pictures in memory that the game shares with the RSX (30000000 on: the frames of films) are copied at once: those pages cannot be protected (watch.cpp), so a new frame written over the old one goes unnoticed.
    const u64 src = (u64)(given.src - g_mem); if (!chores_on || (given.a && src >= 0x30000000 && src < 0xC0000000)) { given.run(given); return; }
    Chore c = given; if (check) { c.then = c.run; c.run = checked; c.sum = hash_bytes(c.src, c.n); c.when = gcm_time_ns(); }
    if (read_by.empty()) read_by.resize(1u << 20); const u64 at = (u64)(c.src - g_mem); for (u64 p = at >> 12; p <= (at + c.n - 1) >> 12; p++) read_by[p] = cur->id;
    cur->chores.push_back(c);
}
void chores_settle() {
    for (u64 id = std::max(settled, cur->id > BATCHES ? cur->id - BATCHES : 0) + 1; id < cur->id; id++) { Batch& b = batches[id % BATCHES]; if (b.id == id && !b.submitted.load()) { chores_run(b); chores_wait(b); } }
    for (auto& c : cur->chores) c.run(c); cur->chores.clear(); settled = cur->id - 1;
}
void chores_before_write(u32 ea, u32 size) { if (read_by.empty() || !size) return; for (u64 p = ea >> 12, e = ((u64)ea + size - 1) >> 12; p <= e; p++) if (read_by[p] > settled) { chores_settle(); return; } }
void (*batch_closing)();
void batch_submit() {
    if (batch_closing) batch_closing();
    cur->ring_end = ring_head; cur->vring_end = vring_head;
    { std::lock_guard g(work_mutex); work.push_back(cur); } work_cv.notify_one(); batch_open();
}
u64 stat_gpu_ns;
// KZ_GPU_PASSES=FROM,SECONDS[,FILE]: the GPU's time for each render pass and each group of copies (the time from the end of the one before), summed by target and size.
static constexpr u32 MARKS = 1024; static double marks_from, marks_for; static char marks_file[200] = "build/runs/passes.txt"; const bool marks_on = [] { const char* e = getenv("KZ_GPU_PASSES"); return e && sscanf(e, "%lf,%lf,%199s", &marks_from, &marks_for, marks_file) >= 2; }();
struct PassTime { u64 ns = 0; u32 n = 0, draws = 0; }; static std::map<std::array<u32, 5>, PassTime> pass_times; static u64 marks_t0 = gcm_time_ns(), marks_flips; static std::map<u32, const char*>* names;
static void marks_read(Batch& b) {
    if (b.marks.empty()) return; const double now = (gcm_time_ns() - marks_t0) / 1e9; static bool done; if (done || now < marks_from) { if (!done) marks_flips = gcm_flips(); return; }
    std::vector<u64> t(b.marks.size() + 2); if (vkGetQueryPoolResults(vk.dev, b.times, 0, (u32)t.size(), t.size() * 8, t.data(), 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) return;
    u64 last = t[0]; for (size_t i = 0; i < b.marks.size(); i++) {
        const u64 m = b.marks[i]; std::array<u32, 5> key{ 0, 0, 0, 0, 0 }; u32 draws = 0; if (m >> 62 == 1) { auto& w = b.fn_names[m & 0xFFFF]; key[0] = w.second; static std::map<u32, const char*> seen; seen[w.second] = w.first; names = &seen; } else if (m >> 63) { const PassBegin& p = b.passes[m & 0xFFFF]; key = { p.target, p.depth, p.w, p.h, p.formats }; draws = (u32)(m >> 16 & 0xFFFF); }
        auto& q = pass_times[key]; q.ns += (u64)((std::max(t[i + 2], last) - last) * (double)vk.props.limits.timestampPeriod); q.n++; q.draws += draws; last = std::max(last, t[i + 2]); }
    if (now < marks_from + marks_for) return; done = true; const double frames = (double)(gcm_flips() - marks_flips); std::vector<std::pair<std::array<u32, 5>, PassTime>> v(pass_times.begin(), pass_times.end()); std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second.ns > y.second.ns; });
    if (FILE* f = fopen(marks_file, "w")) { double all = 0; for (auto& [k, p] : v) all += p.ns; fprintf(f, "%.0f frames, %.3f ms a frame\n", frames, all / frames / 1e6); for (auto& [k, p] : v) if (!k[2] && k[0]) fprintf(f, "%7.3f ms  x%-6.2f  %s, line %u\n", p.ns / frames / 1e6, p.n / frames, names ? (*names)[k[0]] : "", k[0]); else fprintf(f, "%7.3f ms  x%-6.2f %7.1f draws  %s %08X depth %08X %ux%u, %u colour targets\n", p.ns / frames / 1e6, p.n / frames, p.draws / frames, k[2] ? "pass  " : "copies", k[0], k[1], k[2], k[3], k[4]); fclose(f); kz_log("gpu: pass times written to %s", marks_file); }
}
static void retire(Batch& b) {
    if (marks_on) marks_read(b);
    if (u64 t[2]; vkGetQueryPoolResults(vk.dev, b.times, 0, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) { u64 ns = (u64)((t[1] - t[0]) * (double)vk.props.limits.timestampPeriod); stat_gpu_ns += ns; timeline("gpu batch", (u32)(ns / 1000), (u32)b.id); }
    finished = b.id; ring_tail = b.ring_end; vring_tail = b.vring_end; auto d = std::move(b.done); b.done.clear(); for (auto& f : d) f();
}
void batch_wait(u64 id) {
    if (id >= cur->id) { if (id > cur->id) kz_fatal(nullptr, "waiting for a batch that does not exist"); batch_submit(); }
    while (finished < id) {
        Batch& b = batches[(finished + 1) % BATCHES];
        { std::unique_lock g(work_mutex); sent_cv.wait(g, [&] { return b.submitted.load(); }); }
        if (vkGetFenceStatus(vk.dev, b.fence) != VK_SUCCESS) {
            const u64 s = gcm_time_ns(); VkResult r = vkWaitForFences(vk.dev, 1, &b.fence, VK_TRUE, 10000000000ull);
            if (r != VK_SUCCESS) kz_fatal(nullptr, "vulkan: the GPU did not finish batch %llu (%d)", b.id, r);
            stat_waits++; stat_wait_us += (gcm_time_ns() - s) / 1000;
        }
        retire(b);
    }
}
void batch_poll() { while (finished + 1 < cur->id) { Batch& b = batches[(finished + 1) % BATCHES]; if (!b.submitted.load() || vkGetFenceStatus(vk.dev, b.fence) != VK_SUCCESS) return; retire(b); } }
// One batch more than it seems to need: a draw that is being put together may still carry the object into the next batch, if making room
// for its data submits the current one.
void release_later(std::function<void()> f) { cur->done.push_back([f = std::move(f)] { cur->done.push_back(f); }); }
void image_release(Image* i) { if (i) release_later([i] { image_destroy_now(i); }); }

static RingPtr take(Buffer& b, VkDeviceSize cap, u64& head, u64& tail, u32 size, u32 align, u32 phase) {
    u64 at = (head + align - 1) / align * align + phase; if (at % cap + size > cap) at = (at / cap + 1) * cap + phase;
    if (at + size - tail > cap) kz_fatal(nullptr, "gpu: upload ring overrun by %u bytes, ring_room() was not asked for enough", size);
    head = at + size; return { b.mem.map + at % cap, (u32)(at % cap) };
}
void ring_room(u64 bytes, u64 vertex_bytes) {
    if (bytes > RING_SIZE / 2 || vertex_bytes > VRING_SIZE / 2) kz_fatal(nullptr, "gpu: one operation needs %llu + %llu bytes of upload memory", bytes, vertex_bytes);
    auto fits = [](u64 head, u64 tail, u64 cap, u64 n) { u64 at = head % cap + n > cap ? (head / cap + 1) * cap : head; return at + n - tail <= cap; }; // counts the part lost by wrapping
    while (!fits(ring_head, ring_tail, RING_SIZE, bytes) || !fits(vring_head, vring_tail, VRING_SIZE, vertex_bytes)) batch_wait(finished + 1);
    // The sum fits without wrapping or after one wrap, but single pieces may still straddle the end: skip the tail now.
    if (ring_head % RING_SIZE + bytes > RING_SIZE) ring_head = (ring_head / RING_SIZE + 1) * RING_SIZE;
    if (vring_head % VRING_SIZE + vertex_bytes > VRING_SIZE) vring_head = (vring_head / VRING_SIZE + 1) * VRING_SIZE;
}
RingPtr ring_alloc(u32 size, u32 align) { return take(ring, RING_SIZE, ring_head, ring_tail, size, align, 0); }
RingPtr vring_alloc(u32 size, u32 phase) { RingPtr r = take(vstage, VRING_SIZE, vring_head, vring_tail, size, 4, phase); r.off += (u32)vmem_ring_base; return r; }

struct Use { VkPipelineStageFlags stage; VkAccessFlags read, write; };
static Use use_of(VkImageLayout l) {
    switch (l) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return { VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT };
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL: return { VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT };
    case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL: return { VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT }; // the lights: depth read by the shaders and the test, stencil written
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL: return { VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, 0 };
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return { VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0 };
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return { VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT };
    case VK_IMAGE_LAYOUT_GENERAL: return { VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT }; // written by a compute shader (post_hd.cpp)
    case VK_IMAGE_LAYOUT_UNDEFINED: return { VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, 0 };
    default: kz_fatal(nullptr, "image layout %d", l);
    }
}
static void barrier(VkCommandBuffer cb, VkImage i, VkImageAspectFlags a, VkImageLayout from, VkImageLayout to, VkImageLayout real_from, VkImageLayout real_to) { // real: what Vulkan is told (image_layout)
    Use f = use_of(from), t = use_of(to); VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER }; b.srcAccessMask = f.write; b.dstAccessMask = t.read | t.write; b.oldLayout = real_from; b.newLayout = real_to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = i; b.subresourceRange = { a, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
    vkCmdPipelineBarrier(cb, f.stage, t.stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}
void image_use(Image* i, VkImageLayout to, bool will_write) {
    i->last_batch = cur->id; bool attachment = to == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || to == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL || to == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL;
    if (i->layout == to && (attachment || !(i->written || will_write))) { i->written |= will_write; return; } // attachments: the render pass has its own dependencies
    VkImage h = i->i; VkImageAspectFlags a = i->aspect; VkImageLayout from = i->layout; const VkImageLayout rf = image_layout(i, from), rt = image_layout(i, to); cmd_fn([=](VkCommandBuffer cb) { barrier(cb, h, a, from, to, rf, rt); }); i->layout = to; i->written = will_write;
}
void pre_upload(Image* i, std::vector<VkBufferImageCopy> regions) {
    VkImage h = i->i; VkImageAspectFlags a = i->aspect; VkImageLayout to = a & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (i->last_batch == cur->id) kz_fatal(nullptr, "gpu: upload to an image that this batch already uses");
    cur->uploads.push_back({ h, a, i->layout, to, i->last_batch > finished, std::move(regions) });
    i->layout = to; i->written = false;
}

// ---- window and swapchain, owned by the recorder thread except for the message loop
static std::atomic<u32> win_size{ 0 }; static VkSurfaceKHR surface; static VkSwapchainKHR swap; static std::vector<VkImage> swap_images; static std::vector<VkSemaphore> sem_render; static VkSemaphore sem_acquire[BATCHES + 1]; static u32 swap_w, swap_h;
// The FPS counter is drawn over the picture in a pass of its own (counter.cpp): the swapchain's images are also attachments.
std::atomic<u32> present_height{ 0 }; static VkRenderPass over_rp; static std::vector<VkImageView> swap_views; static std::vector<VkFramebuffer> swap_fbs;
static std::atomic<int> window_mode{ 0 }; static std::atomic<bool> swap_again{ false }; static bool present_free; static bool exclusive_ok;
std::atomic<bool> kz_bug_key{ false };                           // F9: record this moment for diagnosis (rsx_main.cpp)
bool (*kz_window_close)() = nullptr;                             // asks the game to quit; false when it cannot be asked yet
bool (*kz_window_message)(void* window, unsigned message, u64 w, s64 l, s64* result) = nullptr; // keyboard and mouse (kbm.cpp); true: dealt with
#ifdef _WIN32
HWND window;
static bool fullscreen;
static int exclusive_told = -1;
static PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR surface_caps2;
static constexpr UINT WM_DISPLAY_MODE = WM_APP + 7, WM_PICTURE_SHAPE = WM_APP + 8;
static void set_fullscreen(HWND h, bool on);
static void apply_mode(HWND h, int m) { window_mode = m; set_fullscreen(h, m != 0); swap_again = true; kz_log("display: %s", m == 0 ? "a window" : m == 1 ? "borderless" : "fullscreen"); }
// A window takes the shape of the picture: its height stays, unless it would be wider than the screen.
static void window_shape(HWND h, int lines) {
    if (fullscreen || IsZoomed(h) || IsIconic(h)) return; MONITORINFO mi{ sizeof mi }; GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi); RECT c, r; GetClientRect(h, &c); GetWindowRect(h, &r); static int want, w0, h0; if (!lines) lines = want && c.right == w0 && c.bottom == h0 ? want : c.bottom; want = lines; // the height it had before a wide shape made it lower
    const float shape = picture_shape(); const int ex = (r.right - r.left) - c.right, ey = (r.bottom - r.top) - c.bottom, room = mi.rcWork.right - mi.rcWork.left - ex; int w = (int)(lines * shape + .5f); if (w > room) { w = room; lines = (int)(w / shape + .5f); }
    const int x = std::max((int)mi.rcWork.left, std::min((int)r.left, (int)mi.rcWork.right - w - ex)), y = std::max((int)mi.rcWork.top, std::min((int)r.top, (int)mi.rcWork.bottom - lines - ey)); SetWindowPos(h, nullptr, x, y, w + ex, lines + ey, SWP_NOZORDER | SWP_NOACTIVATE); GetClientRect(h, &c); w0 = c.right; h0 = c.bottom;
}
void picture_shape_post() { if (window) PostMessageW(window, WM_PICTURE_SHAPE, 0, 0); }
void display_mode_post() { if (window) PostMessageW(window, WM_DISPLAY_MODE, 0, 0); }
static void set_fullscreen(HWND h, bool on) { // a borderless window over the whole monitor
    static WINDOWPLACEMENT before{ sizeof before }; if (on == fullscreen) return; fullscreen = on;
    if (on) {
        MONITORINFO mi{ sizeof mi }; GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi); GetWindowPlacement(h, &before); SetWindowLongPtrW(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
    } else { SetWindowLongPtrW(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE); SetWindowPlacement(h, &before); SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED); }
}
static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if ((m == WM_KEYDOWN && w == VK_F11) || (m == WM_SYSKEYDOWN && w == VK_RETURN)) { if (!(l & 1 << 30)) { const int chosen = port_settings().display; apply_mode(h, fullscreen ? 0 : chosen ? chosen : 1); } return 0; }
    if (m == WM_DISPLAY_MODE) { apply_mode(h, port_settings().display); return 0; }
    if (m == WM_PICTURE_SHAPE) { window_shape(h, 0); return 0; }
    if (m == WM_KEYDOWN && w == VK_F9) { if (!(l & 1 << 30)) kz_bug_key = true; return 0; }
    if (m == WM_SYSCHAR && w == VK_RETURN) return 0;             // no beep for Alt+Enter
    if (s64 r = 0; kz_window_message && kz_window_message(h, m, w, l, &r)) return r;
    if (m == WM_SETCURSOR && LOWORD(l) == HTCLIENT && fullscreen) { SetCursor(nullptr); return TRUE; }
    if (m == WM_SIZE) { win_size = (u32)l; return 0; }
    if (m == WM_CLOSE) { // the game gets five seconds to shut down in order; a second attempt ends it at once
        static bool asked; kz_log("window closed"); if (!asked && kz_window_close && kz_window_close()) { asked = true; std::thread([] { Sleep(5000); kz_log("the game did not quit in time"); fflush(nullptr); TerminateProcess(GetCurrentProcess(), 0); }).detach(); return 0; } fflush(nullptr); TerminateProcess(GetCurrentProcess(), 0); }
    if (m == WM_ERASEBKGND) return 1;
    return DefWindowProcW(h, m, w, l);
}
static void window_main(std::atomic<bool>* up) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); SetThreadDescription(GetCurrentThread(), L"window and input"); // the mouse and the keyboard come through here: the game's busy threads must not hold them up
    WNDCLASSW c{}; c.lpfnWndProc = wnd_proc; c.hInstance = GetModuleHandleW(nullptr); c.lpszClassName = L"kz2"; c.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW); c.hIcon = LoadIconW(c.hInstance, MAKEINTRESOURCEW(1)); /* K2XPC's icon */
    if (!RegisterClassW(&c)) kz_log("window: RegisterClassW failed (%lu)", GetLastError());
    RECT r{ 0, 0, 1280, 720 }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    window = CreateWindowExW(0, L"kz2", L"Killzone 2", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, c.hInstance, nullptr); if (!window) kz_fatal(nullptr, "window: the game window cannot be made (CreateWindowExW, %lu)", GetLastError()); display_window(window); window_shape(window, 720);
    const char* e = getenv("KZ_FOCUS"); ShowWindow(window, e && *e == '1' ? SW_SHOW : SW_SHOWNOACTIVATE); apply_mode(window, port_settings().display); SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED); *up = true; up->notify_all();
    MSG m; while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
}
void set_window_title(const char* s) { if (window) SetWindowTextA(window, s); }
static void create_platform_surface() {
    VkWin32SurfaceCreateInfoKHR si{ VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR }; si.hinstance = GetModuleHandleW(nullptr); si.hwnd = window; VKC(vkCreateWin32SurfaceKHR(vk.inst, &si, nullptr, &surface));
}
#elif defined(__APPLE__)
static void* metal_layer = nullptr;
static void (*metal_set_title)(const char*) = nullptr;
void vk_set_metal_layer(void* layer, void (*set_title)(const char*)) { metal_layer = layer; metal_set_title = set_title; }
void vk_metal_layer_resized() { swap_again.store(true, std::memory_order_release); }
void picture_shape_post() {}
void display_mode_post() {}
void set_window_title(const char* s) { if (metal_set_title) metal_set_title(s); }
static void create_platform_surface() {
    if (!metal_layer) return;
    VkMetalSurfaceCreateInfoEXT si{ VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT }; si.pLayer = metal_layer; VKC(vkCreateMetalSurfaceEXT(vk.inst, &si, nullptr, &surface));
}
#endif
// The driver may lose the window's surface (VK_ERROR_SURFACE_LOST_KHR). Vulkan's answer: a new surface for the same window and a new
// swapchain; the frame is skipped. (A surface lost every time meant no window at all: its class was not registered, see window_main.)
static int surface_lost_in_a_row;
static void surface_again() {
    if (++surface_lost_in_a_row > 50) kz_fatal(nullptr, "vulkan: the window's surface was lost 50 times in a row; it cannot be shown");
    vkDeviceWaitIdle(vk.dev); if (swap) { vkDestroySwapchainKHR(vk.dev, swap, nullptr); swap = VK_NULL_HANDLE; swap_images.clear(); } swap_w = swap_h = 0;
    vkDestroySurfaceKHR(vk.inst, surface, nullptr); surface = VK_NULL_HANDLE;
    create_platform_surface();
    kz_log("vulkan: the window's surface was lost; made again (%d)", surface_lost_in_a_row);
}
static void swap_create() {
    vkDeviceWaitIdle(vk.dev); VkSurfaceCapabilitiesKHR c; VkResult cr = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.phys, surface, &c);
    if (cr == VK_ERROR_SURFACE_LOST_KHR) { surface_again(); cr = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.phys, surface, &c); }
    if (cr == VK_ERROR_SURFACE_LOST_KHR) { surface_again(); return; } // the next frame tries again (swap is none)
    VKC(cr); swap_w = c.currentExtent.width; swap_h = c.currentExtent.height;
    if (!swap_w || !swap_h) return; // minimised
    u32 n = 0; vkGetPhysicalDeviceSurfacePresentModesKHR(vk.phys, surface, &n, nullptr); std::vector<VkPresentModeKHR> pm(n); vkGetPhysicalDeviceSurfacePresentModesKHR(vk.phys, surface, &n, pm.data());
    VkSwapchainCreateInfoKHR ci{ VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR }; ci.surface = surface; ci.minImageCount = c.maxImageCount ? std::min(std::max(3u, c.minImageCount), c.maxImageCount) : std::max(3u, c.minImageCount); ci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM; ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = { swap_w, swap_h }; ci.imageArrayLayers = 1; ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; ci.preTransform = c.currentTransform; ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR; ci.clipped = VK_TRUE; ci.oldSwapchain = swap;
    // The engine paces itself on its own vertical blank, so the display must never hold the recorder back: newest image wins, without tearing. UNCAPPED shows each image at once
    // (it may tear): with MAILBOX NVIDIA's driver held a window to the monitor's refresh (144 of some 210 frames a second).
    auto has = [&](VkPresentModeKHR m) { return std::count(pm.begin(), pm.end(), m) != 0; };
    const char* vsync_env = getenv("KZ_VSYNC");
    present_free = vsync_env ? (*vsync_env == '0') : (port_settings().fps == -1);
    if (vsync_env && *vsync_env != '0')
        ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    else
        ci.presentMode = present_free && has(VK_PRESENT_MODE_IMMEDIATE_KHR) ? VK_PRESENT_MODE_IMMEDIATE_KHR : has(VK_PRESENT_MODE_MAILBOX_KHR) ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
    { static int told = -1; if (told != (int)ci.presentMode) { told = (int)ci.presentMode; kz_log("display: %s", told == 0 ? "each frame is shown at once (UNCAPPED)" : told == 1 ? "the newest frame is shown at each refresh" : "frames wait for the refresh"); } }
#ifdef _WIN32
    VkSurfaceFullScreenExclusiveInfoEXT fe{ VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT }; VkSurfaceFullScreenExclusiveWin32InfoEXT fw{ VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT };
    // The driver takes the monitor by itself while the window covers it and is in front (ALLOWED). Taking it explicitly (APPLICATION_CONTROLLED) was refused by NVIDIA's driver 621 with
    // VK_ERROR_INITIALIZATION_FAILED, also with the window at the monitor's size and in front.
    if (exclusive_ok && window_mode != 0) {
        fe.fullScreenExclusive = window_mode == 2 ? VK_FULL_SCREEN_EXCLUSIVE_ALLOWED_EXT : VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT; fw.hmonitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST); fe.pNext = &fw; ci.pNext = &fe;
        if (window_mode == 2 && exclusive_told != 2) { VkPhysicalDeviceSurfaceInfo2KHR si{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR }; si.surface = surface; si.pNext = &fe; VkSurfaceCapabilitiesFullScreenExclusiveEXT fc{ VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_FULL_SCREEN_EXCLUSIVE_EXT }; VkSurfaceCapabilities2KHR c2{ VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR }; c2.pNext = &fc;
            const VkFullScreenExclusiveEXT keep = fe.fullScreenExclusive; fe.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_APPLICATION_CONTROLLED_EXT; if (surface_caps2 && surface_caps2(vk.phys, &si, &c2) == VK_SUCCESS) { exclusive_told = 2; kz_log("display: fullscreen; the driver %s", fc.fullScreenExclusiveSupported ? "can take the monitor for the game alone" : "cannot take the monitor for the game alone: it is borderless"); } fe.fullScreenExclusive = keep; }
    }
#endif
    VkSwapchainKHR old = swap; const VkResult sr = vkCreateSwapchainKHR(vk.dev, &ci, nullptr, &swap);
    if (sr == VK_ERROR_SURFACE_LOST_KHR) { swap = old; surface_again(); return; } VKC(sr); if (old) vkDestroySwapchainKHR(vk.dev, old, nullptr);
    vkGetSwapchainImagesKHR(vk.dev, swap, &n, nullptr); swap_images.resize(n); vkGetSwapchainImagesKHR(vk.dev, swap, &n, swap_images.data());
    if (!over_rp) { // matches U_OVERLAY's render pass (COLOR_ATTACHMENT_OPTIMAL + both external dependencies)
        VkAttachmentDescription a{}; a.format = VK_FORMAT_B8G8R8A8_UNORM; a.samples = VK_SAMPLE_COUNT_1_BIT; a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE; a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; a.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; a.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkAttachmentReference r{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }; VkSubpassDescription sd{}; sd.colorAttachmentCount = 1; sd.pColorAttachments = &r;
        const VkPipelineStageFlags st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        const VkAccessFlags wr = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, rd = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        VkSubpassDependency d[2] = { { VK_SUBPASS_EXTERNAL, 0, st, st, wr, wr | rd, 0 }, { 0, VK_SUBPASS_EXTERNAL, st, st, wr, wr | rd, 0 } };
        VkRenderPassCreateInfo rc{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO }; rc.attachmentCount = 1; rc.pAttachments = &a; rc.subpassCount = 1; rc.pSubpasses = &sd; rc.dependencyCount = 2; rc.pDependencies = d; VKC(vkCreateRenderPass(vk.dev, &rc, nullptr, &over_rp));
    }
    for (auto f : swap_fbs) vkDestroyFramebuffer(vk.dev, f, nullptr); for (auto v : swap_views) vkDestroyImageView(vk.dev, v, nullptr); swap_fbs.clear(); swap_views.clear();
    for (VkImage im : swap_images) { VkImageViewCreateInfo vc{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO }; vc.image = im; vc.viewType = VK_IMAGE_VIEW_TYPE_2D; vc.format = VK_FORMAT_B8G8R8A8_UNORM; vc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }; VkImageView v; VKC(vkCreateImageView(vk.dev, &vc, nullptr, &v)); swap_views.push_back(v);
        VkFramebufferCreateInfo fc{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO }; fc.renderPass = over_rp; fc.attachmentCount = 1; fc.pAttachments = &v; fc.width = swap_w; fc.height = swap_h; fc.layers = 1; VkFramebuffer fb; VKC(vkCreateFramebuffer(vk.dev, &fc, nullptr, &fb)); swap_fbs.push_back(fb); }
    VkSemaphoreCreateInfo si{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO }; while (sem_render.size() < n) { VkSemaphore s; VKC(vkCreateSemaphore(vk.dev, &si, nullptr, &s)); sem_render.push_back(s); }
}

// ---- recorder
static void record_draws(VkCommandBuffer cb, Batch& b) {
    u32 pass_index = 0, draws_seen = 0, pass_draws = 0; auto mark = [&](u64 what) { if (b.marks.size() < MARKS - 2) { vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, b.times, 2 + (u32)b.marks.size()); b.marks.push_back(what); } }; if (marks_on) mark(0); // uploads and vertices
    VkPipeline pipe = VK_NULL_HANDLE; VkDescriptorSet tex = VK_NULL_HANDLE; u32 vs = ~0u, fs = ~0u; DrawState s; bool fresh = true; u32 ix_kind = 0, pass_w = 0, pass_h = 0; float vz0 = -1, vz1 = -1; bool in_pass = false;
    for (const Cmd& c : b.cmds) switch (c.type) {
    case Cmd::PASS: {
        const PassBegin& p = b.passes[c.index]; VkRenderPassBeginInfo bi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; bi.renderPass = p.rp; bi.framebuffer = p.fb; bi.renderArea = { { 0, 0 }, { p.w, p.h } };
        vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE); in_pass = true; pass_index = c.index; pass_draws = draws_seen; pass_w = p.w; pass_h = p.h; vz0 = -1; break; }
    case Cmd::END: vkCmdEndRenderPass(cb); in_pass = false; if (marks_on) mark(1ull << 63 | (u64)(draws_seen - pass_draws) << 16 | pass_index); break;
    case Cmd::FN: b.fns[c.index](cb); if (marks_on && !in_pass) mark(1ull << 62 | c.index); pipe = VK_NULL_HANDLE; tex = VK_NULL_HANDLE; vs = ~0u; fresh = true; vz0 = -1; break; // may have bound its own state
    case Cmd::QUERY: vkCmdBeginQuery(cb, b.queries, c.index, vk.feat.occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0); break;
    case Cmd::QUERY_END: vkCmdEndQuery(cb, b.queries, c.index); break;
    case Cmd::DRAW: {
        const DrawCmd& d = b.draws[c.index]; const DrawState& n = d.s; draws_seen++;
        VkPipeline p = d.pipe->ready.load(std::memory_order_acquire) ? d.pipe->p.load() : pipeline_wait(d.pipe);
        if (p != pipe) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p); pipe = p; }
        if (d.vs_off != vs || d.fs_off != fs) { u32 dyn[2] = { vs = d.vs_off, fs = d.fs_off }; vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, SET_STATE, 1, &state_set, 2, dyn); }
        if (d.tex && d.tex != tex) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, SET_TEX, 1, &(tex = d.tex), 0, nullptr);
        auto differs = [&](auto& x, auto& y) { return fresh || memcmp(&x, &y, sizeof x); };
        if (n.z_min != vz0 || n.z_max != vz1) { VkViewport v{ 0, 0, (float)pass_w, (float)pass_h, vz0 = n.z_min, vz1 = n.z_max }; vkCmdSetViewport(cb, 0, 1, &v); }
        if (differs(n.scissor, s.scissor)) vkCmdSetScissor(cb, 0, 1, &n.scissor);
        if (fresh || n.bias_const != s.bias_const || n.bias_slope != s.bias_slope) vkCmdSetDepthBias(cb, n.bias_const, 0, n.bias_slope);
        if (differs(n.blend, s.blend)) vkCmdSetBlendConstants(cb, n.blend);
        if (vk.feat.depthBounds && (fresh || n.bounds_min != s.bounds_min || n.bounds_max != s.bounds_max)) vkCmdSetDepthBounds(cb, n.bounds_min, n.bounds_max);
        if (fresh || n.line_width != s.line_width) vkCmdSetLineWidth(cb, vk.feat.wideLines ? n.line_width : 1.0f);
        static const VkStencilFaceFlagBits face[2] = { VK_STENCIL_FACE_FRONT_BIT, VK_STENCIL_FACE_BACK_BIT };
        for (int k = 0; k < 2; k++) {
            if (fresh || n.st_cmp_mask[k] != s.st_cmp_mask[k]) vkCmdSetStencilCompareMask(cb, face[k], n.st_cmp_mask[k]);
            if (fresh || n.st_write_mask[k] != s.st_write_mask[k]) vkCmdSetStencilWriteMask(cb, face[k], n.st_write_mask[k]);
            if (fresh || n.st_ref[k] != s.st_ref[k]) vkCmdSetStencilReference(cb, face[k], n.st_ref[k]);
            if (vk.eds && (fresh || n.st_fail[k] != s.st_fail[k] || n.st_zfail[k] != s.st_zfail[k] || n.st_pass[k] != s.st_pass[k] || n.st_func[k] != s.st_func[k]))
                vk.SetStencilOp(cb, face[k], (VkStencilOp)n.st_fail[k], (VkStencilOp)n.st_pass[k], (VkStencilOp)n.st_zfail[k], (VkCompareOp)n.st_func[k]);
        }
        if (vk.eds) {
            if (fresh || n.cull != s.cull) vk.SetCullMode(cb, n.cull);
            if (fresh || n.front != s.front) vk.SetFrontFace(cb, (VkFrontFace)n.front);
            if (fresh || n.topology != s.topology) vk.SetPrimitiveTopology(cb, (VkPrimitiveTopology)n.topology);
            if (fresh || n.depth_test != s.depth_test) vk.SetDepthTestEnable(cb, n.depth_test);
            if (fresh || n.depth_write != s.depth_write) vk.SetDepthWriteEnable(cb, n.depth_write);
            if (fresh || n.depth_func != s.depth_func) vk.SetDepthCompareOp(cb, (VkCompareOp)n.depth_func);
            if (vk.feat.depthBounds && (fresh || n.bounds_test != s.bounds_test)) vk.SetDepthBoundsTestEnable(cb, n.bounds_test);
            if (fresh || n.stencil_test != s.stencil_test) vk.SetStencilTestEnable(cb, n.stencil_test);
        }
        s = n; if (fresh) ix_kind = 0; fresh = false;
        if (!d.index) vkCmdDraw(cb, d.count, 1, d.first, 0);
        else { if (ix_kind != d.index) { vkCmdBindIndexBuffer(cb, ring.b, 0, d.index == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32); ix_kind = d.index; } vkCmdDrawIndexed(cb, d.count, 1, d.index_off / d.index, 0, 0); }
        break; }
    }
    if (in_pass) kz_fatal(nullptr, "gpu: batch ends inside a render pass");
}
static void record(Batch& b) {
    chores_run(b); chores_wait(b);
    VKC(vkResetCommandPool(vk.dev, b.pool, 0)); VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkCommandBuffer cb = b.pre_cb; VKC(vkBeginCommandBuffer(cb, &bi)); if (b.query_count) vkCmdResetQueryPool(cb, b.queries, 0, b.query_count); vkCmdResetQueryPool(cb, b.times, 0, marks_on ? MARKS : 2); b.marks.clear(); vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, b.times, 0);
    // Uploads run beside the pixels of earlier batches. Waiting for those at the start of every batch, 18 times a frame, left the GPU without work for a fifth of its time; what is
    // written here is not in use any more, except where marked.
    if (!b.uploads.empty()) {
        static std::vector<VkImageMemoryBarrier> in, out; in.clear(); out.clear(); bool waits = false;
        for (auto& u : b.uploads) {
            VkImageMemoryBarrier m{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER }; m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; m.image = u.i; m.subresourceRange = { u.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
            m.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; m.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; m.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; in.push_back(m); waits |= u.waits; // all of it is written
            m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; m.dstAccessMask = VK_ACCESS_SHADER_READ_BIT; m.oldLayout = m.newLayout; m.newLayout = u.to; out.push_back(m);
        }
        vkCmdPipelineBarrier(cb, waits ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, (u32)in.size(), in.data());
        for (auto& u : b.uploads) vkCmdCopyBufferToImage(cb, ring.b, u.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (u32)u.regions.size(), u.regions.data());
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 0, nullptr, 0, nullptr, (u32)out.size(), out.data());
    }
    if (!b.pre.empty() || b.vring_end != b.vring_begin) {
        VkMemoryBarrier m{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; m.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        if (b.pre_waits) vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
        for (auto& f : b.pre) f(cb);
        for (u64 at = b.vring_begin; at < b.vring_end;) { u64 o = at % VRING_SIZE, n = std::min(b.vring_end - at, VRING_SIZE - o); VkBufferCopy c{ o, vmem_ring_base + o, n }; vkCmdCopyBuffer(cb, vstage.b, vmem.b, 1, &c); at += n; }
        m.dstAccessMask = VK_ACCESS_SHADER_READ_BIT; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
    }
    VKC(vkEndCommandBuffer(cb)); cb = b.cb; VKC(vkBeginCommandBuffer(cb, &bi)); record_draws(cb, b);
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO }; VkCommandBuffer cbs[2] = { b.pre_cb, b.cb }; si.commandBufferCount = 2; si.pCommandBuffers = cbs; u32 image = ~0u; VkSemaphore acquire = VK_NULL_HANDLE; static u32 acquire_at;
    if (b.present.src && surface) {
        static u32 shown; u32 want = win_size;
        const bool want_free = [] { const char* e = getenv("KZ_VSYNC"); return e ? (*e == '0') : (port_settings().fps == -1); }();
        if (!swap || want != shown || swap_again.exchange(false) || present_free != want_free) { swap_create(); shown = want; }
        if (swap_w && swap_h) {
            acquire = sem_acquire[acquire_at++ % (BATCHES + 1)]; VkResult r = vkAcquireNextImageKHR(vk.dev, swap, 1000000000, acquire, VK_NULL_HANDLE, &image);
            if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT) { shown = ~0u; image = ~0u; } else if (r == VK_ERROR_SURFACE_LOST_KHR) { surface_again(); image = ~0u; } else if (r == VK_TIMEOUT || r == VK_NOT_READY) image = ~0u; else if (r < 0) VKC(r);
        }
    }
    if (image != ~0u) {
        VkImage t = swap_images[image]; VkImageMemoryBarrier m{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER }; m.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; m.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; m.image = t; m.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &m);
        VkClearColorValue black{}; vkCmdClearColorImage(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &m.subresourceRange); m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; m.oldLayout = m.newLayout; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &m);
        auto& r = b.present.rect; float k = std::min((float)swap_w / r.extent.width, (float)swap_h / r.extent.height); s32 w = (s32)(r.extent.width * k + .5f), h = (s32)(r.extent.height * k + .5f); if (r.extent.width * 9 != r.extent.height * 16 && w * 50 >= (s32)swap_w * 49 && h * 50 >= (s32)swap_h * 49) w = (s32)swap_w, h = (s32)swap_h; /* 21:9 is 2.37, 2.39 or 2.4: a bar of a few pixels helps nobody */ const s32 x = ((s32)swap_w - w) / 2, y = ((s32)swap_h - h) / 2; // keep the picture's shape
        VkImageBlit bl{}; bl.srcSubresource = bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; bl.srcOffsets[0] = { r.offset.x, r.offset.y, 0 }; bl.srcOffsets[1] = { (s32)(r.offset.x + r.extent.width), (s32)(r.offset.y + r.extent.height), 1 }; bl.dstOffsets[0] = { x, y, 0 }; bl.dstOffsets[1] = { std::min(x + w, (s32)swap_w), std::min(y + h, (s32)swap_h), 1 };
        vkCmdBlitImage(cb, b.present.src->i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR); present_height = (u32)h;
        if (const Image* o = b.present.overlay; o && image < swap_fbs.size() && o->w + 8 < (u32)w && o->h + 8 < (u32)h) { // the FPS counter, top right of the picture, one to one
            const s32 margin = std::max(4, h * 3 / 100), ox = x + w - margin - (s32)o->w, oy = y + margin; VkRenderPassBeginInfo bi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; bi.renderPass = over_rp; bi.framebuffer = swap_fbs[image]; bi.renderArea = { { 0, 0 }, { swap_w, swap_h } };
            m.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; m.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &m);
            vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE); VkViewport vp{ (float)ox, (float)oy, (float)o->w, (float)o->h, 0, 1 }; VkRect2D sc{ { ox, oy }, { o->w, o->h } }; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &sc);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, b.present.overlay_pipe); vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, SET_TEX, 1, &b.present.overlay_set, 0, nullptr);
            UtilPush push; push.color[0] = (float)ox; push.color[1] = (float)oy; vkCmdPushConstants(cb, pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push); vkCmdDraw(cb, 3, 1, 0, 0); vkCmdEndRenderPass(cb);
        } else { m.dstAccessMask = 0; m.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; m.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &m); }
    }
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, b.times, 1); VKC(vkEndCommandBuffer(cb)); static const VkPipelineStageFlags at = VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (image != ~0u) { si.waitSemaphoreCount = si.signalSemaphoreCount = 1; si.pWaitSemaphores = &acquire; si.pWaitDstStageMask = &at; si.pSignalSemaphores = &sem_render[image]; }
    VKC(vkResetFences(vk.dev, 1, &b.fence)); VKC(vkQueueSubmit(vk.queue, 1, &si, b.fence));
    if (static const bool log = getenv("KZ_PRESENT_LOG") != nullptr; log && image != ~0u) { kz_log("present %llu", (unsigned long long)gcm_time_ns()); } // pacing measurements
    if (image != ~0u) { VkPresentInfoKHR p{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR }; p.waitSemaphoreCount = 1; p.pWaitSemaphores = &sem_render[image]; p.swapchainCount = 1; p.pSwapchains = &swap; p.pImageIndices = &image; VkResult r = vkQueuePresentKHR(vk.queue, &p); if (static const bool lat = getenv("KZ_LATENCY") != nullptr; lat) { kz_log("lat present %llu", (unsigned long long)gcm_time_ns()); } /* KZ_LATENCY: when each frame went to the screen */ if (r == VK_ERROR_SURFACE_LOST_KHR) surface_again(); else if (r == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT) swap_again = true; else if (r < 0 && r != VK_ERROR_OUT_OF_DATE_KHR) VKC(r); else if (r >= 0) surface_lost_in_a_row = 0; }
}
static void recorder_main() {
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), L"gpu recorder");
#elif defined(__APPLE__)
    pthread_setname_np("gpu recorder");
#endif
    thread_critical();
    for (;;) {
        Batch* b; { std::unique_lock g(work_mutex); work_cv.wait(g, [] { return quit || !work.empty(); }); if (work.empty()) return; b = work.front(); work.pop_front(); }
        timeline("record", (u32)b->draws.size(), (u32)b->id); record(*b); timeline("submitted", (u32)b->passes.size(), (u32)b->id); { std::lock_guard g(work_mutex); b->submitted = true; } sent_cv.notify_all();
    }
}

// ---- start-up
static VKAPI_ATTR VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT s, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
    // With the checks of shader reads (VK_LAYER_SYNCVAL_SHADER_ACCESSES_HEURISTIC=1) the layer takes every draw to read the whole vertex buffer: copies into parts that no draw reads any more look like mistakes.
    if (strstr(d->pMessage, "WRITE_AFTER_READ") && strstr(d->pMessage, "vkCmdCopyBuffer (")) return VK_FALSE;
    if (s & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) vk_errors++;
    static std::atomic<u32> shown; if (shown++ < 40) kz_log("vulkan %s: %s", s & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "ERROR" : "warning", d->pMessage);
    return VK_FALSE;
}
void vk_init(const InitOptions& o) {
    std::vector<const char*> ext, layers; u32 n = 0;
#ifdef _WIN32
    bool caps2 = false; { u32 k = 0; vkEnumerateInstanceExtensionProperties(nullptr, &k, nullptr); std::vector<VkExtensionProperties> e(k); vkEnumerateInstanceExtensionProperties(nullptr, &k, e.data()); for (auto& x : e) caps2 |= !strcmp(x.extensionName, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME); }
    const bool want_surface = o.window;
    if (want_surface) { ext = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME }; if (caps2) ext.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME); std::atomic<bool> up{ false }; std::thread(window_main, &up).detach(); up.wait(false); }
#elif defined(__APPLE__)
    const bool want_surface = o.window && metal_layer != nullptr;
    if (want_surface) ext = { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME };
#endif
    if (o.validate) {
        vkEnumerateInstanceLayerProperties(&n, nullptr); std::vector<VkLayerProperties> l(n); vkEnumerateInstanceLayerProperties(&n, l.data()); bool have = false; for (auto& x : l) have |= !strcmp(x.layerName, "VK_LAYER_KHRONOS_validation");
        if (!have) kz_log("vulkan: validation layer is not installed; continuing without it");
        else { layers.push_back("VK_LAYER_KHRONOS_validation"); ext.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME); }
    }
    VkApplicationInfo ai{ VK_STRUCTURE_TYPE_APPLICATION_INFO }; ai.apiVersion = VK_API_VERSION_1_1; ai.pApplicationName = "kz2";
    VkInstanceCreateInfo ii{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO }; ii.pApplicationInfo = &ai; ii.enabledExtensionCount = (u32)ext.size(); ii.ppEnabledExtensionNames = ext.data(); ii.enabledLayerCount = (u32)layers.size(); ii.ppEnabledLayerNames = layers.data();
    VkValidationFeatureEnableEXT on[] = { VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT }; VkValidationFeaturesEXT vf{ VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT }; vf.enabledValidationFeatureCount = 1; vf.pEnabledValidationFeatures = on; if (!layers.empty()) ii.pNext = &vf;
    VKC(vkCreateInstance(&ii, nullptr, &vk.inst));
    if (!layers.empty()) {
        VkDebugUtilsMessengerCreateInfoEXT m{ VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT }; m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT; m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT; m.pfnUserCallback = on_message;
        VKC(((PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(vk.inst, "vkCreateDebugUtilsMessengerEXT"))(vk.inst, &m, nullptr, &messenger));
    }
    if (want_surface) create_platform_surface();

    vkEnumeratePhysicalDevices(vk.inst, &n, nullptr); std::vector<VkPhysicalDevice> pd(n); vkEnumeratePhysicalDevices(vk.inst, &n, pd.data()); int best = -1;
    for (auto p : pd) {
        VkPhysicalDeviceProperties q; vkGetPhysicalDeviceProperties(p, &q); if (q.apiVersion < VK_API_VERSION_1_1) continue;
        u32 m = 0; vkGetPhysicalDeviceQueueFamilyProperties(p, &m, nullptr); std::vector<VkQueueFamilyProperties> f(m); vkGetPhysicalDeviceQueueFamilyProperties(p, &m, f.data());
        for (u32 i = 0; i < m; i++) { VkBool32 can = VK_TRUE; if (surface) vkGetPhysicalDeviceSurfaceSupportKHR(p, i, surface, &can); int score = q.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1; if (can && f[i].queueFlags & VK_QUEUE_GRAPHICS_BIT && score > best) { best = score; vk.phys = p; vk.family = i; vk.props = q; } }
    }
    if (best < 0) kz_fatal(nullptr, "no graphics card with Vulkan 1.1 or later was found");
    vkGetPhysicalDeviceMemoryProperties(vk.phys, &vk.mem); VkPhysicalDeviceFeatures have; vkGetPhysicalDeviceFeatures(vk.phys, &have); auto& f = vk.feat; f = {};
    if (!have.textureCompressionBC || !have.independentBlend) kz_fatal(nullptr, "%s lacks BC textures or independent blending", vk.props.deviceName);
    if (vk.props.limits.maxStorageBufferRange < MIRROR_SIZE + VRING_SIZE) kz_fatal(nullptr, "%s: storage buffers are limited to %u bytes", vk.props.deviceName, vk.props.limits.maxStorageBufferRange);
    const char* ndb = getenv("KZ_NO_DEPTH_BOUNDS");
    f.textureCompressionBC = f.independentBlend = VK_TRUE; f.depthClamp = have.depthClamp; f.samplerAnisotropy = have.samplerAnisotropy; f.occlusionQueryPrecise = have.occlusionQueryPrecise; f.fillModeNonSolid = have.fillModeNonSolid; f.depthBounds = (ndb && *ndb == '1') ? VK_FALSE : have.depthBounds; f.sampleRateShading = have.sampleRateShading; f.logicOp = have.logicOp; f.wideLines = have.wideLines; f.largePoints = have.largePoints; f.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics; f.depthBiasClamp = VK_FALSE;
    std::vector<VkExtensionProperties> ep; vkEnumerateDeviceExtensionProperties(vk.phys, nullptr, &n, nullptr); ep.resize(n); vkEnumerateDeviceExtensionProperties(vk.phys, nullptr, &n, ep.data());
    auto has = [&](const char* s) { for (auto& e : ep) if (!strcmp(e.extensionName, s)) return true; return false; }; ext.clear(); if (want_surface) ext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (has("VK_KHR_portability_subset")) { ext.push_back("VK_KHR_portability_subset"); vk.triangle_fans = false; }
#ifdef _WIN32
    if (want_surface && caps2 && has(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME)) { ext.push_back(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME); exclusive_ok = true; }
#endif
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT ed{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT }; VkPhysicalDeviceFeatures2 f2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 }; const char* no = getenv("KZ_NO_EDS");
    if (has(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) && !(no && *no == '1')) { f2.pNext = &ed; vkGetPhysicalDeviceFeatures2(vk.phys, &f2); vk.eds = ed.extendedDynamicState; } if (vk.eds) ext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
    VkPhysicalDeviceConditionalRenderingFeaturesEXT cr{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT }; const char* nc = getenv("KZ_NO_CONDITIONAL");
    if (has(VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME) && !(nc && *nc == '1')) { f2.pNext = &cr; vkGetPhysicalDeviceFeatures2(vk.phys, &f2); vk.conditional = cr.conditionalRendering; cr.inheritedConditionalRendering = VK_FALSE; cr.pNext = nullptr; } if (vk.conditional) ext.push_back(VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME);
    const char* vl = getenv("KZ_VIEW_LISTS"); if ((vl ? *vl == '1' : vk.props.vendorID == 0x1002) && has(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME)) { vk.view_lists = true; ext.push_back(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME); } // AMD: see image_create
    const char* dg = getenv("KZ_DEPTH_GENERAL"); vk.depth_general = dg ? *dg == '1' : vk.props.vendorID == 0x1002; // AMD: see image_layout in vk.h
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(vk.phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp); const char* d32 = getenv("KZ_D32"); bool d24 = fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT && fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT && !(d32 && *d32 == '1'); vk.depth24 = d24 ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;

    float prio = 1; VkDeviceQueueCreateInfo qi{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO }; qi.queueFamilyIndex = vk.family; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO }; di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi; di.enabledExtensionCount = (u32)ext.size(); di.ppEnabledExtensionNames = ext.data(); di.pEnabledFeatures = &f; void* chain = nullptr; if (vk.eds) { ed.pNext = chain; chain = &ed; } if (vk.conditional) { cr.pNext = chain; chain = &cr; } di.pNext = chain;
    VKC(vkCreateDevice(vk.phys, &di, nullptr, &vk.dev)); vkGetDeviceQueue(vk.dev, vk.family, 0, &vk.queue);
#ifdef _WIN32
    if (exclusive_ok) surface_caps2 = (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)vkGetInstanceProcAddr(vk.inst, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
#endif
    if (vk.conditional) { vk.BeginConditional = (PFN_vkCmdBeginConditionalRenderingEXT)vkGetDeviceProcAddr(vk.dev, "vkCmdBeginConditionalRenderingEXT"); vk.EndConditional = (PFN_vkCmdEndConditionalRenderingEXT)vkGetDeviceProcAddr(vk.dev, "vkCmdEndConditionalRenderingEXT"); }
#define FN(x) vk.x = (PFN_vkCmd##x##EXT)vkGetDeviceProcAddr(vk.dev, "vkCmd" #x "EXT")
    if (vk.eds) { FN(SetCullMode); FN(SetFrontFace); FN(SetPrimitiveTopology); FN(SetDepthTestEnable); FN(SetDepthWriteEnable); FN(SetDepthCompareOp); FN(SetDepthBoundsTestEnable); FN(SetStencilTestEnable); FN(SetStencilOp); }
#undef FN
    // The number is packed in the maker's own way; the driver's text, where there is one, says what its installer calls it ("26.1.1 (AMD proprietary)")
    char number[48]; const u32 dv = vk.props.driverVersion; if (vk.props.vendorID == 0x10DE) snprintf(number, sizeof number, "%u.%u", dv >> 22, dv >> 14 & 255); else snprintf(number, sizeof number, "%u.%u.%u", dv >> 22, dv >> 12 & 1023, dv & 4095);
    VkPhysicalDeviceDriverProperties dp2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES }; if (vk.props.apiVersion >= VK_API_VERSION_1_2) { VkPhysicalDeviceProperties2 p2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 }; p2.pNext = &dp2; vkGetPhysicalDeviceProperties2(vk.phys, &p2); }
    kz_log("vulkan: %s, driver %s%s%s%s, API %u.%u, %s%s, %s%s%s%s", vk.props.deviceName, number, *dp2.driverInfo ? " (" : "", dp2.driverInfo, *dp2.driverInfo ? ")" : "", VK_API_VERSION_MAJOR(vk.props.apiVersion), VK_API_VERSION_MINOR(vk.props.apiVersion), vk.eds ? "dynamic state" : "no dynamic state", vk.conditional ? ", conditional rendering" : "", d24 ? "D24S8" : "D32S8", vk.view_lists ? ", view formats named" : "", vk.depth_general ? ", depth kept readable" : "", vk.feat.depthBounds ? "" : ", no depth bounds");

    for (auto& b : batches) {
        VkCommandPoolCreateInfo pi{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO }; pi.queueFamilyIndex = vk.family; pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT; VKC(vkCreateCommandPool(vk.dev, &pi, nullptr, &b.pool));
        VkCommandBuffer cb[2]; VkCommandBufferAllocateInfo ci{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO }; ci.commandPool = b.pool; ci.commandBufferCount = 2; VKC(vkAllocateCommandBuffers(vk.dev, &ci, cb)); b.pre_cb = cb[0]; b.cb = cb[1];
        VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; VKC(vkCreateFence(vk.dev, &fi, nullptr, &b.fence)); VkQueryPoolCreateInfo qp{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO }; qp.queryType = VK_QUERY_TYPE_OCCLUSION; qp.queryCount = QUERIES_PER_BATCH; VKC(vkCreateQueryPool(vk.dev, &qp, nullptr, &b.queries)); { VkQueryPoolCreateInfo tq{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO }; tq.queryType = VK_QUERY_TYPE_TIMESTAMP; tq.queryCount = marks_on ? MARKS : 2; VKC(vkCreateQueryPool(vk.dev, &tq, nullptr, &b.times)); }
    }
    VkSemaphoreCreateInfo si{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO }; for (auto& s : sem_acquire) VKC(vkCreateSemaphore(vk.dev, &si, nullptr, &s));
    vmem_ring_base = MIRROR_SIZE; ring = buffer_create(RING_SIZE + UBO_SLACK, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
    vstage = buffer_create(VRING_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true); vmem = buffer_create(MIRROR_SIZE + VRING_SIZE, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);

    auto layout = [](std::vector<VkDescriptorSetLayoutBinding> b) { VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; ci.bindingCount = (u32)b.size(); ci.pBindings = b.data(); VkDescriptorSetLayout l; VKC(vkCreateDescriptorSetLayout(vk.dev, &ci, nullptr, &l)); return l; };
    set_state = layout({ { B_VERTEX, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT }, { B_VS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT }, { B_FS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT } });
    std::vector<VkDescriptorSetLayoutBinding> t; for (u32 i = 0; i < 16; i++) t.push_back({ i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT }); set_tex = layout(t);
    set_capture = layout({ { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT } });
    VkDescriptorSetLayout sl[] = { set_state, set_tex, set_capture }; VkPushConstantRange pc{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64 }; VkPipelineLayoutCreateInfo pl{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }; pl.setLayoutCount = 3; pl.pSetLayouts = sl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pc; VKC(vkCreatePipelineLayout(vk.dev, &pl, nullptr, &pipe_layout));
    VkDescriptorPoolSize ps[] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 }, { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 } }; VkDescriptorPoolCreateInfo dp{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; dp.maxSets = 1; dp.poolSizeCount = 2; dp.pPoolSizes = ps; VkDescriptorPool pool; VKC(vkCreateDescriptorPool(vk.dev, &dp, nullptr, &pool));
    VkDescriptorSetAllocateInfo da{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO }; da.descriptorPool = pool; da.descriptorSetCount = 1; da.pSetLayouts = &set_state; VKC(vkAllocateDescriptorSets(vk.dev, &da, &state_set));
    VkDescriptorBufferInfo bi[3] = { { vmem.b, 0, MIRROR_SIZE + VRING_SIZE }, { ring.b, 0, 16384 }, { ring.b, 0, 16384 } }; VkWriteDescriptorSet w[3]; for (u32 i = 0; i < 3; i++) { w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }; w[i].dstSet = state_set; w[i].dstBinding = i; w[i].descriptorCount = 1; w[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[i].pBufferInfo = &bi[i]; } vkUpdateDescriptorSets(vk.dev, 3, w, 0, nullptr);
    quit = false; recorder = std::thread(recorder_main); batch_open();
}
void vk_shutdown() {
    batch_wait(cur->id); { std::lock_guard g(work_mutex); quit = true; } work_cv.notify_all(); recorder.join(); vkDeviceWaitIdle(vk.dev);
}
}
void display_mode_changed() { rsx::display_mode_post(); } void picture_shape_changed() { rsx::picture_shape_post(); }
