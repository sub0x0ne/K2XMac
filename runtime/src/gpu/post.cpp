// See post.h. A buffer on the GPU stands for the part of main memory that the effects work in; addresses keep their meaning there, so the
// graph needs no other bookkeeping than the engine's own. Pictures drawn by the RSX are copied in, the two results out into textures.
#include "post.h"
#include "memory.h"
#include "../rsx_backend.h"
#include "../runtime.h"
#include "../gcm.h"
#include "watch.h"
#include "state.h"
#include "post_hd.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <cstring>
#include <mutex>

namespace rsx {
#include "util_shaders.inc"
enum { FUZZY, HBLUR, VBLUR, MODULATE, ZERO, UPSAMPLE, MOTION, DOF, DOWNSAMPLE, CAPTURE, INTEGRATE, VIGNETTE, ILR, GRAIN, FAR_SOURCE, FAR_BLUR, OPS }; // the last two: steps of our own for depth of field at a scale above 2
std::atomic<bool> post_on_gpu{ false }; const bool post_check = [] { const char* e = getenv("KZ_POST_CHECK"); return e && *e == '1'; }();

// ---- the engine's job lists
static bool refuse(PostPlan& p, u32 node, const char* what, u32 v = 0) { char b[120]; snprintf(b, sizeof b, "node %08X: %s %X", node, what, v); p.why = b; return false; }
bool post_parse(PostPlan& plan, u32 node, int (*module)(u32 ea)) {
    const u32 jobs = ld32(g_mem + node + 28), list = ld32(g_mem + node + 32); if (!jobs || jobs > 256) return refuse(plan, node, "number of jobs", jobs);
    PostNode n; u32 in[3] = {}, rows[3] = {}, pitch[3] = {}, param = 0, user[8], first = ~0u, last = 0, bottom = 0; int prog = -1; u32 tile_in[3] = {};
    for (u32 j = 0; j < jobs; j++) {
        const u64 e = ld64(g_mem + list + j * 8); const u32 len = (u32)(e >> 48 & 0xFFF), ea = (u32)e; if (len < 48 || len > 0x200) return refuse(plan, node, "length of a job", len);
        u32 at[3] = {}, np = 0, code = 0, c = 0; for (; c + 8 <= len; c += 8) {
            const u32 hi = ld32(g_mem + ea + c), lo = ld32(g_mem + ea + c + 4), type = hi >> 9 & 7, set = hi >> 5 & 15; if (type == 5) break; if (type != 2 || !lo) continue;
            if (set == 0) code = lo; else if (set == 7) np = lo; else if (set == 2) at[0] = lo; else if (set == 3) at[1] = lo; else if (set == 6) at[2] = lo; else return refuse(plan, node, "buffer set", set); }
        const u32 u = ea + len - 32; u32 w[8]; for (int k = 0; k < 8; k++) w[k] = ld32(g_mem + u + k * 4);
        if (!j) { prog = module(code); memcpy(user, w, sizeof w); } else if (w[1] != user[1] || w[2] != user[2] || w[5] != user[5] || w[6] != user[6] || (w[0] ^ user[0]) & ~15u) return refuse(plan, node, "tiles that differ", w[0]);
        if (w[7] < first) { first = w[7]; param = np ? ld32(g_mem + np + 4) : 0; // lists again: {size, address}
            for (int k = 0; k < 3; k++) { in[k] = at[k] ? ld32(g_mem + at[k] + 4) : 0; rows[k] = at[k] ? ld32(g_mem + at[k]) & 0x7FFF : 0; pitch[k] = at[k] ? ld32(g_mem + at[k] + 12) - in[k] : 0; } tile_in[0] = at[0]; }
        last = std::max(last, w[7]); }
    auto bx = [&](u32 s) { return s >> 12 & 15; }; auto by = [&](u32 s) { return s >> 8 & 15; };
    const u32 out = user[5], bpp = out & 255, th = out >> 16 & 255, flags = user[0]; n.dst = first; n.ds = user[6]; if (!n.ds || (bpp != 4 && bpp != 8) || first & 3 || n.ds % bpp) return refuse(plan, node, "output", out);
    n.w = n.ds / bpp; n.h = (last - first) / n.ds + th; n.wide = bpp == 8; bottom = first + n.ds * n.h; (void)bottom; if ((out >> 24) * th * jobs != n.w * n.h) return refuse(plan, node, "tiles that do not fill the picture", jobs);
    const u32 s1 = user[1], in_bpp = s1 & 255; if (in[0]) { n.ss = pitch[0]; n.src = in[0] + by(s1) * n.ss + bx(s1) * in_bpp; if (!n.ss || n.ss % in_bpp || n.ss > 0x4000) return refuse(plan, node, "input", n.ss); n.sw = n.ss / in_bpp; n.sh = n.h; }
    auto params = [&](u32 words) { n.param = (s32)plan.params.size(); for (u32 k = 0; k < words; k++) plan.params.push_back(ld32(g_mem + param + k * 4)); };
    const u32 kind = flags & ~15u;
    switch (prog) {
    case 21: n.op = FUZZY; if (kind != 0x30 || !param || bpp != 4) return refuse(plan, node, "flags", flags); params(4); break;
    case 13: case 14: n.op = prog == 13 ? HBLUR : VBLUR; n.kind = flags >> 16; if ((kind & 0xFFFF) != 0x20 || n.kind > 2 || in_bpp != bpp || (n.kind && n.wide)) return refuse(plan, node, "flags", flags); break;
    case 11: n.op = MODULATE; if (kind != 0x30 || !param || in_bpp != bpp) return refuse(plan, node, "flags", flags); params(4); break;
    case 6: n.op = ZERO; if (kind) return refuse(plan, node, "flags", flags); break;
    case 9: n.op = UPSAMPLE; n.sh = n.h / 2; if ((kind & ~0x600u) != 0x20 || kind == 0x620 || in_bpp != bpp || n.sw != n.w / 2) return refuse(plan, node, "flags", flags); n.kind = flags >> 8; if (n.kind) { if (!in[2]) return refuse(plan, node, "second input"); n.src2 = in[2]; n.ss2 = pitch[2]; n.sh2 = n.h; } break;
    case 19: n.op = MOTION; if (kind != 0x60 || !in[1] || bpp != 4) return refuse(plan, node, "flags", flags); n.src2 = in[1]; n.ss2 = pitch[1]; n.sh2 = n.h; break;
    case 20: n.op = DOF; if (kind != 0x260 || !in[1] || !in[2] || bpp != 4) return refuse(plan, node, "flags", flags); n.fuzz = in[1] + by(user[2]) * pitch[1] + bx(user[2]) * 4; if (pitch[1] != n.ss) return refuse(plan, node, "row length", pitch[1]); n.src2 = in[2]; n.ss2 = pitch[2]; n.sh2 = n.h; break;
    case 8: n.op = DOWNSAMPLE; n.sh = n.h * 2; n.kind = s1 >> 24; if (kind != 0x20 || in_bpp != bpp || n.sw != n.w * 2) return refuse(plan, node, "flags", flags); break;
    case 15: n.op = CAPTURE; if (kind != 0x70 || !in[1] || !param || bpp != 8) return refuse(plan, node, "flags", flags); n.src2 = in[1]; n.ss2 = pitch[1]; n.sh2 = n.h; params(134); break;
    case 16: n.op = INTEGRATE; if (kind != 0x30 || !param || in_bpp != 8) return refuse(plan, node, "flags", flags); params(4); break;
    case 18: n.op = VIGNETTE; if (kind != 0x20) return refuse(plan, node, "flags", flags); break;
    case 17: n.op = ILR; if (kind != 0x20 || n.w > 256 || n.h > 256) return refuse(plan, node, "flags", flags); break;
    case 7: n.op = GRAIN; if (kind != 0x70 || !in[1] || !param) return refuse(plan, node, "flags", flags); n.src2 = in[1]; n.ss2 = pitch[1]; n.sh2 = n.h; params(128); break;
    default: return refuse(plan, node, "program", (u32)prog);
    }
    (void)rows; (void)tile_in; plan.nodes.push_back(n); return true;
}

// ---- on the GPU
static constexpr u32 AREA = 8u << 20, PARAMS = 64u << 10, LENS = 2048 * 4; // the buffer: a window of main memory, the parameters, the table of the lens reflections
// At a scale S (POST RESOLUTION) a picture has S times the columns and rows, so it takes S * S times the memory: every address, counted from the window's start, is multiplied by that.
// Pictures that did not touch each other still do not, and those that take the same memory one after the other still do.
static Buffer mirror; static u32 base, area = AREA, run_scale = 1; static VkDescriptorSetLayout set_layout; static VkPipelineLayout layout; static VkDescriptorPool pool; static VkDescriptorSet set; static VkPipeline pipes[OPS]; static u32 lens_w, lens_h; static VkShaderModule shader; static std::map<std::pair<u32, float>, std::array<VkPipeline, OPS>> scaled_pipes; // by scale and shape
struct Push { s32 src, ss, sw, sh, dst, ds, w, h, src2, ss2, kind, param, wide; };
static void make_pipes(VkPipeline* out, s32 scale, float shape = 1) {
    for (s32 k = 0; k < OPS; k++) { s32 v[3] = { k, scale }; memcpy(&v[2], &shape, 4); VkSpecializationMapEntry e[3] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 } }; VkSpecializationInfo si{ 3, e, 12, v }; VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO }; ci.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }; ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; ci.stage.module = shader; ci.stage.pName = "main"; ci.stage.pSpecializationInfo = &si; ci.layout = layout; VKC(vkCreateComputePipelines(vk.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &out[k])); }
}
static u32 far_room(u32 scale) { if (scale < 3) return 0; const u32 f = scale > 4 ? 3 : 2; return ((640 * scale + f - 1) / f) * ((360 * scale + f - 1) / f) * 12; }
static Buffer mirror_of(u32 size, u32 scale = 1) { return buffer_create(size + PARAMS + LENS + far_room(scale), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false); }
static void describe() { VkDescriptorBufferInfo bi{ mirror.b, 0, VK_WHOLE_SIZE }; VkWriteDescriptorSet w{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }; w.dstSet = set; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w.pBufferInfo = &bi; vkUpdateDescriptorSets(vk.dev, 1, &w, 0, nullptr); }
static void create() {
    mirror = mirror_of(area);
    VkDescriptorSetLayoutBinding b{ 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr }; VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; li.bindingCount = 1; li.pBindings = &b; VKC(vkCreateDescriptorSetLayout(vk.dev, &li, nullptr, &set_layout));
    VkPushConstantRange pc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push) }; VkPipelineLayoutCreateInfo pi{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }; pi.setLayoutCount = 1; pi.pSetLayouts = &set_layout; pi.pushConstantRangeCount = 1; pi.pPushConstantRanges = &pc; VKC(vkCreatePipelineLayout(vk.dev, &pi, nullptr, &layout));
    VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 }; VkDescriptorPoolCreateInfo po{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; po.maxSets = 1; po.poolSizeCount = 1; po.pPoolSizes = &ps; VKC(vkCreateDescriptorPool(vk.dev, &po, nullptr, &pool));
    VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO }; ai.descriptorPool = pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &set_layout; VKC(vkAllocateDescriptorSets(vk.dev, &ai, &set));
    describe();
    VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO }; mi.codeSize = sizeof post_comp; mi.pCode = post_comp; VKC(vkCreateShaderModule(vk.dev, &mi, nullptr, &shader)); make_pipes(pipes, 1);
}
// Where each reflection looks, as the SPU program works it out: single precision, every step rounded towards zero. That decides where a position falls exactly between two pixels.
static double cut(double v) { float f = (float)v; if (std::fabs((double)f) > std::fabs(v)) f = std::nextafterf(f, 0.f); return f; }
static std::vector<u32> lens_table(u32 w, u32 h) {
    static const u32 SCALE[8] = { 0xBE73CF3D, 0xBE8E38E3, 0xBEC4EC4F, 0xBF0E38E3, 0xBF36DB6D, 0xBF44EC4F, 0x40200000, 0x3FA00000 }; std::vector<u32> t(2048); const double d = cut(2.0 / h); double q = -1;
    auto put = [&](u32 k, u32 i, double v, u32 n, int shift) { const int half = (int)n / 2; t[k * 256 + i] |= (u32)(std::clamp((int)v, -half, half - 1) + half) << shift; };
    auto scale = [&](u32 k) { float s; memcpy(&s, &SCALE[k], 4); return (double)s; };
    for (u32 i = 0; i < w; i++) for (u32 k = 0; k < 8; k++) put(k, i, ((int)i - (int)w / 2 - 1e-4) * 2 * scale(k), w, 16); // the columns' sums always end a little low
    for (u32 i = 0; i < h; i++, q = cut(q + d)) for (u32 k = 0; k < 8; k++) put(k, i, cut(q * cut(h * scale(k))), h, 0);
    return t;
}
struct Range { u32 a, e; bool hits(u32 b, u32 n) const { return a < b + n && b < e; } };
static std::mutex lock; static PostPlan pending, done; static bool have_pending, have_done; static u64 serial;
std::atomic<u32> post_off{ 0 };
// The graph is the engine's; what is recognised here is how its effects hang together: motion blur and depth of field lay themselves over each other in one picture, the reflections are added to the bloom,
// and that sum is laid over both. A part that is off leaves the memory it would have written as if it had made nothing.
void post_switch(PostPlan& p, u32 off) {
    if (!off) return; u32 bloom = 0; std::vector<PostNode> out;
    for (PostNode n : p.nodes) {
        if (n.op == MOTION && off & FX_MOTION) { n.op = ZERO; n.src = n.src2 = 0; }                                  // nothing laid over the picture
        if (n.op == DOF && off & FX_DOF && n.dst == n.src2) continue;                                              // what motion blur made stays
        if (n.op == INTEGRATE) bloom = n.dst;
        if (n.op == UPSAMPLE && n.kind == 4 && !n.wide && bloom && n.dst == bloom && n.src2 == bloom) {              // the reflections come to the bloom
            if (off & FX_LENS && off & FX_BLOOM) { n.op = ZERO; n.src = n.src2 = 0; n.kind = 0; } else if (off & FX_LENS) continue; else if (off & FX_BLOOM) { n.kind = 0; n.src2 = 0; } }
        if (n.op == GRAIN) n.kind = (off & FX_GRAIN ? 1 : 0) | (off & FX_LENS ? 2 : 0);
        out.push_back(n); }
    p.nodes = std::move(out);
}
void post_submit(const PostPlan& p) { for (auto& n : p.nodes) surface_mark(n.dst, 4096); std::lock_guard g(lock); pending = p; if (!post_check) post_switch(pending, post_off); have_pending = true; post_on_gpu = true; }
void post_forget() { std::lock_guard g(lock); have_pending = have_done = false; if (post_on_gpu.exchange(false)) surface_epoch++; }

// Tests: a picture of the engine's size, scale times as large
bool post_test_smooth = false;
static void enlarge(u32 ea, u32 pitch, u32 h, u32 scale, u32* o) {
    const u32 row = pitch / 4; const bool soft = post_test_smooth && row == 640; auto g = [&](int x, int y) { return ld32(guest(ea) + std::clamp(y, 0, (int)h - 1) * pitch + std::clamp(x, 0, (int)row - 1) * 4); };
    for (u32 y = 0; y < h * scale; y++) for (u32 x = 0; x < row * scale; x++) { u32& v = o[y * row * scale + x]; if (!soft) { v = g(x / scale, y / scale); continue; }
        const float a = (x + .5f) / scale - .5f, b = (y + .5f) / scale - .5f; const int i = (int)std::floor(a), j = (int)std::floor(b); const u32 c[4] = { g(i, j), g(i + 1, j), g(i, j + 1), g(i + 1, j + 1) }; v = 0;
        for (u32 k = 0; k < 32; k += 8) { auto t = [&](u32 q) { return (float)(c[q] >> k & 255); }; v |= (u32)((t(0) * (1 - a + i) + t(1) * (a - i)) * (1 - b + j) + (t(2) * (1 - a + i) + t(3) * (a - i)) * (b - j) + .5f) << k; } }
}
bool post_hd_test(const PostPlan& p, u32 scale, float shape, std::vector<u8>& picture, std::vector<u8>& grain, u32& result, std::string& why, bool real) { // real: the depth as a float
    HdPlan hd; if (!hd_read(p, hd, why)) return false; result = hd.result; Image* in[3]{}; const u32 ea[3] = { hd.picture, hd.depth, hd.speed }; pass_end();
    for (u32 k = 0; k < 3; k++) if (ea[k]) { const u32 w = k ? 320 : 640, h = k ? 180 : 360, size = w * h * scale * scale * 4; guest_read(ea[k], w * h * 4); in[k] = image_create({ real && k == 1 ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_B8G8R8A8_UNORM, w * scale, h * scale, 1, 1, 1, 1, false, false, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT }); ring_room(size + 64, 0); RingPtr r = ring_alloc(size, 16); enlarge(ea[k], w * 4, h, scale, (u32*)r.p);
        image_use(in[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true); VkBufferImageCopy c{}; c.bufferOffset = r.off; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { w * scale, h * scale, 1 }; VkImage i = in[k]->i; cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyBufferToImage(cb, ring.b, i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c); }); }
    hd_run(hd, in[0], in[1], in[2], scale, shape); picture = image_read(hd_result(), 4); grain = image_read(hd_grain(), 4); for (auto* v : { &picture, &grain }) for (size_t k = 0; k < v->size(); k += 4) std::swap((*v)[k], (*v)[k + 2]); for (Image* i : in) if (i) image_release(i); return true;
}
// Above the console's size the effects run on images, if the graph is the one post_hd.cpp knows and its pictures are there. KZ_POST_HD=0: as before.
static HdPlan hd; static bool hd_on;
static Image* hd_drawn(u32 ea, u32 w, u32 h, bool depth = false) { // the shaders read colours in the order of the console's bytes, and depth in those bytes or as the float they are: which of the two the engine draws depends on the mission
    Image* i = ea ? surface_own_image(ea, w, h, post_scale) : nullptr; if (!i || i->fmt == VK_FORMAT_B8G8R8A8_UNORM || (depth && i->fmt == VK_FORMAT_R32_SFLOAT)) return i;
    static u32 n; if (++n <= 5) kz_log("post effects: not on images: %08X is drawn in format %d", ea, (int)i->fmt); return nullptr;
}
static bool run_on_images(const PostPlan& p) {
    static const char* const way = getenv("KZ_POST_HD"); const bool off = way && *way == '0'; hd_on = false; if (off || post_scale < 2 || post_check || rsx_capturing()) return false; std::string why;
    if (!hd_read(p, hd, why)) { static u32 n; if (++n <= 5) kz_log("post effects: not on images: %s", why.c_str()); return false; }
    Image* a = hd_drawn(hd.picture, 640, 360), * b = hd_drawn(hd.depth, 320, 180, true), * c = hd_drawn(hd.speed, 320, 180); if (!a || !b || (hd.speed && !c)) return false;
    hd_run(hd, a, b, c, post_scale, res_shape()); surface_epoch++; hd_on = true;
    if (static u32 frame; way && !strcmp(way, "check") && ++frame % 60 == 0) {
        const HdPlan was = hd; const u32 size = 640 * 360 * 4; const auto x = image_read(hd_result(), 4); post_run(p, false); if (run_scale != post_scale) return hd_on; const auto y = post_read_scaled(was.result, size, post_scale); u64 sum[2] = {}, far = 0; const size_t n = x.size() / 4;
        for (size_t k = 0; k < n; k++) for (u32 q = 0; q < 4; q++) { const s32 u = x[k * 4 + (q == 3 ? 3 : q)], v = y[k * 4 + (q == 3 ? 0 : q + 1)], e = std::abs(u - v); sum[q == 3] += e; far += e > 16; }
        kz_log("post check: on images, mean %.3f, alpha %.3f, %.4f%% more than 16 apart (motion blur %d, depth of field %d, bloom %d, reflections %d; depth in format %d)", sum[0] / 3. / n, (double)sum[1] / n, 100. * far / n / 4, was.motion, was.dof, was.bloom, was.lens, (int)b->fmt); }
    return true;
}

void post_run(const PostPlan& p, bool from_guest, float test_shape, u32 test_scale) {
    if (!mirror.b) create(); pass_end();
    u32 lo = ~0u, hi = 0; for (auto& n : p.nodes) { auto use = [&](u32 a, u32 s) { if (a) { lo = std::min(lo, a); hi = std::max(hi, a + s); } }; use(n.dst, n.ds * n.h); use(n.src, n.ss * n.sh); use(n.src2, n.ss2 * n.sh2); use(n.fuzz, n.ss * n.h); }
    // pictures that no step of this graph makes come from outside, at the scale of this run; if one of them is not there in that size (the first frame after a change) this frame is made at the console's
    const auto there = [&]() -> u32 { if (from_guest && test_scale > 1) return test_scale; if (post_scale < 2 || from_guest || post_check) return 1; std::vector<std::pair<u32, u32>> made; for (auto& n : p.nodes) { for (auto [ea, pitch, h] : { std::array<u32, 3>{ n.src, n.ss, n.sh }, { n.src2, n.ss2, n.sh2 }, { n.fuzz, n.ss, n.h } }) { if (!ea) continue; bool ours = false; for (auto& [a, e] : made) ours |= a < ea + pitch * h && ea < e; if (!ours && !surface_to_buffer(ea, pitch, h, VK_NULL_HANDLE, 0, post_scale, true)) return 1; } made.push_back({ n.dst, n.dst + n.ds * n.h }); } return post_scale; }; u32 scale = there();
    const u32 want = scale == 1 ? AREA : (hi - (lo & ~0xFFFFu) + 0xFFFFF & ~0xFFFFFu) * scale * scale;
    if (want > area) { release_later([b = mirror]() mutable { buffer_destroy(b); }); batch_wait(cur->id); area = want; mirror = mirror_of(area, scale); describe(); lens_w = 0; kz_log("post effects: %u times as large, %u MB", scale, area >> 20);
        scale = there(); } // the wait may have brought a copy to the guest to its end, and then the picture is the guest's again: at the start of a mission that was the end of the game
    const u32 k2 = scale * scale; run_scale = scale; VkPipeline* use_pipes = pipes; if (const float shape = test_shape ? test_shape : post_check || from_guest ? 1 : res_shape(); scale > 1 || shape != 1) { auto& a = scaled_pipes[{ scale, shape }]; if (!a[0]) make_pipes(a.data(), (s32)scale, shape); use_pipes = a.data(); } // ASPECT RATIO: blurs keep their shape
    if (hi - (lo & ~0xFFFFu) > AREA || p.params.size() * 4 > PARAMS) kz_fatal(nullptr, "post effects: they work in %08X to %08X", lo, hi); if (base != (lo & ~0xFFFFu)) { base = lo & ~0xFFFFu; kz_log("post effects: on the GPU, %zu steps in %08X to %08X", p.nodes.size(), lo, hi); }
    // pictures that no step of this graph makes come from outside
    std::vector<Range> made, got; auto need = [&](u32 ea, u32 pitch, u32 h) {
        if (!ea) return; const u32 size = pitch * h; for (auto& r : made) if (r.hits(ea, size)) return; for (auto& r : got) if (r.a <= ea && ea + size <= r.e) return; got.push_back({ ea, ea + size });
        if (!from_guest && surface_to_buffer(ea, pitch, h, mirror.b, (VkDeviceSize)(ea - base) * k2, scale)) return; if (scale > 1 && !from_guest) kz_fatal(nullptr, "post effects: %08X is gone", ea);
        if (scale > 1) { // tests: every pixel as a square of them
            const u32 big = size * k2; guest_read(ea, size); ring_room(big + 64, 0); RingPtr r = ring_alloc(big, 16); enlarge(ea, pitch, h, scale, (u32*)r.p);
            const VkDeviceSize from = r.off, to = (VkDeviceSize)(ea - base) * k2; cmd_fn([=](VkCommandBuffer cb) { VkBufferCopy c{ from, to, big }; vkCmdCopyBuffer(cb, ring.b, mirror.b, 1, &c); }); return; }
        guest_read(ea, size); ring_room(size + 64, 0); RingPtr r = ring_alloc(size, 16); const u32* g = (const u32*)guest(ea); u32* o = (u32*)r.p; for (u32 k = 0; k < size / 4; k++) o[k] = __builtin_bswap32(g[k]);
        const VkDeviceSize from = r.off, to = ea - base; cmd_fn([=](VkCommandBuffer cb) { VkBufferCopy c{ from, to, size }; vkCmdCopyBuffer(cb, ring.b, mirror.b, 1, &c); }); };
    for (auto& n : p.nodes) { need(n.src, n.ss, n.sh); need(n.src2, n.ss2, n.sh2); need(n.fuzz, n.ss, n.h); made.push_back({ n.dst, n.dst + n.ds * n.h }); }
    std::vector<u32> lens; for (auto& n : p.nodes) if (n.op == ILR && (lens_w != n.w || lens_h != n.h)) { lens = lens_table(lens_w = n.w, lens_h = n.h); }
    struct Step { Push c; u32 op; bool wait; }; std::vector<Step> steps; std::vector<Range> wrote, read; const s32 b = (s32)(base / 4);
    for (auto& n : p.nodes) {
        const s32 q = (s32)scale, qq = q * q; auto at = [&](u32 ea) { return ((s32)(ea / 4) - b) * qq; };
        Step s{}; s.op = n.op; s.c = { at(n.src), (s32)n.ss / 4 * q, (s32)n.sw * q, (s32)n.sh * q, at(n.dst), (s32)n.ds / 4 * q, (s32)n.w * q, (s32)n.h * q, at(n.src2), (s32)n.ss2 / 4 * q, (s32)n.kind, n.op == DOF ? at(n.fuzz) : n.op == ILR ? (s32)((area + PARAMS) / 4) : n.param >= 0 ? (s32)(area / 4) + n.param : 0, n.wide };
        if (n.op == DOF && scale > 2 && n.w == 640 && n.h == 360) { // large discs first, on a smaller picture behind everything else in the buffer
            const s32 f = scale > 4 ? 3 : 2, lw = (s.c.w + f - 1) / f, lh = (s.c.h + f - 1) / f, a = (s32)((area + PARAMS + LENS) / 4), z = a + lw * lh * 2; s.c.kind = z;
            Step x{}; x.op = FAR_SOURCE; x.wait = true; x.c = { s.c.src, s.c.ss, s.c.sw, s.c.sh, a, lw * 2, lw, lh, 0, 0, 0, s.c.param, 0 }; steps.push_back(x);
            x.op = FAR_BLUR; x.c = { a, lw * 2, lw, lh, z, lw, lw, lh, 0, s.c.ss, s.c.sh, s.c.param, 0 }; steps.push_back(x); wrote.assign(1, { n.dst, n.dst + 1 }); read.clear(); } // what follows waits
        else if (n.op == DOF && scale > 2) kz_fatal(nullptr, "post effects: depth of field of %ux%u", n.w, n.h);
        // Steps that do not touch each other's pictures run side by side.
        const u32 out = n.ds * n.h; auto clash = [&](std::vector<Range>& v, u32 a, u32 z) { if (!a) return false; for (auto& r : v) if (r.hits(a, z)) return true; return false; };
        s.wait = clash(wrote, n.src, n.ss * n.sh) || clash(wrote, n.src2, n.ss2 * n.sh2) || clash(wrote, n.fuzz, n.ss * n.h) || clash(wrote, n.dst, out) || clash(read, n.dst, out); if (s.wait) { wrote.clear(); read.clear(); }
        wrote.push_back({ n.dst, n.dst + out }); if (n.src) read.push_back({ n.src, n.src + n.ss * n.sh }); if (n.src2) read.push_back({ n.src2, n.src2 + n.ss2 * n.sh2 }); if (n.fuzz) read.push_back({ n.fuzz, n.fuzz + n.ss * n.h }); steps.push_back(s); }
    cmd_fn([steps = std::move(steps), params = p.params, lens = std::move(lens), use_pipes, area = area, buf = mirror.b](VkCommandBuffer cb) {
        auto barrier = [&](VkPipelineStageFlags a, VkAccessFlags x, VkPipelineStageFlags c, VkAccessFlags y) { VkMemoryBarrier m{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; m.srcAccessMask = x; m.dstAccessMask = y; vkCmdPipelineBarrier(cb, a, c, 0, 1, &m, 0, nullptr, 0, nullptr); };
        if (!params.empty()) vkCmdUpdateBuffer(cb, buf, area, params.size() * 4, params.data()); if (!lens.empty()) vkCmdUpdateBuffer(cb, buf, area + PARAMS, lens.size() * 4, lens.data());
        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT); vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr); u32 bound = ~0u;
        for (auto& s : steps) { if (s.wait) barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT); if (bound != s.op) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, use_pipes[bound = s.op]); vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof s.c, &s.c); vkCmdDispatch(cb, (s.c.w + 7) / 8, (s.c.h + 7) / 8, 1); }
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT); }, "post effects", 20000);
}
std::vector<u8> post_read(u32 ea, u32 size) { return post_read_scaled(ea, size, 1); } // as guest memory would have it
std::vector<u8> post_read_scaled(u32 ea, u32 size, u32 scale) { // what a run at that scale made
    const VkDeviceSize from = (VkDeviceSize)(ea - base) * scale * scale; size *= scale * scale; Buffer b = buffer_create(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true); cmd_fn([=](VkCommandBuffer cb) { VkBufferCopy c{ from, 0, size }; vkCmdCopyBuffer(cb, mirror.b, b.b, 1, &c); VkMemoryBarrier m{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; m.dstAccessMask = VK_ACCESS_HOST_READ_BIT; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, nullptr, 0, nullptr); });
    batch_wait(cur->id); std::vector<u8> r(size); for (u32 k = 0; k < size; k += 4) { u32 v; memcpy(&v, b.mem.map + k, 4); v = __builtin_bswap32(v); memcpy(&r[k], &v, 4); } buffer_destroy(b); return r;
}
Image* post_texture(const TexDesc& d, bool gamma) { if (!surface_near(d.ea)) return nullptr; /* post_submit marks its pictures */
    if (!post_on_gpu.load(std::memory_order_acquire)) return nullptr;
    { std::unique_lock g(lock); if (have_pending) { bool ours = false; for (auto& n : pending.nodes) ours |= n.dst == d.ea; if (ours) { std::swap(done, pending); have_pending = false; have_done = true; serial++; g.unlock(); if (!run_on_images(done)) post_run(done, false); } } if (!have_done) return nullptr; }
    const PostNode* n = nullptr; for (auto& x : done.nodes) if (x.dst == d.ea) n = &x; if (!n || n->wide || d.w != n->w || d.h != n->h || d.pitch != n->ds || !d.linear || d.levels != 1 || (d.fmt & 0x9F) != 0x85) return nullptr;
    if (hd_on) { Image* i = gamma ? nullptr : d.ea == hd.result && d.w == 640 ? hd_result() : d.ea == hd.grain && d.w == 160 ? hd_grain() : nullptr; if (i) { i->last_batch = cur->id; return i; } static u32 told; if (++told <= 5) kz_log("post effects: %08X %ux%u is read too, which the way on images does not make", d.ea, d.w, d.h); hd_on = false; post_run(done, false); }
    struct Out { u32 ea, w, h; Image* i; u64 serial, checked = 0; u32 scale = 1; }; static std::vector<Out> outs; Out* o = nullptr; for (auto& x : outs) if (x.ea == d.ea && x.w == d.w && x.h == d.h) o = &x;
    if (!o) { outs.push_back({ d.ea, d.w, d.h, image_create({ VK_FORMAT_B8G8R8A8_UNORM, d.w, d.h, 1, 1, 1, 1, false, true, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT }), 0 }); o = &outs.back(); }
    if (o->scale != run_scale) { image_release(o->i); o->scale = run_scale; o->serial = 0; texture_epoch++; o->i = image_create({ VK_FORMAT_B8G8R8A8_UNORM, d.w * run_scale, d.h * run_scale, 1, 1, 1, 1, false, true, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT }); }
    if (o->serial != serial) { o->serial = serial; pass_end(); image_use(o->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true); VkBufferImageCopy c{}; c.bufferOffset = (VkDeviceSize)(d.ea - base) * run_scale * run_scale; c.bufferRowLength = d.pitch / 4 * run_scale; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { d.w * run_scale, d.h * run_scale, 1 }; VkImage i = o->i->i; VkBuffer buf = mirror.b; cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyBufferToImage(cb, buf, i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c); }, "post results", 20001); image_use(o->i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false); surface_epoch++; }
    if (post_check && run_scale == 1 && o->checked != serial) { // guest memory holds what the SPUs made of the same frame
        o->checked = serial; const u32 size = d.pitch * d.h; const auto b = post_read(d.ea, size); static std::map<u32, std::array<u64, 5>> sums; auto& s = sums[d.ea]; const u8* g = guest(d.ea); u32 worst = 0, at = 0; u64 off = 0, far = 0;
        for (u32 k = 0; k < size; k++) { const u32 x = b[k] > g[k] ? b[k] - g[k] : g[k] - b[k]; off += x != 0; far += x > 1; if (x > worst) { worst = x; at = k; } }
        s[0]++; s[1] += size; s[2] += off; s[3] += far; s[4] = std::max<u64>(s[4], worst); if (far > size / 10000) { static u32 n; if (++n <= 20 || n % 100 == 0) kz_log("post check: %08X differs: %llu of %u values by more than 1, worst %u at x %u y %u channel %u (%u, SPU %u)", d.ea, far, size, worst, at % d.pitch / 4, at / d.pitch, at % 4, b[at], g[at]); }
        if (s[0] % 500 == 0) kz_log("post check: %08X: %llu frames, %.4f%% of the values off by one, %llu by more, worst %llu", d.ea, s[0], 100.0 * (s[2] - s[3]) / s[1], s[3], s[4]); }
    if (rsx_capturing() && run_scale == 1) { const u32 size = d.pitch * d.h; const auto b = post_read(d.ea, size); guest_write(d.ea, size); watch_write_begin(d.ea, size); memcpy(guest(d.ea), b.data(), size); return nullptr; } // a capture holds what memory would have held
    o->i->last_batch = cur->id; return o->i;
}
}
