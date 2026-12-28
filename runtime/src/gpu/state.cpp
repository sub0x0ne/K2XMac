// The front end: RSX registers, draws, clears, reports and flips. Runs on the command-queue thread and never waits for the GPU except
// where the engine asks for a result.
#include "state.h"
#if defined(__aarch64__)
#include <arm_neon.h>
static inline void cpu_pause() { asm volatile("yield"); }
static inline uint64_t gpu_ticks() { uint64_t t; asm volatile("mrs %0, cntvct_el0" : "=r"(t)); return t; }
#else
#include <immintrin.h>
static inline void cpu_pause() { _mm_pause(); }
static inline uint64_t gpu_ticks() { return __rdtsc(); }
#endif
#include "icons.h"
#include "post.h"
#include "counter.h"
#include "watch.h"
#include "../gcm.h"
#include "../rsx_backend.h"
#include "../runtime.h"
#include "../port_settings.h"
#include <algorithm>
#include <numeric>
#include <array>
#include <memory>
#include <bit>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <unordered_map>

namespace rsx {
FrameStats frame_stats;
static u32 reg[0x800]; static inline u32& R(u32 m) { return reg[m >> 2]; } static float F(u32 m) { return std::bit_cast<float>(reg[m >> 2]); }

// ---- what each method means to this renderer (the table itself is shared: gpu/methods.h)
static u8 kind[0x800]; static u32 expected[0x800]; static bool written[0x800]; static std::vector<u16> unexpected; // registers whose value is not implemented; fatal at the next draw
static const char* what_is(u32 m) { for (auto& n : TABLE) if (m >= n.from && m <= n.to) return n.what ? n.what : ""; return ""; }
bool backend_is_trigger(u32 m) { return m >= 0x2000 || kind[m >> 2] == TRIGGER; }
static void expect_check(u32 i) { auto it = std::find(unexpected.begin(), unexpected.end(), (u16)i); bool bad = reg[i] != expected[i]; if (bad && it == unexpected.end()) unexpected.push_back((u16)i); else if (!bad && it != unexpected.end()) unexpected.erase(it); }
static void set_defaults() { // what the console's library sets up before the engine's first command
    for (auto& n : TABLE) for (u32 m = n.from; m <= n.to; m += 4) { kind[m >> 2] = n.k; if (n.k == EXPECT) reg[m >> 2] = expected[m >> 2] = n.value; }
    static const u32 d[][2] = { { COLOR_MASK, 0x01010101 }, { ALPHA_FUNC, 0x207 }, { BLEND_SRC, 0x00010001 }, { BLEND_EQUATION, 0x80068006 }, { STENCIL_MASK, 0xFF }, { STENCIL_FUNC, 0x207 }, { STENCIL_FUNC_MASK, 0xFF }, { STENCIL_FAIL, 0x1E00 }, { STENCIL_ZFAIL, 0x1E00 }, { STENCIL_ZPASS, 0x1E00 },
        { 0x34C, 0xFF }, { 0x350, 0x207 }, { 0x358, 0xFF }, { 0x35C, 0x1E00 }, { 0x360, 0x1E00 }, { 0x364, 0x1E00 }, { LOGIC_OP, 0x1503 }, { BOUNDS_MAX, 0x3F800000 }, { CLIP_MAX, 0x3F800000 }, { LINE_WIDTH, 8 }, { SCISSOR_H, 0x10000000 }, { SCISSOR_V, 0x10000000 }, { VIEWPORT_H, 0x10000000 }, { VIEWPORT_V, 0x10000000 },
        { VIEWPORT_OFFSET, 0x45000000 }, { VIEWPORT_OFFSET + 4, 0x45000000 }, { VIEWPORT_OFFSET + 8, 0x3F000000 }, { VIEWPORT_SCALE, 0x45000000 }, { VIEWPORT_SCALE + 4, 0x45000000 }, { VIEWPORT_SCALE + 8, 0x3F000000 }, { DEPTH_FUNC, 0x201 }, { DEPTH_WRITE, 1 }, { POLY_MODE_FRONT, 0x1B02 }, { POLY_MODE_BACK, 0x1B02 }, { CULL_FACE, 0x405 }, { FRONT_FACE, 0x901 },
        { Z_CONTROL, 1 }, { AA_CONTROL, 0xFFFF0000 }, { POINT_SIZE, 0x3F800000 }, { RESTART_INDEX, 0xFFFFFFFF }, { DMA_REPORT, 0x66626660 } };
    for (auto& x : d) R(x[0]) = x[1];
}

// ---- memory
struct BadAddress { const char* what; u32 off; }; static bool drawing;      // a draw with data at an address that is not mapped is left out; anything else with such an address stops the game
u32 dma_ea(u32 dma, u32 off, const char* what) {
    if (dma == 0xFEED0000) return LOCAL_EA + off;
    if (dma == 0xFEED0001) { u32 e = gcm_io_to_ea(off); if (!e) { if (drawing) throw BadAddress{ what, off }; kz_fatal(nullptr, "gpu: %s at unmapped IO offset %08X", what, off); } return e; }
    kz_fatal(nullptr, "gpu: %s through unknown context %08X", what, dma);
}
void guest_write(u32 ea, u32 size) { if (watch_is_gpu_owned(ea, size)) surfaces_flush_pages(ea, size, "write"); watch_write_begin(ea, size); }

// Mirror of video memory for static vertices, page by page.
static constexpr u32 MIRROR_PAGES = 0x0F900000 >> 12; static u32 mirror_gen[MIRROR_PAGES]; static u64 mirror_used[MIRROR_PAGES]; static std::vector<VkBufferCopy> mirror_copies;
static bool mirror(u32 ea, u32 size) { // false: the range changes too often or is in use with older contents
    u32 a = (ea - LOCAL_EA) >> 12, e = (ea - LOCAL_EA + size + 4095) >> 12; if (ea < LOCAL_EA || e > MIRROR_PAGES) return false;
    if (!watch_arm(ea, size)) return false;
    for (u32 p = a; p < e; p++) if (mirror_gen[p] != watch_gen(ea + ((p - a) << 12)) + 1 && mirror_used[p] == cur->id) return false;
    for (u32 p = a; p < e; p++) {
        const u64 was = mirror_used[p]; mirror_used[p] = cur->id; u32 g = watch_gen(LOCAL_EA + (p << 12)) + 1; if (mirror_gen[p] == g) continue; if (was > batch_finished()) cur->pre_waits = true;
        RingPtr r = ring_alloc(4096, 16); memcpy(r.p, guest(LOCAL_EA + (p << 12)), 4096); mirror_gen[p] = g;
        if (!mirror_copies.empty() && mirror_copies.back().srcOffset + mirror_copies.back().size == r.off && mirror_copies.back().dstOffset + mirror_copies.back().size == (u64)p << 12) mirror_copies.back().size += 4096; else mirror_copies.push_back({ r.off, (u64)p << 12, 4096 });
    }
    return true;
}

// ---- render passes
struct Targets { Surface* color[4]{}; Surface* depth = nullptr; VkFormat fmt[4]{}; u32 w = 0, h = 0, samples = 1, ss = 1, pw = 0, ph = 0, own = 0; u32 up_x(u32 v) const { return own ? v * own : res_x.up(v * ss); } u32 up_y(u32 v) const { return own ? v * own : res_y.up(v * ss); } bool writes_depth = true, read_only = false; }; // slots follow the fragment outputs; pw x ph: size of the pass in pixels of the images
// ss = 2: a surface with four samples per pixel is drawn as a surface of twice the size with one sample. Its texels are the same, samples being
// neighbouring texels, and the engine switches between both views of one buffer for every few particles. Shading runs per sample, with the mip level of a pixel.
static Targets pass; static bool in_pass; static TargetKey pass_key; static u32 surfaces_at_pass; static int query = -1; static bool counting;
// Pixels counted since the last reset or the last report, whichever came later. before: the report that this count goes on from, when there was no reset.
// A report keeps its own tally and nothing is added to it afterwards.
struct Tally { std::shared_ptr<Tally> before; bool done() const { for (const Tally* t = this; t; t = t->before.get()) if (t->open) return false; return true; } u64 total() const { u64 n = 0; for (const Tally* t = this; t; t = t->before.get()) n += t->sum; return n; }
    u64 sum = 0; u32 open = 0; struct Query { VkQueryPool pool; u32 slot; u64 batch; }; std::vector<Query> queries; }; static std::vector<std::shared_ptr<Tally>> tally_slots; static std::vector<u32> tally_div; // what each query of the current batch adds to, divided by how many samples stand for one of the engine's
static std::shared_ptr<Tally> tally = std::make_shared<Tally>(); static bool drew_since_reset;
static void query_end() { if (query >= 0) { cur->cmds.push_back({ Cmd::QUERY_END, (u32)query }); query = -1; } }
static bool render_on = true; static s64 predicate = -1; static Buffer predicates; // conditional rendering: decided here, or by the GPU from a word in the predicate buffer
void pass_end() { if (!in_pass) return; query_end(); if (predicate >= 0) cmd_fn([](VkCommandBuffer cb) { vk.EndConditional(cb); }); cur->cmds.push_back({ Cmd::END, 0 }); in_pass = false; }

struct Release { u32 ea, value; std::shared_ptr<Tally> t; };           // t set: a report, otherwise a label
static std::deque<Release> releases; // reports and labels in the order the engine asked for them
static void store_word(u32 ea, u32 v) { std::atomic_ref<u32>(*(u32*)guest(ea)).store(__builtin_bswap32(v), std::memory_order_seq_cst); }
static std::atomic<u32> report_pending[4096];                        // per address: reports whose pixel count is still to come
void report_wait(u32 ea) { // the engine's main thread is about to read one
    auto& n = report_pending[ea >> 4 & 4095]; if (!n.load(std::memory_order_acquire)) return; const u64 t0 = gcm_time_ns(); bool told = false;
    while (n.load(std::memory_order_acquire)) { for (int i = 0; i < 32; i++) cpu_pause(); if (!told && gcm_time_ns() - t0 > 2000000000ull) { told = true; kz_log("gpu: the engine has waited 2 s for the pixel count at %08X", ea); } }
    timeline("report wait", ea, (u32)(gcm_time_ns() - t0));
}
static bool deliver() { // in order, as far as the results exist
    while (!releases.empty()) {
        Release& r = releases.front(); if (!r.t) { if (r.ea != RSX_USER_SIGNAL) timeline("late label", r.ea, r.value); if (r.ea == RSX_USER_SIGNAL) rsx_user_signal(r.value); else store_word(r.ea, r.value); releases.pop_front(); continue; }
        if (!r.t->done()) return false;
        if (!r.ea) { releases.pop_front(); continue; }                 // only a barrier for the labels behind it
        u8* p = guest(r.ea); st32(p + 8, (u32)std::min<u64>((u64)(r.t->total() * res_x.den / res_x.num * res_y.den / res_y.num), 0xFFFFFFFF)); st32(p + 12, 0); report_pending[r.ea >> 4 & 4095]--; releases.pop_front();
    }
    return true;
}
static void closing() { // the current batch is about to be submitted
    pass_end();
    if (!mirror_copies.empty()) { cur->pre.push_back([c = std::move(mirror_copies)](VkCommandBuffer cb) { vkCmdCopyBuffer(cb, ring.b, vmem.b, (u32)c.size(), c.data()); }); mirror_copies.clear(); }
    if (!tally_slots.empty()) {
        cur->done.push_back([b = cur, t = std::move(tally_slots), per = std::move(tally_div)] { std::vector<u64> v(t.size()); VKC(vkGetQueryPoolResults(vk.dev, b->queries, 0, (u32)t.size(), v.size() * 8, v.data(), 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)); for (size_t i = 0; i < t.size(); i++) { t[i]->sum += (v[i] + per[i] - 1) / per[i]; t[i]->open--; } deliver(); });
        tally_slots.clear(); tally_div.clear();
    }
    frame_stats.batches++;
}

struct SurfaceFormat { VkFormat fmt; u8 bpp; bool no_alpha; };
static SurfaceFormat surface_format(u32 c) {
    switch (c) {
    case 3: return { VK_FORMAT_R5G6B5_UNORM_PACK16, 2, true }; case 4: case 5: return { VK_FORMAT_B8G8R8A8_UNORM, 4, true }; case 8: return { VK_FORMAT_B8G8R8A8_UNORM, 4, false };
    case 11: return { VK_FORMAT_R16G16B16A16_SFLOAT, 8, false }; case 12: return { VK_FORMAT_R32G32B32A32_SFLOAT, 16, false }; case 13: return { VK_FORMAT_R32_SFLOAT, 4, false };
    case 14: case 15: return { VK_FORMAT_R8G8B8A8_UNORM, 4, true }; case 16: return { VK_FORMAT_R8G8B8A8_UNORM, 4, false };
    default: kz_fatal(nullptr, "gpu: colour surface format %u is not implemented (RT_FORMAT %08X)", c, R(RT_FORMAT));
    }
}
static Targets targets(u32 color_slots, bool depth) { // color_slots: outputs that really write
    Targets t; u32 f = R(RT_FORMAT), aa = f >> 12 & 15, type = f >> 8 & 15; t.w = R(RT_HORIZ) >> 16; t.h = R(RT_VERT) >> 16;
    if (R(RT_HORIZ) & 0xFFFF || R(RT_VERT) & 0xFFFF) kz_fatal(nullptr, "gpu: surface origin %08X %08X is not implemented", R(RT_HORIZ), R(RT_VERT));
    if (type != 1 && type != 2) kz_fatal(nullptr, "gpu: surface type %u (RT_FORMAT %08X)", type, f);
    u8 ax = aa == 0 ? 1 : 2, ay = aa >= 4 ? 2 : 1; if (aa != 0 && (aa < 3 || aa > 5)) kz_fatal(nullptr, "gpu: antialiasing mode %u (RT_FORMAT %08X)", aa, f); t.samples = ax * ay; bool swz = type == 2; if (swz) { t.w = 1u << (f >> 16 & 255); t.h = 1u << (f >> 24); }
    if (t.samples == 4 && !swz && (R(AA_CONTROL) >> 16 & 15) == 15 && !(R(AA_CONTROL) & 0x110)) { t.ss = 2; t.samples = ax = ay = 1; }
    if (post_scale > 1 && !aa && !swz && !depth && R(RT_ENABLE) == 1) if (const SurfaceFormat sf = surface_format(f & 31); sf.bpp == 4 && post_input(dma_ea(R(DMA_COLOR_A), R(OFFSET_A), "colour surface"), t.w, t.h, 4)) t.own = post_scale;
    t.pw = t.up_x(t.w); t.ph = t.up_y(t.h); const u32 sw = t.w * t.ss, sh = t.h * t.ss;
    static const u32 src[4][3] = { { DMA_COLOR_A, OFFSET_A, PITCH_A }, { DMA_COLOR_B, OFFSET_B, PITCH_B }, { DMA_COLOR_C, OFFSET_C, PITCH_C }, { DMA_COLOR_D, OFFSET_D, PITCH_D } };
    u32 en = R(RT_ENABLE); int n = en == 0 ? 0 : en == 1 || en == 2 ? 1 : en == 0x13 ? 2 : en == 0x17 ? 3 : en == 0x1F ? 4 : -1; if (n < 0) kz_fatal(nullptr, "gpu: colour target selection %X", en);
    for (int i = 0; i < n; i++) if (color_slots >> i & 1) {
        auto& s = src[en == 2 ? 1 : i]; SurfaceFormat sf = surface_format(f & 31); u32 ea = dma_ea(R(s[0]), R(s[1]), "colour surface"), pitch = swz ? sw * ax * sf.bpp : R(s[2]);
        if (pitch < sw * ax * sf.bpp) kz_fatal(nullptr, "gpu: colour surface %08X: pitch %u is too small for %u pixels", ea, pitch, t.w);
        t.color[i] = surface_get({ ea, pitch, sw, sh, ax, ay, sf.bpp, 0, swz, sf.fmt }); t.fmt[i] = sf.fmt;
    }
    if (depth) {
        u32 zf = f >> 5 & 7; if (zf != 1 && zf != 2) kz_fatal(nullptr, "gpu: depth surface format %u (RT_FORMAT %08X)", zf, f); u8 bpp = zf == 1 ? 2 : 4; u32 ea = dma_ea(R(DMA_ZETA), R(OFFSET_ZETA), "depth surface"), pitch = swz ? sw * ax * bpp : R(PITCH_ZETA);
        if (pitch < sw * ax * bpp) kz_fatal(nullptr, "gpu: depth surface %08X: pitch %u is too small for %u pixels", ea, pitch, t.w);
        t.depth = surface_get({ ea, pitch, sw, sh, ax, ay, bpp, (u8)zf, swz, zf == 1 ? VK_FORMAT_D16_UNORM : vk.depth24 });
    }
    return t;
}
static bool covered(const Targets& t) { // can the open pass be used for t?
    if (!in_pass || (t.depth && t.writes_depth && pass.read_only) || t.pw != pass.pw || t.ph != pass.ph || t.samples != pass.samples || (t.depth && t.depth != pass.depth)) return false;
    for (int i = 0; i < 4; i++) if (t.color[i] && (t.color[i] != pass.color[i] || t.fmt[i] != pass.fmt[i])) return false;
    return true;
}
static void pass_begin(const Targets& t) {
    if (covered(t) && surfaces_at_pass == surface_epoch) return;
    pass_end(); if (cur->draws.size() >= 1024) batch_submit(); // a natural place to give the GPU something to do
    VkImageView v[5]; u32 n = 0; pass = t; pass_key = {}; pass_key.samples = (u16)ms_of(t.samples); u32 w = t.pw, h = t.ph;
    for (int i = 0; i < 4; i++) if (Surface* s = t.color[i]) { image_use(s->native, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, true); v[n++] = image_view(s->native, VK_IMAGE_VIEW_TYPE_2D, t.fmt[i], VK_IMAGE_ASPECT_COLOR_BIT, SW_ID, 0, 1); pass_key.color[i] = (u16)t.fmt[i]; }
    if (Surface* s = t.depth) { // once shaders have read the depth, it stays readable until a draw changes it
        pass.read_only = !t.writes_depth && s->native->layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL;
        image_use(s->native, pass.read_only ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, true); v[n++] = image_view(s->native, VK_IMAGE_VIEW_TYPE_2D, s->native->fmt, s->native->aspect, SW_ID, 0, 1); pass_key.depth = (u16)(s->native->fmt | (pass.read_only ? DEPTH_READ_ONLY : 0) | (s->native->general ? DEPTH_GENERAL : 0)); }
    VkRenderPass rp = render_pass(pass_key); cur->cmds.push_back({ Cmd::PASS, (u32)cur->passes.size() }); cur->passes.push_back({ rp, framebuffer(rp, v, n, w, h), w, h, t.color[0] ? t.color[0]->ea : 0, t.depth ? t.depth->ea : 0, n - (t.depth ? 1u : 0u) }); in_pass = true; frame_stats.passes++;
    if (predicate >= 0) cmd_fn([at = (VkDeviceSize)predicate](VkCommandBuffer cb) { VkConditionalRenderingBeginInfoEXT b{ VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT }; b.buffer = predicates.b; b.offset = at; vk.BeginConditional(cb, &b); });
}
static u32 write_mask(int slot);
static void pass_drawn(const Targets& t, u32 colors, bool depth, const VkRect2D& area, bool stencil_only = false, u32 cleared = 0) { for (int i = 0; i < 4; i++) if (colors >> i & 1 && t.color[i]) surface_written(t.color[i], &area, false, cleared ? cleared : write_mask(i)); if (depth && t.depth) surface_written(t.depth, &area, stencil_only); surfaces_at_pass = surface_epoch; }
static void count_pixels() { // a query around the following draw
    drew_since_reset = true; if (!counting) { query_end(); return; } if (query >= 0) return;
    query = (int)cur->query_count++; tally->open++; tally->queries.push_back({ cur->queries, (u32)query, cur->id }); tally_slots.push_back(tally); tally_div.push_back(pass.samples == 2 ? ms_n / 2 : 1); cur->cmds.push_back({ Cmd::QUERY, (u32)query });
}

static u32 write_mask(int slot) { // VkColorComponentFlags of one fragment output
    if (!slot) { u32 m = R(COLOR_MASK); return (m >> 16 & 1) | (m >> 8 & 1) << 1 | (m & 1) << 2 | (m >> 24 & 1) << 3; }
    u32 m = R(COLOR_MASK_MRT) >> (slot * 4) & 15; return (m >> 1 & 1) | (m >> 2 & 1) << 1 | (m >> 3 & 1) << 2 | (m & 1) << 3;
}
static int target_count() { u32 e = R(RT_ENABLE); return e == 0 ? 0 : e < 3 ? 1 : e == 0x13 ? 2 : e == 0x17 ? 3 : 4; }
static void region(const Targets& t, bool viewport, VkRect2D& r) { // scissor in pixels of the scaled target
    u32 x0 = R(SCISSOR_H) & 0xFFFF, y0 = R(SCISSOR_V) & 0xFFFF, x1 = x0 + (R(SCISSOR_H) >> 16), y1 = y0 + (R(SCISSOR_V) >> 16); x1 = std::min(x1, t.w); y1 = std::min(y1, t.h);
    if (viewport) { u32 a = R(VIEWPORT_H) & 0xFFFF, b = R(VIEWPORT_V) & 0xFFFF; x0 = std::max(x0, a); y0 = std::max(y0, b); x1 = std::min(x1, a + (R(VIEWPORT_H) >> 16)); y1 = std::min(y1, b + (R(VIEWPORT_V) >> 16)); }
    if (x1 <= x0 || y1 <= y0) r = {}; else { x0 = t.up_x(x0); y0 = t.up_y(y0); r = { { (s32)x0, (s32)y0 }, { t.up_x(x1) - x0, t.up_y(y1) - y0 } }; }
}

// ---- clears
static u64 total_draws; // draws of the frames before this one
static bool aside_mind(bool clears);
static void clear(u32 mask) {
    aside_mind(true);
    if (!unexpected.empty()) kz_fatal(nullptr, "gpu: %s = %08X is not implemented (method %04X)", what_is(unexpected[0] * 4), reg[unexpected[0]], unexpected[0] * 4);
    frame_stats.clears++; if (!render_on || !(mask & 0xF3)) return;
    u32 cm = mask >> 4 & 15, slots = cm ? (1u << target_count()) - 1 : 0; bool z = mask & 1, st = mask & 2; u32 zf = R(RT_FORMAT) >> 5 & 7; if (zf == 1) st = false;
    Targets t = targets(slots, z || st); t.writes_depth = z; VkRect2D area; region(t, false, area); if (!area.extent.width) return;
    bool full = predicate < 0 && area.offset.x == 0 && area.offset.y == 0 && area.extent.width == t.pw && area.extent.height == t.ph;
    for (int i = 0; i < 4; i++) if (Surface* s = t.color[i]) { SurfaceFormat f = surface_format(R(RT_FORMAT) & 31); surface_prepare(s, full && (cm == 15 || (f.no_alpha && (cm & 7) == 7)) && s->w == t.w * t.ss && s->h == t.h * t.ss); }
    if (t.depth) surface_prepare(t.depth, full && z && (st || zf == 1) && t.depth->w == t.w * t.ss && t.depth->h == t.h * t.ss);
    if (static const bool logged = getenv("KZ_DRAW_LOG") != nullptr; logged) kz_log("clear after draw %llu: mask %02X, colour %08X %08X %08X %08X depth %08X, %ux%u, area %d,%d %ux%u, colour %08X", (unsigned long long)(total_draws + frame_stats.draws), mask, t.color[0] ? t.color[0]->ea : 0, t.color[1] ? t.color[1]->ea : 0, t.color[2] ? t.color[2]->ea : 0, t.color[3] ? t.color[3]->ea : 0, t.depth ? t.depth->ea : 0, t.w, t.h, area.offset.x, area.offset.y, area.extent.width, area.extent.height, R(CLEAR_COLOR));
    pass_begin(t); query_end(); u32 c = R(CLEAR_COLOR), d = R(CLEAR_DEPTH); float col[4] = { (c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f };
    u32 cf = R(RT_FORMAT) & 31; if (cm && cf == 3) { col[0] = (c >> 11 & 31) / 31.f; col[1] = (c >> 5 & 63) / 63.f; col[2] = (c & 31) / 31.f; } else if (cm && (cf == 14 || cf == 15 || cf == 16)) std::swap(col[0], col[2]); else if (cm && (cf == 11 || cf == 12 || cf == 13) && c) kz_fatal(nullptr, "gpu: clear of a floating-point surface with %08X", c);
    VkClearAttachment at[5]; u32 n = 0; if (cm == 15) for (u32 i = 0; i < 4; i++) if (t.color[i]) { at[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; at[n].colorAttachment = i; memcpy(at[n].clearValue.color.float32, col, 16); n++; }
    if (z || st) { at[n].aspectMask = (z ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (st ? VK_IMAGE_ASPECT_STENCIL_BIT : 0); at[n].clearValue.depthStencil = { zf == 1 ? (d & 0xFFFF) / 65535.f : (float)((d >> 8) / 16777215.0), d & 255 }; n++; }
    if (n) cmd_fn([at = std::vector<VkClearAttachment>(at, at + n), area](VkCommandBuffer cb) { VkClearRect r{ area, 0, 1 }; vkCmdClearAttachments(cb, (u32)at.size(), at.data(), 1, &r); });
    if (cm && cm != 15) { // some channels only: a draw with a write mask
        u32 masks = 0; for (int i = 0; i < 4; i++) if (t.color[i]) masks |= cm << (4 * i);
        VkPipeline p = util_pipeline(masks >> 4 ? U_SOLID4 : U_SOLID, pass_key, masks, false, 0); UtilPush push; memcpy(push.color, col, 16); u32 w = pass.pw, h = pass.ph;
        cmd_fn([=](VkCommandBuffer cb) { VkViewport vp{ 0, 0, (float)w, (float)h, 0, 1 }; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &area); vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p); vkCmdPushConstants(cb, pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push); vkCmdDraw(cb, 3, 1, 0, 0); });
    }
    pass_drawn(t, slots, z || st, area, !z, cm);
}

// ---- textures
struct Unit { u32 r[8]{}; u32 ss = 1, c3 = 0, epoch = 0, surf = 0; bool plain = false, hot = false, drawn = false; /* a picture that was drawn, not one from the disc */ Image* image = nullptr; TexBind bind{}; u8 kind = 0; float scale[4]{}; u32 images = 0, gen = 0, tick = 0, ea = 0, size = 0; u64 sum = 0; };
// Is what a unit remembers of an ordinary texture still right? Most of the time nothing has changed at all. Otherwise its own pages count, not those of others, and surfaces only where there ever was one.
// Memory that is written all the time (hot: the engine's light probes) is as it was until the engine sends commands again.
static bool still(Unit& u, u32 ep) {
    if (!u.plain || u.images != texture_epoch || u.image->gen != u.gen || (u.hot && u.tick != guest_tick) || rsx_capturing()) return false;
    if (u.surf != surface_epoch) { if (surface_near(u.ea)) return false; }
    if (u.epoch != ep) { bool hot; if (watch_sum(u.ea, u.size, false, hot) != u.sum || (hot && !u.hot)) return false; u.epoch = ep; }
    u.surf = surface_epoch; return true;
}
static Unit units[16]; static Image* dummy;
static void bind_texture(u32 n, const Targets& t, Surface* const* bound, u32 nb, u32 used) { // used: the components the program makes use of
    Unit& u = units[n]; const u32* r = &reg[(TEX + n * 0x20) >> 2]; u32 c3 = R(TEX_CONTROL3 + n * 4), ep = watch_epoch.load(std::memory_order_acquire);
    bool same = !memcmp(u.r, r, 32) && u.c3 == c3 && u.ss == t.ss; if (same && still(u, ep)) { u.image->last_batch = cur->id; return; }
    // Units are set up anew for almost every draw, but mostly to textures seen a moment ago. Only ordinary textures are remembered.
    static Unit memo[4096]; Unit& seen = memo[((r[0] >> 7) * 0x9E3779B1u ^ (r[1] + r[2] * 31 + r[5] * 17 + r[6] + c3) * 0x85EBCA77u) >> 20];
    if (seen.plain && seen.c3 == c3 && seen.ss == t.ss && !memcmp(seen.r, r, 32) && still(seen, ep)) { u = seen; u.scale[2] = 1.f / t.pw; u.scale[3] = 1.f / t.ph; u.image->last_batch = cur->id; return; }
    memcpy(u.r, r, 32); u.c3 = c3; u.ss = t.ss; u.plain = u.drawn = false; u32 addr = r[2], ctl = r[3], remap = r[4], filter = r[5], fmt = r[1] >> 8 & 0xFF; SamplerKey sk;
    if (!(ctl >> 31)) { // disabled unit: reads as opaque black
        static u32 k; if (++k <= 5) kz_log("gpu: a fragment program samples texture unit %u, which is disabled; it reads black", n);
        if (!dummy) { dummy = image_create({ VK_FORMAT_B8G8R8A8_UNORM, 1, 1, 1, 1, 1, 1, false, false, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT }); pass_end(); image_use(dummy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true); VkImage i = dummy->i; cmd_fn([i](VkCommandBuffer cb) { VkClearColorValue c{ { 0, 0, 0, 1 } }; VkImageSubresourceRange s{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }; vkCmdClearColorImage(cb, i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &s); }); image_use(dummy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false); }
        dummy->last_batch = cur->id; u.image = dummy; u.kind = TK_2D; u.bind = { image_view(dummy, VK_IMAGE_VIEW_TYPE_2D, dummy->fmt, VK_IMAGE_ASPECT_COLOR_BIT), sampler_get(sk), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, dummy->uid }; return;
    }
    const Format* f = format_of(fmt); if (!f) kz_fatal(nullptr, "gpu: texture unit %u: format %02X is not implemented (%08X)", n, fmt, r[1]);
    TexDesc d; u32 loc = r[1] & 3; if (loc != 1 && loc != 2) kz_fatal(nullptr, "gpu: texture unit %u: location %u (%08X)", n, loc, r[1]);
    d.ea = dma_ea(loc == 1 ? 0xFEED0000 : 0xFEED0001, r[0], "texture"); d.w = (u16)(r[6] >> 16); d.h = (u16)r[6]; d.fmt = fmt & 0x9F; d.linear = fmt >> 5 & 1; d.cube = r[1] >> 2 & 1; d.dim = r[1] >> 4 & 15; d.levels = (u8)(r[1] >> 16 & 15); d.d = 1; d.pitch = d.linear ? c3 & 0xFFFFF : 0;
    if (d.dim == 3) d.d = (u16)std::max(c3 >> 20, 1u); if (d.dim == 1) d.h = 1; if (!d.w || !d.h || d.dim < 1 || d.dim > 3) kz_fatal(nullptr, "gpu: texture unit %u: size %08X, format %08X", n, r[6], r[1]);
    u32 most = 32 - __builtin_clz(std::max({ d.w, d.h, d.d })); d.levels = (u8)std::clamp<u32>(d.levels, 1, most);
    if (!(r[1] >> 3 & 1)) kz_fatal(nullptr, "gpu: texture unit %u: border texels (%08X)", n, r[1]);
    if (remap >> 16) kz_fatal(nullptr, "gpu: texture unit %u: remap %08X", n, remap);
    if (ctl & 0xF) kz_fatal(nullptr, "gpu: texture unit %u: control %08X (alpha kill or unknown bits)", n, ctl);
    if (addr >> 12 & 15 || addr >> 24 & 15) kz_fatal(nullptr, "gpu: texture unit %u: signed or biased remapping (%08X)", n, addr);
    if (filter >> 28) kz_fatal(nullptr, "gpu: texture unit %u: signed texture (%08X)", n, filter);

    u32 mn = filter >> 16 & 7, mg = filter >> 24 & 7; bool conv = mn == 7 || mg == 4; u32 ct = filter >> 13 & 7; u.kind = d.cube ? TK_CUBE : d.dim == 3 ? TK_3D : f->depth ? TK_SHADOW : conv ? TK_QUINCUNX : TK_2D;
    if (conv && (ct != 1 || u.kind != TK_QUINCUNX)) kz_fatal(nullptr, "gpu: texture unit %u: convolution filter %08X", n, filter); if (d.cube && f->depth) kz_fatal(nullptr, "gpu: texture unit %u: depth cube map", n);
    if (fmt & 0x40) u.kind |= TK_UNNORM; u.scale[0] = 1.f / d.w; u.scale[1] = 1.f / d.h; u.scale[2] = 1.f / t.pw; u.scale[3] = 1.f / t.ph;
    sk.min = mn == 2 || mn == 4 || mn == 6; sk.mag = mg == 2; sk.mip = d.levels > 1 ? (mn == 3 || mn == 4 ? 1 : mn == 5 || mn == 6 ? 2 : 0) : 0; if (!conv && (!mn || mn > 6 || !mg || mg > 2)) kz_fatal(nullptr, "gpu: texture unit %u: filter %08X", n, filter);
    for (int k = 0; k < 3; k++) { u32 w = addr >> (8 * k) & 15; if (w == 5) w = 3; if (k == 2 && d.dim != 3) w = 3; if (w < 1 || w > 4) kz_fatal(nullptr, "gpu: texture unit %u: wrap mode %08X", n, addr); sk.wrap[k] = (u8)w; } if (d.dim == 1) sk.wrap[1] = 3; if (d.cube) sk.wrap[0] = sk.wrap[1] = sk.wrap[2] = 3;
    if (sk.wrap[0] == 4 || sk.wrap[1] == 4 || sk.wrap[2] == 4) { u32 b = r[7]; if (b == 0) sk.border = 0; else if (b == 0xFF000000) sk.border = 1; else if (b == 0xFFFFFFFF) sk.border = 2; else { sk.border = (b >> 8 & 255) > 127 ? 2 : b >> 24 > 127 ? 1 : 0; static u32 k; if (++k <= 5) kz_log("gpu: border colour %08X is replaced by the nearest of black, transparent black and white", b); } }
    sk.bias = (short)(((s32)(filter << 19) >> 19) + (t.ss > 1 && sk.mip ? 256 : 0)); sk.lod_max = (u16)(ctl >> 7 & 0xFFF); sk.lod_min = (u16)(ctl >> 19 & 0xFFF); static const u8 an[] = { 1, 2, 4, 6, 8, 10, 12, 16 }; sk.aniso = sk.min && sk.mag ? an[ctl >> 4 & 7] : 1;
    if (f->depth) { static const u8 cmp[] = { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_LESS, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_ALWAYS }; u32 c = addr >> 28; if (c > 7) kz_fatal(nullptr, "gpu: texture unit %u: comparison %08X", n, addr); sk.compare = 1 + cmp[c]; }

    // Gamma belongs to the channels the shader sees, after the remap, while an sRGB view decodes the stored red, green and blue. Where the two
    // differ (light probes are stored as R, G, B, A bytes and remapped) the texels are put in order when they are uploaded.
    u32 gamma = addr >> 20 & 15;
    if (gamma) {
        bool moved = false; for (u32 c = 0; c < 4; c++) if ((remap >> (8 + 2 * c) & 3) == 2) { u32 src = c ? (remap >> (2 * c) & 3) : (remap & 3), stored[4] = { f->a, f->r, f->g, f->b }; if (stored[src] <= SW_A) moved |= (c == 0) != (stored[src] == SW_A); }
        if (moved) { if (d.fmt != 0x85) kz_fatal(nullptr, "gpu: texture unit %u: gamma with remap %08X on format %02X", n, remap, fmt); d.order = (u8)remap; }
    }
    Surface* from = nullptr; Image* i = nullptr; 
    bool stencil = true; static const bool lazily = [] { const char* e = getenv("KZ_STENCIL_LAZY"); return !e || *e != '0'; }();
    if (lazily && d.fmt == 0x85) { stencil = false; for (u32 c = 0; c < 4; c++) if (used >> (c ? c - 1 : 3) & 1 && (remap >> (8 + 2 * c) & 3) == 2 && (c ? remap >> (2 * c) & 3 : remap & 3) == 3) stencil = true; } // c: alpha, red, green, blue; the stencil is where blue is
    const u32 channels = d.fmt == 0x85 && !d.order && (remap & 0xFFFF) == 0xAAE4 ? used : 15; // the order of the channels is kept
    static const bool ms_read = [] { const char* e = getenv("KZ_MS_READ"); return !e || *e != '0'; }();
    const bool finer = res_scaled() || t.ss > 1 || ms_n > 2; if (conv && ms_resolve) u.kind |= ms_resolve == 1 ? TK_BOX : TK_BOX | TK_SAMPLES;
    u8 direct = ms_read && finer && (u.kind & 7) == TK_2D && mn == 1 && mg == 1 && d.w >= t.w && !(d.w % t.w) && !(d.h % t.h) && !gamma ? 1 : 0; // a read of single samples (TK_SAMPLES below)
    if (direct && d.fmt == 0x85 && (remap & 0xFFFF) == 0xAA93 && !(t.depth && t.writes_depth && t.depth->ea == d.ea)) direct = 3; // the bytes of the depth, and the draw leaves the depth alone
    Image* made = post_texture(d, gamma != 0); if (made) i = made, direct = 0, u.ea = 0; else if (!surface_textures(d, bound, nb, i, from, stencil, channels, &direct)) { i = texture_get(d); u.ea = d.ea; u.size = tex_size(d); u.sum = watch_sum(d.ea, u.size, false, u.hot); u.plain = !rsx_capturing(); }
    if (from && finer && (u.kind & 7) == TK_2D && mn == 1 && mg == 1 && (d.w > t.w || direct)) { // samples read as texels
        if (from->samples() > 1 ? !(d.w % t.w) && !(d.h % t.h) : (d.w == 2 * t.w && d.h == t.h) || (t.ss > 1 && d.w == 2 * t.w && d.h == 2 * t.h)) u.kind |= TK_SAMPLES; else if (from->samples() > 1) { static u32 k; if (++k <= 5) kz_log("gpu: samples of surface %08X are read by a pass of %ux%u, which is not exact at a raised resolution", from->ea, t.w, t.h); } }
    u.drawn = from || !(u.plain || u.ea == d.ea);
    Image* caps = from ? nullptr : icon_sheet_image(d); if (caps) i = caps; // key caps for keyboard and mouse (icons.h)
    i->last_batch = cur->id; VkFormat vf = i->fmt; if (!f->depth && !caps && !(made && !made->mutable_fmt)) vf = f->vk; /* post_hd.cpp has its results in the order red, green, blue, alpha */
    if (from && d.order) kz_fatal(nullptr, "gpu: texture unit %u: surface %08X read with gamma and remap %08X", n, from->ea, remap);
    if (gamma) { if (gamma != 7 || f->srgb == VK_FORMAT_UNDEFINED) kz_fatal(nullptr, "gpu: texture unit %u: gamma %X on format %02X", n, gamma, fmt); vf = caps ? VK_FORMAT_B8G8R8A8_SRGB : f->srgb; }
    if (i->listed && vf != i->fmt && vf != i->twin) { if (!from) kz_fatal(nullptr, "gpu: texture unit %u: format %02X read from an image of format %d", n, fmt, (int)i->fmt); i = surface_alias(from, i, vf); } // AMD: image_create in vk.cpp
    u32 sel[4], from_ch[4] = { f->a, f->r, f->g, f->b }; for (int c = 0; c < 4; c++) { u32 how = remap >> (8 + 2 * c) & 3; sel[c] = how == 0 ? SW_0 : how == 1 ? SW_1 : from_ch[d.order ? c : remap >> (2 * c) & 3]; } // order A, R, G, B
    if (direct) u.kind |= from->zfmt ? TK_MSD : TK_MS;
    u.image = i; VkImageViewType vt = d.cube ? VK_IMAGE_VIEW_TYPE_CUBE : d.dim == 3 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    if (d.dim == 3 && i->d == 1) kz_fatal(nullptr, "gpu: texture unit %u: volume texture of depth 1", n);
    if (direct && from->zfmt) u.bind = { image_view(i, vt, i->fmt, VK_IMAGE_ASPECT_DEPTH_BIT, SW_ID, 0, 1), sampler_get(sk), image_layout(i, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL), i->uid };
    else u.bind = { image_view(i, vt, vf, f->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, f->depth ? SW_ID : sw(sel[1], sel[2], sel[3], sel[0])), sampler_get(sk), f->depth ? image_layout(i, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, i->uid };
    u.epoch = watch_epoch.load(std::memory_order_acquire); u.surf = surface_epoch; if (u.epoch != ep) u.plain = false; if (u.plain) { u.images = texture_epoch; u.gen = i->gen; u.tick = guest_tick; seen = u; }
}

// ---- vertices
struct Span { u32 first, count; };
static u32 prim; static std::vector<Span> batches_; static bool indexed_batches; static std::vector<u32> inline_words, inline_index; static std::vector<std::array<float, 64>> immediate;
static float attr_value[16][4]; static u32 vp_mem[512 * 4], vp_at, const_at; static float consts[512][4]; static u32 consts_dirty = 1; static bool vp_dirty = true; static VProg* vprog;
static struct AttrInit { AttrInit() { for (auto& a : attr_value) { a[0] = a[1] = a[2] = 0; a[3] = 1; } } } attr_init;
static u32 attr_bytes(u32 type, u32 size) { switch (type) { case VT_S1: case VT_SF: case VT_S32K: return size * 2; case VT_F: return size * 4; case VT_UB: case VT_UB256: return size; case VT_CMP: return 4; default: kz_fatal(nullptr, "gpu: vertex attribute type %u", type); } }

struct IndexOut { u32 off = 0, count = 0; u8 bytes = 0; u32 lo = 0, hi = 0; VkPrimitiveTopology topo{}; };
static std::vector<u32> scratch, lists;
static VkPrimitiveTopology native_topology(u32 p) { switch (p) { case 1: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST; case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST; case 4: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; case 7: case 10: return vk.triangle_fans ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN : VK_PRIMITIVE_TOPOLOGY_MAX_ENUM; default: return VK_PRIMITIVE_TOPOLOGY_MAX_ENUM; } }
// Turns one run of indices into list primitives.
static void to_lists(const u32* v, u32 n, std::vector<u32>& o) {
    auto tri = [&](u32 a, u32 b, u32 c) { o.push_back(a); o.push_back(b); o.push_back(c); };
    switch (prim) {
    case 1: o.insert(o.end(), v, v + n); break; case 2: o.insert(o.end(), v, v + n / 2 * 2); break;
    case 3: case 4: for (u32 i = 1; i < n; i++) { o.push_back(v[i - 1]); o.push_back(v[i]); } if (prim == 3 && n > 2) { o.push_back(v[n - 1]); o.push_back(v[0]); } break;
    case 5: o.insert(o.end(), v, v + n / 3 * 3); break; case 6: for (u32 i = 2; i < n; i++) if (i & 1) tri(v[i - 1], v[i - 2], v[i]); else tri(v[i - 2], v[i - 1], v[i]); break;
    case 7: case 10: for (u32 i = 2; i < n; i++) tri(v[0], v[i - 1], v[i]); break; case 8: for (u32 i = 0; i + 3 < n; i += 4) { tri(v[i], v[i + 1], v[i + 2]); tri(v[i], v[i + 2], v[i + 3]); } break;
    case 9: for (u32 i = 0; i + 3 < n; i += 2) { tri(v[i], v[i + 1], v[i + 3]); tri(v[i], v[i + 3], v[i + 2]); } break;
    default: kz_fatal(nullptr, "gpu: primitive type %u", prim);
    }
}
static VkPrimitiveTopology list_topology() { return prim == 1 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : prim <= 4 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; }

// Big-endian indices to host order; true when the restart index occurs. lo and hi take in the range of the values.
static bool read_indices(const u8* g, u32 n, bool wide, u32 stop, u32* d, u32& lo, u32& hi) {
    u32 i = 0; bool found = false;
#if defined(__aarch64__)
    uint32x4_t mn = vdupq_n_u32(~0u), mx = vdupq_n_u32(0), hit = vdupq_n_u32(0); const uint32x4_t st = vdupq_n_u32(stop);
    if (wide) {
        for (; i + 4 <= n; i += 4) { uint32x4_t v = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(g + i * 4))); hit = vorrq_u32(hit, vceqq_u32(v, st)); mn = vminq_u32(mn, v); mx = vmaxq_u32(mx, v); vst1q_u32(d + i, v); }
    } else {
        for (; i + 8 <= n; i += 8) {
            uint16x8_t raw = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(g + i * 2)));
            uint32x4_t v0 = vmovl_u16(vget_low_u16(raw)), v1 = vmovl_u16(vget_high_u16(raw));
            hit = vorrq_u32(hit, vorrq_u32(vceqq_u32(v0, st), vceqq_u32(v1, st)));
            mn = vminq_u32(mn, vminq_u32(v0, v1)); mx = vmaxq_u32(mx, vmaxq_u32(v0, v1));
            vst1q_u32(d + i, v0); vst1q_u32(d + i + 4, v1);
        }
    }
    lo = std::min(lo, vminvq_u32(mn)); hi = std::max(hi, vmaxvq_u32(mx)); found = vmaxvq_u32(hit) != 0;
#else
    __m256i mn = _mm256_set1_epi32(-1), mx = _mm256_setzero_si256(), hit = _mm256_setzero_si256(); const __m256i st = _mm256_set1_epi32((int)stop);
    if (wide) { const __m256i sw = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
        for (; i + 8 <= n; i += 8) { __m256i v = _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(g + i * 4)), sw); hit = _mm256_or_si256(hit, _mm256_cmpeq_epi32(v, st)); mn = _mm256_min_epu32(mn, v); mx = _mm256_max_epu32(mx, v); _mm256_storeu_si256((__m256i*)(d + i), v); } }
    else { const __m128i sw = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
        for (; i + 8 <= n; i += 8) { __m256i v = _mm256_cvtepu16_epi32(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(g + i * 2)), sw)); hit = _mm256_or_si256(hit, _mm256_cmpeq_epi32(v, st)); mn = _mm256_min_epu32(mn, v); mx = _mm256_max_epu32(mx, v); _mm256_storeu_si256((__m256i*)(d + i), v); } }
    alignas(32) u32 a[8], b[8]; _mm256_store_si256((__m256i*)a, mn); _mm256_store_si256((__m256i*)b, mx); found = !_mm256_testz_si256(hit, hit);
    for (int k = 0; k < 8; k++) { lo = std::min(lo, a[k]); hi = std::max(hi, b[k]); }
#endif
    for (; i < n; i++) { u32 v; if (wide) { memcpy(&v, g + i * 4, 4); v = __builtin_bswap32(v); } else { u16 h; memcpy(&h, g + i * 2, 2); v = __builtin_bswap16(h); } d[i] = v; found |= v == stop; lo = std::min(lo, v); hi = std::max(hi, v); }
    return found;
}
static bool gather(IndexOut& o) { // which vertices, in which order. Indices go to scratch or lists; false when there is nothing to draw
    if (!indexed_batches && inline_index.empty()) {
        u32 total = 0; for (auto& b : batches_) total += b.count; if (!total) return false; o.topo = native_topology(prim);
        if (batches_.size() == 1 && o.topo != VK_PRIMITIVE_TOPOLOGY_MAX_ENUM) { o.lo = batches_[0].first; o.hi = o.lo + total - 1; o.count = total; return true; }
        scratch.clear(); for (auto& b : batches_) for (u32 i = 0; i < b.count; i++) scratch.push_back(b.first + i);
    } else {
        scratch.clear(); bool restart = R(RESTART_ENABLE) & 1; u32 stop = R(RESTART_INDEX); bool wide = !(R(INDEX_FORMAT) >> 4 & 15); if ((R(INDEX_FORMAT) >> 4 & 15) > 1) kz_fatal(nullptr, "gpu: index format %08X", R(INDEX_FORMAT)); if (!wide) stop &= 0xFFFF;
        u32 base = R(VB_BASE_INDEX);
        if (!inline_index.empty()) scratch = inline_index;
        else { // the usual case in one pass: byte order, the restart index, and the range of the results
            bool found = false; u32 lo = ~0u, hi = 0; for (auto& b : batches_) {
                u32 sz = wide ? 4 : 2, ea = dma_ea(R(INDEX_FORMAT) & 15 ? 0xFEED0001 : 0xFEED0000, R(INDEX_OFFSET) + b.first * sz, "index buffer"); guest_read(ea, b.count * sz); size_t at = scratch.size(); scratch.resize(at + b.count);
                found |= read_indices(guest(ea), b.count, wide, stop, &scratch[at], lo, hi);
            }
            if (scratch.empty()) return false; o.topo = native_topology(prim);
            if (!(restart && found) && o.topo != VK_PRIMITIVE_TOPOLOGY_MAX_ENUM && (u64)hi + base <= 0xFFFFFFFFull) { // else as below
                if (base) for (u32& v : scratch) v += base; o.lo = lo + base; o.hi = hi + base; o.count = (u32)scratch.size(); o.bytes = o.hi - o.lo < 0xFFFF ? 2 : 4; return true;
            }
        }
        if (scratch.empty()) return false;
        if (restart && std::find(scratch.begin(), scratch.end(), stop) != scratch.end()) {
            lists.clear(); for (size_t a = 0; a <= scratch.size();) { size_t e = std::find(scratch.begin() + a, scratch.end(), stop) - scratch.begin(); to_lists(scratch.data() + a, (u32)(e - a), lists); a = e + 1; }
            scratch.swap(lists); o.topo = list_topology(); if (scratch.empty()) return false; if (base) for (u32& v : scratch) v += base; goto ranged;
        }
        if (base) for (u32& v : scratch) v += base; o.topo = native_topology(prim);
    }
    if (o.topo == VK_PRIMITIVE_TOPOLOGY_MAX_ENUM) { lists.clear(); to_lists(scratch.data(), (u32)scratch.size(), lists); scratch.swap(lists); o.topo = list_topology(); if (scratch.empty()) return false; }
ranged:
    u32 lo = ~0u, hi = 0; for (u32 v : scratch) { lo = std::min(lo, v); hi = std::max(hi, v); } o.lo = lo; o.hi = hi; o.count = (u32)scratch.size(); o.bytes = hi - lo < 0xFFFF ? 2 : 4; return true; // stored relative to lo
}

static FProg* fprog; static const u8* fprog_code; static u64 part[6], part_at; static void lap(int i) { u64 t = gpu_ticks(); part[i] += t - part_at; part_at = t; } // cycles of draw() by stage, printed with KZ_GPU_TRACE
// The dark corners: a picture of 256x256 laid over the whole frame right after the post effects, by the program that also draws the HUD's pictures. So it is known by what is in it, read once for each address.
static constexpr u64 VIGNETTE_PICTURE = 0x5271D600604EA0E0ull;
static bool is_vignette() {
    if (fprog->hash != 0x69609CDE244F8F75ull) return false; const u32* r = &reg[TEX >> 2]; if ((r[1] & 3) != 1 || r[6] != 0x01000100 || (r[1] >> 8 & 0x9F) != 0x88) return false;
    static std::unordered_map<u32, bool> seen; auto [it, fresh] = seen.emplace(r[0], false); if (fresh) { const u32 ea = LOCAL_EA + r[0]; guest_read(ea, 65536); const u64 h = hash_bytes(guest(ea), 65536); it->second = h == VIGNETTE_PICTURE; } return it->second;
}
// ---- ASPECT RATIO: what is drawn flat onto the finished picture
// With a picture that is not 16:9 everything the camera sees is drawn right (aspect.cpp), but the engine lays out the HUD, the menus and the films on a page of 1280x720, which would be
// pulled wide with the picture. They all go through a matrix in c[0..3] that no camera of the world has. Such a draw is put on a 16:9 page in the middle of the picture, unless
// it lies over the whole page and belongs to the picture itself: the post effects, a fade to black, the dark corners.
struct Flat { bool flat = false; float x0 = 9, y0 = 9, x1 = -9, y1 = -9; }; // where its vertices are on the page, -1..1
extern u64 stat_flips;
static Flat flat_draw(const Targets& t, const VpInfo& vi, const IndexOut& ix, const u8* v0, u32 stride) { // v0: the positions, three or more floats, from vertex 0 on
    Flat r; u32 have = 0; for (u16 c : vi.consts) if (c < 4) have |= 1u << c; if (have != 15 || t.w != 1280 || t.h != 720 || t.samples != 1) return r;
    const auto& m = consts; auto near_to = [](float a, float b) { return std::fabs(a - b) < b * 2e-4f; }; auto len = [&](int k) { return std::sqrt(m[0][k] * m[0][k] + m[1][k] * m[1][k] + m[2][k] * m[2][k]); };
    if (!m[0][3] && !m[1][3] && !m[2][3] && m[3][3] == 1) { if (t.depth || len(0) > .5f) return r; } // pixels to the page: the HUD, films, whole layers
    else if (!near_to(len(0), 1.545457f) || !near_to(len(1), 2.747477f) || !near_to(len(3), 1)) return r; // the pages of the menus stand in space, 989 units in front of a camera with 40 degrees from top to bottom, so that they can sway
    r.flat = true; if (!v0) return r;
    for (u32 i = ix.lo; i <= ix.hi && i - ix.lo < 4096; i++) { float p[3]; for (int k = 0; k < 3; k++) { u32 w; memcpy(&w, v0 + (size_t)i * stride + k * 4, 4); w = __builtin_bswap32(w); memcpy(&p[k], &w, 4); }
        float q[4]; for (int k = 0; k < 4; k++) q[k] = m[0][k] * p[0] + m[1][k] * p[1] + m[2][k] * p[2] + m[3][k]; if (!(q[3] > 0)) continue;
        const float x = q[0] / q[3], y = q[1] / q[3]; r.x0 = std::min(r.x0, x); r.x1 = std::max(r.x1, x); r.y0 = std::min(r.y0, y); r.y1 = std::max(r.y1, y); }
    return r;
}
static bool stencil_or_depth(const Targets& t) { return t.depth && t.writes_depth; }
static void black_sides(const Targets& t, float shape) { // what the page does not cover, or above and below it
    pass_begin(t); query_end(); VkClearAttachment at{}; at.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; at.clearValue.color.float32[3] = 1; VkClearRect r[2]{}; r[0].layerCount = r[1].layerCount = 1;
    if (shape > 1) { const u32 w = (u32)(t.pw * (1 - 1 / shape) / 2); r[0].rect = { { 0, 0 }, { w, t.ph } }; r[1].rect = { { (s32)(t.pw - w), 0 }, { w, t.ph } }; if (!w) return; }
    else { const u32 h = (u32)(t.ph * (1 - shape) / 2); r[0].rect = { { 0, 0 }, { t.pw, h } }; r[1].rect = { { 0, (s32)(t.ph - h) }, { t.pw, h } }; if (!h) return; }
    cmd_fn([=](VkCommandBuffer cb) { vkCmdClearAttachments(cb, 1, &at, 2, r); });
}
// total_draws is declared near the top
static void draw_now() {
    if (!unexpected.empty()) kz_fatal(nullptr, "gpu: %s = %08X is not implemented (method %04X)", what_is(unexpected[0] * 4), reg[unexpected[0]], unexpected[0] * 4);
    frame_stats.draws++; if (!render_on) return; static const bool eager = !getenv("KZ_LAZY"); if (eager && !releases.empty() && frame_stats.draws % 16 == 0) { batch_poll(); deliver(); } // jobs wait for these
    IndexOut ix; u32 imm = (u32)immediate.size(); bool use_inline = !inline_words.empty();
    if (imm || use_inline) { // vertices came with the commands: they are numbered from zero
        u32 stride = 0; if (use_inline) for (u32 n = 0; n < 16; n++) if (u32 f = R(VTXFMT + n * 4); f >> 4 & 15) stride += (attr_bytes(f & 15, f >> 4 & 15) + 3) & ~3u;
        u32 count = imm ? imm : stride ? (u32)inline_words.size() * 4 / stride : 0; if (!count) return; batches_.assign(1, { 0, count }); indexed_batches = false; inline_index.clear();
    }
    part_at = gpu_ticks(); if (!gather(ix)) return;
    lap(0);

    // programs
    try {
        if (vp_dirty) { u32 start = R(VP_START); if (start >= 512) kz_fatal(nullptr, "gpu: vertex program starts at %u", start);
            u32 n = start; while (n < 511 && !(vp_mem[n * 4 + 3] & 1)) n++; static std::unordered_map<u64, VProg*> known; VProg*& kn = known[hash_bytes(&vp_mem[start * 4], (n + 1 - start) * 16)]; if (kn) { vprog = kn; vp_dirty = false; } else { static u8 be[512 * 16]; for (u32 i = start * 4; i < 2048; i++) { u32 w = __builtin_bswap32(vp_mem[i]); memcpy(be + (i - start * 4) * 4, &w, 4); } vprog = kn = vprog_get(be, 512 - start); vp_dirty = false; } }
        u32 sp = R(SHADER_PROGRAM), loc = sp & 3; if (loc != 1 && loc != 2) kz_fatal(nullptr, "gpu: fragment program address %08X", sp); u32 ea = dma_ea(loc == 1 ? 0xFEED0000 : 0xFEED0001, sp & ~3u, "fragment program");
        if (watch_is_gpu_owned(ea, 4096)) if (const u32 n = surface_gap(ea, 4096); n == 4096 || watch_is_gpu_owned(ea, n)) surfaces_flush_pages(ea, n, "program"); fprog = fprog_get(ea, R(SHADER_CONTROL), &fprog_code);
    } catch (Unhandled& e) { kz_fatal(nullptr, "gpu: %s", e.what()); }
    if (!fprog) return;                                                  // memory that no longer holds a program (fprog_get)
    if (aside_mind(false)) return draw_now();
    if (post_off & FX_VIGNETTE && is_vignette()) return;
    if (post_off & FX_COLOR && fprog->hash == 0xFED13F696298E5ADull) return; // COLOR GRADING off: this draw replaces the finished picture by itself, graded by distance (a table of 64x64); without it the picture stays as lit
    const VpInfo& vi = vprog->info; const FpInfo& fi = fprog->info; u32 fp_ea = dma_ea((R(SHADER_PROGRAM) & 3) == 1 ? 0xFEED0000 : 0xFEED0001, R(SHADER_PROGRAM) & ~3u, "fragment program");

    lap(1);
    // targets
    PipeKey k; memset(&k, 0, sizeof k); k.vprog = vprog->id; k.fprog = fprog->id; u32 slots = 0; static const bool every = [] { const char* e = getenv("KZ_FP_EVERY_OUTPUT"); return !e || *e != '0'; }(); for (int i = 0; i < target_count(); i++) if (write_mask(i) && (every || fi.out_mask >> i & 1)) slots |= 1u << i; // RSX writes an enabled target's output register even when the program leaves it alone (docs/RENDERER.md)
    bool z_test = R(DEPTH_TEST) & 1, z_write = z_test && R(DEPTH_WRITE) & 1, st_test = R(STENCIL_TEST) & 1, bounds = R(BOUNDS_TEST) & 1; u32 zfmt = R(RT_FORMAT) >> 5 & 7; if (zfmt == 1) st_test = false;
    if (bounds && !vk.feat.depthBounds) {
        static bool warned = false;
        if (!warned) { warned = true; kz_log("gpu: depth bounds test is not supported by %s; skipping bounds culling", vk.props.deviceName); }
        bounds = false;
    }
    Targets t = targets(slots, z_test || st_test || bounds); t.writes_depth = z_write; DrawCmd dc{}; region(t, true, dc.s.scissor); if (!dc.s.scissor.extent.width) return;
    for (Surface* s : t.color) if (s) surface_prepare(s, false); if (t.depth) surface_prepare(t.depth, false);

    lap(2);
    // textures
    Surface* bound[5]; u32 nb = 0; for (Surface* s : t.color) if (s) bound[nb++] = s; if (t.depth) bound[nb++] = t.depth;
    static TexBind tb[16]; static float tex_scale[16][4]; u32 un = 0; for (u32 m = fi.tex_mask; m; m &= m - 1) { u32 n = __builtin_ctz(m); bind_texture(n, t, bound, nb, fi.tex_used[n]); k.tex[n] = units[n].kind; tb[n] = units[n].bind; if (units[n].kind & TK_SCALE) memcpy(tex_scale[un++], units[n].scale, 16); }

    lap(3);
    // upload memory for everything below
    struct Block { u32 s, e, stride, off; }; static Block bl[16]; u32 nbl = 0, at_block[16]; u32 start[16], div[16]; u64 vbytes = 256; u32 inl_stride = 0, inl_at[16]{};
    if (use_inline) for (u32 n = 0; n < 16; n++) if (u32 f = R(VTXFMT + n * 4); f >> 4 & 15) { inl_at[n] = inl_stride; inl_stride += (attr_bytes(f & 15, f >> 4 & 15) + 3) & ~3u; }
    for (u32 m = vi.in_mask; m; m &= m - 1) {
        u32 n = __builtin_ctz(m), f = R(VTXFMT + n * 4), size = f >> 4 & 15, type = f & 15; VertexAttrib a; at_block[n] = ~0u; div[n] = 0; start[n] = 0;
        if (!imm && size) {
            a.type = (u8)type; a.size = (u8)size; u32 bytes = attr_bytes(type, size), stride = use_inline ? inl_stride : f >> 8 & 255, fr = f >> 16;
            if (!use_inline) {
                if (fr > 1) { a.freq = R(FREQ_OPERATION) >> n & 1 ? 2 : 1; div[n] = fr; } u32 lo = ix.lo, hi = ix.hi; if (a.freq == 1) { lo /= fr; hi /= fr; } else if (a.freq == 2) { lo = 0; hi = std::min(hi, fr - 1); }
                u32 off = R(VTXBUF + n * 4); u32 base = dma_ea(off >> 31 ? 0xFEED0001 : 0xFEED0000, ((off & 0x7FFFFFFF) + R(VB_BASE_OFFSET) + lo * stride) & 0x7FFFFFFF, "vertex array") - lo * stride; /* only vertices that are used have to exist: the start may lie outside */ u32 s = base + lo * stride, e = base + hi * stride + bytes; start[n] = base; u32 b = 0;
                for (; b < nbl; b++) if (bl[b].stride == stride && stride && s < bl[b].s + stride && bl[b].s < s + stride) { bl[b].s = std::min(bl[b].s, s); bl[b].e = std::max(bl[b].e, e); break; }
                if (b == nbl) bl[nbl++] = { s, e, stride, 0 }; at_block[n] = b;
            }
            a.flags = ((use_inline ? 0 : start[n]) | stride) & 3 ? 0 : 1;
        }
        static_assert(sizeof a == 4); memcpy(k.attr[n], &a, 4);
    }
    for (u32 b = 0; b < nbl; b++) vbytes += bl[b].e - bl[b].s + 8192; vbytes += (u64)imm * 256 + inline_words.size() * 4 + 16 * 16;
    ring_room(vbytes + (u64)ix.count * 4 + 65536, vbytes);

    for (u32 b = 0; b < nbl; b++) { // after this, off is the place of address 0 of the block in vertex memory, modulo 2^32
        u32 s = bl[b].s, n = bl[b].e - bl[b].s; guest_read(s, n); if (mirror(s, n)) { bl[b].off = 0u - LOCAL_EA; continue; } RingPtr r = vring_alloc(n, s & 3); if (n < 192) memcpy(r.p, guest(s), n); else chore({ [](const Chore& c) { memcpy(c.dst, c.src, c.n); }, r.p, guest(s), n }); bl[b].off = r.off - s; }
    u32 imm_off = 0; if (imm) { RingPtr r = vring_alloc(imm * 256, 0); memcpy(r.p, immediate.data(), (size_t)imm * 256); imm_off = r.off; } else if (use_inline) { RingPtr r = vring_alloc((u32)inline_words.size() * 4, 0); memcpy(r.p, inline_words.data(), inline_words.size() * 4); imm_off = r.off; }

    // ASPECT RATIO (flat_draw above)
    float page_x = 1, page_y = 1; static const bool flat_log = getenv("KZ_FLAT_LOG") != nullptr;
    if (const float shape = res_shape(); (shape != 1 || flat_log) && !t.own && t.w == 1280 && t.h == 720) {
        const u32 f0 = R(VTXFMT); const bool known = !imm && !use_inline && (f0 & 15) == VT_F && (f0 >> 4 & 15) >= 3; const Flat f = flat_draw(t, vi, ix, known ? guest(start[0]) : nullptr, f0 >> 8 & 255);
        if (f.flat) {
            const bool wide = f.x0 <= -.93f && f.x1 >= .93f, high = f.y0 <= -.93f && f.y1 >= .93f, larger = f.x1 - f.x0 > 2.1f && f.y1 - f.y0 > 2.1f; /* the pages sway by a few hundredths */ bool drawn = false; for (u32 m = fi.tex_mask; m; m &= m - 1) drawn |= units[__builtin_ctz(m)].drawn;
            // What stays: whole layers, the post effects; fades and bars without a picture; what is larger than the page, the drifting backdrop of the menus and the grain over it. A picture as large as the page is a film: black beside it.
            const u32 size0 = fi.tex_mask ? units[__builtin_ctz(fi.tex_mask)].r[6] : 0; const bool film = wide && high && !larger && !drawn && size0 >> 16 >= 640 && (size0 & 65535) >= 360;
            const bool stays = drawn ? wide && high : larger || (wide && high && !film) || ((shape > 1 ? wide : high) && !fi.tex_mask);
            if (film && shape != 1 && !(R(BLEND_ENABLE) & 1) && !stencil_or_depth(t)) black_sides(t, shape);
            if (!stays) { if (shape > 1) page_x = 1 / shape; else page_y = shape; }
            if (flat_log) { static std::map<std::array<u64, 4>, u32> seen_kinds; const u64 cls = wide + high * 2 + drawn * 4; if (!seen_kinds[{ vprog->hash, fprog->hash, cls, cls && fi.tex_mask ? units[__builtin_ctz(fi.tex_mask)].r[0] : 0 }]++) { std::string tx; for (u32 m = fi.tex_mask; m; m &= m - 1) { const Unit& u = units[__builtin_ctz(m)]; char b[80]; snprintf(b, sizeof b, " %08X %ux%u fmt %02X%s", u.r[0], u.r[6] >> 16, u.r[6] & 65535, u.r[1] >> 8 & 255, u.drawn ? "*" : ""); tx += b; }
                kz_log("flat: flip %llu draw %llu %s %s to %08X, vp %016llX fp %016llX, %u vertices, x %.3f..%.3f y %.3f..%.3f, scissor %u,%u %ux%u, blend %X %X, tex%s", (unsigned long long)stat_flips, (unsigned long long)frame_stats.draws, stays ? "STAYS" : "moved", wide && high ? "WHOLE" : wide ? "WIDE" : high ? "HIGH" : "part", t.color[0] ? t.color[0]->ea : 0, vprog->hash, fprog->hash, ix.count, f.x0, f.x1, f.y0, f.y1, dc.s.scissor.offset.x, dc.s.scissor.offset.y, dc.s.scissor.extent.width, dc.s.scissor.extent.height, R(BLEND_ENABLE) & 1, R(0x314), tx.c_str()); } }
            VkRect2D& sc = dc.s.scissor; // the engine's own scissor moves with the page; none is the whole picture
            if (page_x != 1 && (sc.offset.x > 0 || sc.extent.width < t.pw)) { const float m = t.pw * .5f; const s32 a = (s32)std::floor(m + (sc.offset.x - m) * page_x), b = (s32)std::ceil(m + (sc.offset.x + (s32)sc.extent.width - m) * page_x); sc.offset.x = a; sc.extent.width = b - a; }
            if (page_y != 1 && (sc.offset.y > 0 || sc.extent.height < t.ph)) { const float m = t.ph * .5f; const s32 a = (s32)std::floor(m + (sc.offset.y - m) * page_y), b = (s32)std::ceil(m + (sc.offset.y + (s32)sc.extent.height - m) * page_y); sc.offset.y = a; sc.extent.height = b - a; }
        }
    }
    // vertex uniforms. Indices are stored relative to ix.lo, so ix.lo moves into the base addresses; divided streams need the true index.
    bool rebase = ix.bytes != 0; for (u32 m = vi.in_mask; m; m &= m - 1) if (div[__builtin_ctz(m)]) rebase = false;
    u32 vec4s = vs_block_vec4s(vi); RingPtr vu = ring_alloc(vec4s * 16, (u32)vk.props.limits.minUniformBufferOffsetAlignment); struct { float m[8]; } head; u32* out = (u32*)(vu.p + 32); u32 sx = t.w, sy = t.h;
    float zs = F(VIEWPORT_SCALE + 8), zo = F(VIEWPORT_OFFSET + 8); head = { { 2 * F(VIEWPORT_SCALE) / sx * page_x, 2 * F(VIEWPORT_SCALE + 4) / sy * page_y, .5f, F(POINT_SIZE), (2 * F(VIEWPORT_OFFSET) / sx - 1) * page_x, (2 * F(VIEWPORT_OFFSET + 4) / sy - 1) * page_y, .5f, res_factor() * t.ss } }; memcpy(vu.p, &head, 32);
    if (t.depth && t.depth->native->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT && R(POLY_OFFSET_FILL) & 1 && zs != 0) { float b = .5f + F(POLY_OFFSET_UNITS) / 16777216.f / (2 * zs); memcpy(vu.p + 24, &b, 4); } // a constant offset in steps of 2^-24, which a float format's own bias cannot express
    for (u32 m = vi.in_mask; m; m &= m - 1, out += 4) {
        u32 n = __builtin_ctz(m), f = R(VTXFMT + n * 4), base, stride; if (imm) { base = imm_off + n * 16; stride = 256; } else if (!(f >> 4 & 15)) { RingPtr r = vring_alloc(16, 0); memcpy(r.p, attr_value[n], 16); base = r.off; stride = 0; } else if (use_inline) { base = imm_off + inl_at[n]; stride = inl_stride; } else { base = start[n] + bl[at_block[n]].off; stride = f >> 8 & 255; }
        u32 w[4] = { base + (rebase ? ix.lo * stride : 0), stride, div[n], 0 }; memcpy(out, w, 16);
    }
    if (vi.indexed) memcpy(out, consts, sizeof consts); else for (u16 c : vi.consts) { memcpy(out, consts[c], 16); out += 4; }

    // indices
    if (ix.bytes) {
        u32 lo = rebase ? ix.lo : 0; if (!rebase && ix.hi >= 0xFFFF) ix.bytes = 4; RingPtr r = ring_alloc(ix.count * ix.bytes, 4); ix.off = r.off; const u32* s = scratch.data();
        if (ix.bytes == 2) {
            u16* d = (u16*)r.p; u32 i = 0;
#if defined(__aarch64__)
            const uint32x4_t l = vdupq_n_u32(lo);
            for (; i + 8 <= ix.count; i += 8) {
                uint16x4_t a = vmovn_u32(vsubq_u32(vld1q_u32(s + i), l));
                uint16x4_t b = vmovn_u32(vsubq_u32(vld1q_u32(s + i + 4), l));
                vst1q_u16(d + i, vcombine_u16(a, b));
            }
#else
            const __m256i l = _mm256_set1_epi32((int)lo);
            for (; i + 16 <= ix.count; i += 16) { __m256i a = _mm256_sub_epi32(_mm256_loadu_si256((const __m256i*)(s + i)), l), b = _mm256_sub_epi32(_mm256_loadu_si256((const __m256i*)(s + i + 8)), l); _mm256_storeu_si256((__m256i*)(d + i), _mm256_permute4x64_epi64(_mm256_packus_epi32(a, b), 0xD8)); }
#endif
            for (; i < ix.count; i++) d[i] = (u16)(s[i] - lo);
        } else { u32* d = (u32*)r.p; for (u32 i = 0; i < ix.count; i++) d[i] = s[i] - lo; }
    }

    lap(4);
    // fragment uniforms
    u32 win = R(SHADER_WINDOW); bool bottom = win >> 12 & 1; /* set: y counts up from the bottom; the engine's light programs undo it with 720 - y */ float inv = (float)t.w / t.pw, inv_y = (float)t.h / t.ph; if (win >> 13 & 7 || win >> 16 > 1) kz_fatal(nullptr, "gpu: shader window %08X", win); float centre = win >> 16 & 1 ? -.5f : 0;
    k.stipple = R(0x147C) & 1 && ix.topo > VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; RingPtr fu = ring_alloc(32 + (u32)fprog->buffered.size() * 16 + un * 16 + 128, (u32)vk.props.limits.minUniformBufferOffsetAlignment); float fh[8] = { inv, bottom ? -inv_y : inv_y, centre, (bottom ? (float)(win & 0xFFF) : 0) + centre, (bottom ? -1.f : 1.f), (R(ALPHA_REF) & 255) / 255.f, 0, 0 }; memcpy(fu.p, fh, 32);
    fprog_constants(*fprog, fprog_code, fu.p + 32); memcpy(fu.p + 32 + fprog->buffered.size() * 16, tex_scale, un * 16); if (k.stipple) memcpy(fu.p + 32 + (fprog->buffered.size() + un) * 16, &R(0x1480), 128);

    // fixed state
    k.reads = fi.in_mask & 0x3FFE; k.control = R(SHADER_CONTROL) & 0x4E; k.srgb = R(SHADER_PACKER) & 1 && (!(k.control & 0x40) || R(BLEND_ENABLE) & 1); /* INFERRED: a 32-bit output without blending is stored as it is, docs/RENDERER.md */ k.alpha_func = R(ALPHA_TEST) & 1 ? (u8)(R(ALPHA_FUNC) - 0x200 + 1) : 0; if (k.alpha_func > 8) kz_fatal(nullptr, "gpu: alpha function %X", R(ALPHA_FUNC)); if (k.alpha_func == 8) k.alpha_func = 0;
    for (u32 n = 0; n < 10; n++) if (fi.in_mask >> (4 + n) & 1 && R(TEXCOORD_CONTROL + n * 4) & 0x10 && t.samples > 1) k.centroid |= 1u << n;
    DrawState& s = dc.s; s.topology = (u8)ix.topo; k.topology_class = ix.topo == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ? 0 : ix.topo <= VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ? 1 : 2; if (!k.topology_class) { k.points = 1; if (R(POINT_SPRITE) & 1) k.sprite = (u16)(R(POINT_SPRITE) >> 8 & 0x3FF); }
    if (R(LOGIC_OP_ENABLE) & 1) { if (!vk.feat.logicOp) kz_fatal(nullptr, "gpu: logic operations are not supported by this graphics card"); k.logic = (u8)(1 + (R(LOGIC_OP) & 15)); }
    u32 zc = R(Z_CONTROL); k.depth_clamp = vk.feat.depthClamp && (zc >> 4 & 1 || !(zc & 1)); u32 pm = R(POLY_MODE_FRONT); if (k.topology_class == 2 && pm != 0x1B02) { if (pm != R(POLY_MODE_BACK) || !vk.feat.fillModeNonSolid) kz_fatal(nullptr, "gpu: polygon mode %X and %X", pm, R(POLY_MODE_BACK)); k.polygon = pm == 0x1B01 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_POINT; }
    u32 aa = R(AA_CONTROL); if (t.samples > 1) { k.sample_mask = (u16)(aa >> 16 & ((1 << t.samples) - 1)); if (t.samples == 2) k.sample_mask = raised_mask(k.sample_mask, ms_n); k.alpha_to_coverage = aa >> 4 & 1; if (aa >> 8 & 1) kz_fatal(nullptr, "gpu: alpha to one (%08X)", aa); } else k.sample_mask = 1;
    auto compare = [&](u32 v, const char* what) { if (v - 0x200 > 7) kz_fatal(nullptr, "gpu: %s function %X", what, v); return (u8)(v - 0x200); };
    s.depth_test = z_test; s.depth_write = z_write; s.depth_func = compare(R(DEPTH_FUNC), "depth"); s.bounds_test = bounds; s.bounds_min = F(BOUNDS_MIN); s.bounds_max = F(BOUNDS_MAX); if (!bounds) { s.bounds_min = 0; s.bounds_max = 1; }
    s.stencil_test = st_test; auto sop = [&](u32 v) -> u8 { switch (v) { case 0x1E00: return VK_STENCIL_OP_KEEP; case 0: return VK_STENCIL_OP_ZERO; case 0x1E01: return VK_STENCIL_OP_REPLACE; case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP; case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP; case 0x150A: return VK_STENCIL_OP_INVERT; case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP; case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP; default: kz_fatal(nullptr, "gpu: stencil operation %X", v); } };
    for (u32 b = 0; b < 2; b++) { u32 o = b && R(STENCIL_BACK) & 1 ? 0x20 : 0; s.st_write_mask[b] = R(STENCIL_MASK + o) & 255; s.st_ref[b] = R(STENCIL_REF + o) & 255; s.st_cmp_mask[b] = R(STENCIL_FUNC_MASK + o) & 255; s.st_func[b] = compare(R(STENCIL_FUNC + o), "stencil"); s.st_fail[b] = sop(R(STENCIL_FAIL + o)); s.st_zfail[b] = sop(R(STENCIL_ZFAIL + o)); s.st_pass[b] = sop(R(STENCIL_ZPASS + o)); }
    if (!R(CULL_ENABLE)) s.cull = VK_CULL_MODE_NONE; else switch (R(CULL_FACE)) { case 0x404: s.cull = VK_CULL_MODE_FRONT_BIT; break; case 0x405: s.cull = VK_CULL_MODE_BACK_BIT; break; case 0x408: s.cull = VK_CULL_MODE_FRONT_AND_BACK; break; default: kz_fatal(nullptr, "gpu: cull face %X", R(CULL_FACE)); }
    if (R(FRONT_FACE) != 0x900 && R(FRONT_FACE) != 0x901) kz_fatal(nullptr, "gpu: front face %X", R(FRONT_FACE)); s.front = R(FRONT_FACE) == 0x901 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (R(POLY_OFFSET_FILL) & 1 && k.topology_class == 2) { s.bias_slope = F(POLY_OFFSET_FACTOR) * res_factor() * t.ss; /* the slope is per pixel, and pixels are smaller now */ s.bias_const = t.depth && t.depth->native->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? 0 : F(POLY_OFFSET_UNITS) * .5f; } // the register counts depth steps of 2^-24 (INFERRED, docs/RENDERER.md); Vulkan's unit for a fixed-point format is two of them
    s.line_width = vk.feat.wideLines ? std::clamp(R(LINE_WIDTH) / 8.f * res_factor() * t.ss, vk.props.limits.lineWidthRange[0], vk.props.limits.lineWidthRange[1]) : 1; s.z_min = std::clamp(zo - zs, 0.f, 1.f); s.z_max = std::clamp(zo + zs, 0.f, 1.f); if (zo - zs < -1e-4f || zo - zs > 1.0001f || zo + zs > 1.0001f || zo + zs < -1e-4f) { static u32 c; if (++c <= 3) kz_log("gpu: depth range %g..%g is outside 0..1 and is clamped", zo - zs, zo + zs); }
    // Fragments outside the clip range are dropped. The viewport's own range does that already unless it is the larger of the two.
    if (std::min(s.z_min, s.z_max) < F(CLIP_MIN) - 1e-5f || std::max(s.z_min, s.z_max) > F(CLIP_MAX) + 1e-5f) kz_fatal(nullptr, "gpu: depth clip range %g..%g inside the viewport's range %g..%g", F(CLIP_MIN), F(CLIP_MAX), s.z_min, s.z_max);
    u32 bc = R(BLEND_COLOR); s.blend[0] = (bc >> 16 & 255) / 255.f; s.blend[1] = (bc >> 8 & 255) / 255.f; s.blend[2] = (bc & 255) / 255.f; s.blend[3] = (bc >> 24) / 255.f;
    auto factor = [&](u32 v) -> u32 { if (v < 2) return v; static const u8 a[] = { 2, 3, 6, 7, 8, 9, 4, 5, 14 }; if (v - 0x300 < 9) return a[v - 0x300]; if (v - 0x8001 < 4) return 10 + v - 0x8001; kz_fatal(nullptr, "gpu: blend factor %X", v); }; auto equation = [&](u32 v) -> u32 { switch (v) { case 0x8006: return VK_BLEND_OP_ADD; case 0x8007: return VK_BLEND_OP_MIN; case 0x8008: return VK_BLEND_OP_MAX; case 0x800A: return VK_BLEND_OP_SUBTRACT; case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT; default: kz_fatal(nullptr, "gpu: blend equation %X", v); } };
    Targets use = t; if (covered(t) && surfaces_at_pass == surface_epoch) use = pass; // keep attachments this draw does not need, so the pass goes on
    for (u32 i = 0; i < 4; i++) if (use.color[i]) {
        k.color[i] = (u16)use.fmt[i]; if (!(slots >> i & 1)) continue; u32 wm = write_mask(i); bool on = i ? R(BLEND_ENABLE_MRT) >> i & 1 : R(BLEND_ENABLE) & 1; if (surface_format(R(RT_FORMAT) & 31).no_alpha) wm &= 7; u32 a = R(BLEND_SRC), b = R(BLEND_DST), e = R(BLEND_EQUATION);
        k.blend[i] = on && !k.logic ? blend_bits(true, factor(a & 0xFFFF), factor(b & 0xFFFF), equation(e & 0xFFFF), factor(a >> 16), factor(b >> 16), equation(e >> 16), wm) : blend_bits(false, 0, 0, 0, 0, 0, 0, wm);
    }
    if (use.depth) k.depth = (u16)use.depth->native->fmt; k.samples = (u8)(ms_of(t.samples) | (t.samples == 2 && ms_n > 2 ? SAMPLES_RAISED : 0)); if (ms_n > 2) for (u32 n = 0; n < 16; n++) if (k.tex[n] & (TK_MS | TK_MSD)) k.samples |= SAMPLES_MORE; if (!vk.eds) memcpy(k.fixed, &s.cull, sizeof k.fixed);

    // KZ_DRAW_LOG=FIRST,LAST: each draw in that range, numbered as rsxreplay --until counts them, with its programs, targets and depth state (tests)
    static const auto range = [] { u64 a = 0, b = 0; if (const char* e = getenv("KZ_DRAW_LOG")) sscanf(e, "%llu,%llu", &a, &b); return std::pair{ a, b }; }();
    if (range.second && total_draws + frame_stats.draws >= range.first && total_draws + frame_stats.draws <= range.second)
        kz_log("draw %llu: vp %016llX fp %016llX, %u vertices, colour %08X depth %08X %ux%u, z %s%s func %u, offset %s factor %g units %g (slope %g const %g), viewport z %g..%g, cull %u", (unsigned long long)(total_draws + frame_stats.draws), vprog->hash, fprog->hash, ix.count, t.color[0] ? t.color[0]->ea : 0, t.depth ? t.depth->ea : 0, t.w, t.h,
            s.depth_test ? "test" : "-", s.depth_write ? " write" : "", s.depth_func, R(POLY_OFFSET_FILL) & 1 ? "on" : "off", F(POLY_OFFSET_FACTOR), F(POLY_OFFSET_UNITS), s.bias_slope, s.bias_const, s.z_min, s.z_max, s.cull);
    if (range.second && total_draws + frame_stats.draws >= range.first && total_draws + frame_stats.draws <= range.second)
        kz_log("  bounds %u %g..%g, stencil %u func %u ref %02X mask %02X write %02X ops %u %u %u, blend %08X, colour mask %08X", s.bounds_test, s.bounds_min, s.bounds_max, s.stencil_test, s.st_func[0], s.st_ref[0], s.st_cmp_mask[0], s.st_write_mask[0], s.st_fail[0], s.st_zfail[0], s.st_pass[0], R(BLEND_ENABLE), R(COLOR_MASK));
    if (range.second && total_draws + frame_stats.draws >= range.first && total_draws + frame_stats.draws <= range.second) if (const char* dir = getenv("KZ_DRAW_LOG_FP")) { // the fragment program's bytes, for tools/shaders
        char name[512]; snprintf(name, sizeof name, "%s/%016llX.fp", dir, (unsigned long long)fprog->hash); if (FILE* f = fopen(name, "wb")) { fwrite(guest(fp_ea), 1, fi.size, f); fclose(f); } }
    if (range.second && total_draws + frame_stats.draws >= range.first && total_draws + frame_stats.draws <= range.second) for (u32 m = fi.tex_mask; m; m &= m - 1) { const u32 n = __builtin_ctz(m); const Unit& u = units[n]; // and what each unit reads
        kz_log("  unit %u: %08X format %02X %ux%u remap %08X filter %08X, kind %02X, image %ux%u x%u fmt %d", n, u.r[0], u.r[1] >> 8 & 0xFF, u.r[6] >> 16, u.r[6] & 0xFFFF, u.r[4], u.r[5], u.kind, u.image ? u.image->w : 0, u.image ? u.image->h : 0, u.image ? u.image->samples : 0, u.image ? (int)u.image->fmt : 0); }
    dc.pipe = pipeline_get(k); dc.tex = texture_set(tb, fi.tex_mask); dc.vs_off = vu.off; dc.fs_off = fu.off; dc.count = ix.count; dc.index = ix.bytes; dc.index_off = ix.off; dc.first = ix.bytes ? 0 : ix.lo;
    if (cur->query_count >= QUERIES_PER_BATCH) kz_fatal(nullptr, "gpu: more than %u pixel counts in one batch", QUERIES_PER_BATCH);
    pass_begin(t); count_pixels(); cur->cmds.push_back({ Cmd::DRAW, (u32)cur->draws.size() }); cur->draws.push_back(dc); pass_drawn(t, slots, z_write || (st_test && (s.st_write_mask[0] | s.st_write_mask[1])), s.scissor, !z_write); lap(5);
    // The GPU works on a frame while the rest of it is still being read: the engine's post effects wait for its first pictures.
    static const u32 piece = [] { const char* e = getenv("KZ_PIECE"); return e ? (u32)atoi(e) : 100u; }(); if (cur->draws.size() >= piece && predicate < 0) batch_submit();
}

// ---- reports
static std::unordered_map<u32, std::shared_ptr<Tally>> reported;       // the last report for each address
static void report(u32 v) {
    if (v >> 24 != 1) kz_fatal(nullptr, "gpu: report type %u", v >> 24);
    u32 ea = gcm_report_ea(R(DMA_REPORT), v & 0xFFFFFF); query_end(); releases.push_back({ ea, 0, tally }); reported[ea] = tally; report_pending[ea >> 4 & 4095]++; st64(guest(ea), gcm_time_ns()); // the time is that of the queue
    auto next = std::make_shared<Tally>(); if (tally->done()) next->sum = tally->total(); else next->before = tally; tally = std::move(next); deliver();
}
static void reset_count() { query_end(); tally = std::make_shared<Tally>(); drew_since_reset = false; }
static bool aside_on, aside_playing; static std::shared_ptr<Tally> gate, aside_tally; static void aside_settle(const char* why, u32 ea);
// Labels that only say that the engine may use memory again. On the console the chip reads commands, vertices and textures while it draws; here all of that has been copied by the time the
// queue gets to the label. So these do not wait for the GPU, only for the part of a frame that is set aside, whose draws still read the game's memory. The one other thing the engine takes from
// the GPU, pixel counts, waits for itself (report_wait). Frames do not pile up by this: a label is early only once the GPU is done with the frame before.
static struct { std::deque<std::pair<u32, u32>> held; std::shared_ptr<Tally> last; u64 n = 0, late = 0; } early;
static void early_deliver() { if (gate) return; for (auto& [ea, v] : early.held) { timeline("early label", ea, v); store_word(ea, v); } early.held.clear(); }
static bool early_label(u32 ea, u32 v) {
    static const bool on = [] { const char* e = getenv("KZ_EARLY_LABEL"); return !e || *e != '0'; }(); constexpr u32 FRAME_DONE = 0xE00104B0; if (!on || ea != FRAME_DONE) return false;
    if (early.last && !early.last->done()) { early.late++; return false; }
    for (auto& r : releases) if (!r.t && r.ea == ea) { early.late++; return false; } // never past an older one
    auto t = std::make_shared<Tally>(); t->open = 1; cur->done.push_back([t] { t->open = 0; }); early.last = t; early.n++; early.held.push_back({ ea, v }); early_deliver(); return true;
}
static bool release(u32 ea, u32 v) { // true: the label is stored later, when the results before it exist
    chores_settle();                                                     // after the label the game may use the memory of the draws before it again
    if (ea == 0xE0010480) program_blocks++;
    guest_tick++;                                                        // ... and may have done so by the time the queue gets to the next draw
    if (early_label(ea, v)) return true;
    batch_poll(); if (auto done = surfaces_flush_auto()) { auto t = std::make_shared<Tally>(); t->open = 1; *done = [t] { t->open = 0; deliver(); }; releases.push_back({ 0, 0, t }); batch_submit(); } // the label waits for the copies
    if (deliver()) return false;
    releases.push_back({ ea, v, nullptr }); static const u32 least = [] { const char* e = getenv("KZ_BATCH"); return e ? atoi(e) : 256; }(); if (cur->draws.size() > least) batch_submit(); // else when the queue idles or the batch fills up
    return true;
}
void backend_sync() { if (aside_on) aside_settle("sync", 0); if (!deliver()) { batch_wait(cur->id); if (!deliver()) kz_fatal(nullptr, "gpu: a pixel count never completed"); } }
void backend_wait() { if (aside_on) aside_settle("wait", 0); batch_wait(cur->id); deliver(); }
static void conditional(u32 v) {
    u32 mode = v >> 24; if (predicate >= 0) { pass_end(); predicate = -1; } if (mode == 1) { render_on = true; return; } if (mode != 2) kz_fatal(nullptr, "gpu: conditional rendering mode %u", mode);
    u32 ea = gcm_report_ea(R(DMA_REPORT), v & 0xFFFFFF); auto it = reported.find(ea);
    if (it != reported.end()) { // usually a report from just before, which the GPU can test by itself
        Tally& t = *it->second; if (t.done()) { render_on = t.total() != 0; return; }
        if (vk.conditional && !t.sum && t.queries.size() == 1 && (!t.before || (t.before->done() && !t.before->total()))) {
            static u32 n; if (!predicates.b) predicates = buffer_create(65536, VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
            pass_end(); Tally::Query q = t.queries[0]; VkDeviceSize at = n++ % 16384 * 4; predicate = (s64)at; render_on = true;
            cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyQueryPoolResults(cb, q.pool, q.slot, 1, predicates.b, at, 4, VK_QUERY_RESULT_WAIT_BIT); VkBufferMemoryBarrier b{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER }; b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.buffer = predicates.b; b.offset = at; b.size = 4; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT, 0, 0, nullptr, 1, &b, 0, nullptr); });
            return;
        }
    }
    backend_sync(); render_on = ld32(guest(ea) + 8) != 0; static u32 n; if (++n <= 3 || n % 10000 == 0) kz_log("gpu: conditional rendering waits for a pixel count, spread over %zu queries (time %u)", it != reported.end() ? it->second->queries.size() : 0, n);
}

// ---- methods
// The engine looks main memory up in the table of mapped megabytes. For an address outside, such as one relative to a buffer that does not exist (any more), it gets FFFx xxxx, which the console's chip could not read
// either. Seen once, seconds after RESTART SECTION; docs/RENDERER.md. Nothing sensible can be drawn then, so the draw is left out and described in the log.
static void draw() {
    drawing = true; try { draw_now(); } catch (const BadAddress& b) {
        static u32 count; if (++count <= 12 || count % 1000 == 0) {
            kz_log("gpu: draw left out (%u so far), %s at unmapped IO offset %08X: base %08X, index base %08X, %zu batches from %u, index buffer %08X type %X, vertex program %u, fragment program %08X, target %08X format %08X", count, b.what, b.off, R(VB_BASE_OFFSET), R(VB_BASE_INDEX), batches_.size(), batches_.empty() ? 0 : batches_[0].first, R(INDEX_OFFSET), R(INDEX_FORMAT), R(VP_START), R(SHADER_PROGRAM), R(0x210), R(RT_FORMAT));
            for (u32 n = 0; n < 16; n++) if (R(VTXFMT + n * 4) >> 4 & 15) kz_log("gpu:   array %u at %08X, format %08X", n, R(VTXBUF + n * 4), R(VTXFMT + n * 4));
        }
    }
    drawing = false;
}
static bool in_begin, dry; static void dry_use(bool clears); static u64 draw_cycles, timed_draws, tsc0, ns0; // cost of draw() without those that had to wait
static void attribute(u32 n, int from, int count, const float* v, bool last) { for (int i = 0; i < 4; i++) { if (i >= from && i < from + count) attr_value[n][i] = v[i - from]; } if (last && n == 0 && in_begin) { immediate.emplace_back(); memcpy(immediate.back().data(), attr_value, sizeof attr_value); } } // writing the position emits a vertex
static void add_batch(u32 v, bool ix) { u32 first = v & 0xFFFFFF, count = (v >> 24) + 1; if (!batches_.empty() && batches_.back().first + batches_.back().count == first) batches_.back().count += count; else batches_.push_back({ first, count }); indexed_batches = ix; }
static void trigger(u32 m, u32 v) {
    if (m >= VP_UPLOAD && m < VP_UPLOAD + 0x80) { if (vp_at >= 2048) kz_fatal(nullptr, "gpu: vertex program upload past the end"); if (vp_mem[vp_at] != v) { vp_mem[vp_at] = v; vp_dirty = true; } vp_at++; return; }
    if (m >= CONST_DATA && m < CONST_DATA + 0x80) { if (const_at >= 2048) kz_fatal(nullptr, "gpu: vertex constant upload past the end"); memcpy(&consts[0][0] + const_at++, &v, 4); return; }
    float fv[4] = { std::bit_cast<float>(v) };
    if (m >= 0x1C00 && m < 0x1D00) { attribute(m >> 4 & 15, m >> 2 & 3, 1, fv, (m >> 2 & 3) == 3); return; }
    if (m >= 0x1500 && m < 0x1600) { int c = m >> 2 & 3; if (c == 3) return; if (c == 2) attr_value[m >> 4 & 15][3] = 1; attribute(m >> 4 & 15, c, 1, fv, c == 2); return; }
    if (m >= 0x1880 && m < 0x1900) { int c = m >> 2 & 1; if (c) { attr_value[m >> 3 & 15][2] = 0; attr_value[m >> 3 & 15][3] = 1; } attribute(m >> 3 & 15, c, 1, fv, c == 1); return; }
    if (m >= 0x1900 && m < 0x1940) { fv[0] = (float)(short)v; fv[1] = (float)(short)(v >> 16); fv[2] = 0; fv[3] = 1; attribute(m >> 2 & 15, 0, 4, fv, true); return; }
    if (m >= 0x1940 && m < 0x1980) { for (int i = 0; i < 4; i++) fv[i] = (v >> (8 * i) & 255) / 255.f; attribute(m >> 2 & 15, 0, 4, fv, true); return; }
    if (m >= 0x1980 && m < 0x1A00) { int c = m >> 2 & 1; fv[0] = (float)(short)v; fv[1] = (float)(short)(v >> 16); attribute(m >> 3 & 15, c * 2, 2, fv, c == 1); return; }
    if (m >= 0x1E40 && m < 0x1E80) { fv[1] = fv[2] = 0; fv[3] = 1; attribute(m >> 2 & 15, 0, 4, fv, true); return; }
    switch (m) {
    case BEGIN_END:
        if (v) { prim = v; in_begin = true; batches_.clear(); inline_words.clear(); inline_index.clear(); immediate.clear(); indexed_batches = false; }
        else if (in_begin && dry) { in_begin = false; dry_use(false); } else if (in_begin) { in_begin = false; u64 w = stat_wait_us, t = gpu_ticks(); draw(); if (stat_wait_us == w) { draw_cycles += gpu_ticks() - t; timed_draws++; } } return;
    case VERTEX_BATCH: add_batch(v, false); return;
    case INDEX_BATCH: add_batch(v, true); return;
    case INLINE_ARRAY: inline_words.push_back(__builtin_bswap32(v)); return;
    case ELEMENT_U16: inline_index.push_back(v & 0xFFFF); inline_index.push_back(v >> 16); return;
    case ELEMENT_U32: inline_index.push_back(v); return;
    case CLEAR_BUFFERS: if (dry) dry_use(true); else clear(v); return;
    case CLEAR_REPORT: reset_count(); return;
    case COUNT_ENABLE: counting = v & 1; if (!counting) query_end(); return;
    case GET_REPORT: report(v); return;
    case RENDER_ENABLE: conditional(v); return;
    case VP_LOAD: if (v >= 512) kz_fatal(nullptr, "gpu: vertex program load position %u", v); vp_at = v * 4; return;
    case CONST_LOAD: if (v >= 512) kz_fatal(nullptr, "gpu: vertex constant position %u", v); const_at = v * 4; return;
    }
    kz_fatal(nullptr, "gpu: method %04X = %08X has no handler", m, v);
}
void backend_set_register(u32 m, u32 v) { if (m >= 0xE000) return; if (m >= 0x2000) { if (!transfer_method(m, v, false)) kz_fatal(nullptr, "gpu: unknown method %04X = %08X", m, v); return; } u32 i = m >> 2; reg[i] = v; written[i] = true; if (m == VP_START) vp_dirty = true; if (kind[i] == EXPECT) expect_check(i); }
void backend_method(u32 m, u32 v) {
    if (m < 0x2000) [[likely]] {
        u32 i = m >> 2; switch (kind[i]) {
        case STATE: if (m == VP_START && reg[i] != v) vp_dirty = true; reg[i] = v; return;
        case TRIGGER: reg[i] = v; trigger(m, v); return;
        case NOTED: reg[i] = v; written[i] = true; return;
        case EXPECT: reg[i] = v; written[i] = true; expect_check(i); return;
        }
        kz_fatal(nullptr, "gpu: unknown method %04X = %08X", m, v);
    }
    if (m == 0xE000 && v == 0xCAFEBABE) return; // binds the console driver's own object on subchannel 7; its methods are handled in gcm.cpp
    if (!transfer_method(m, v)) kz_fatal(nullptr, "gpu: unknown method %04X = %08X", m, v);
}

void backend_methods(u32 m, const u32* w, u32 n, bool same) {
    if (!same && m >= CONST_DATA && m + n * 4 <= CONST_DATA + 0x80) { // vertex constants, the bulk of all commands
        if (const_at + n > 2048) kz_fatal(nullptr, "gpu: vertex constant upload past the end"); u32* d = (u32*)&consts[0][0] + const_at; for (u32 i = 0; i < n; i++) d[i] = __builtin_bswap32(w[i]); const_at += n; return;
    }
    for (u32 i = 0; i < n; i++, m += same ? 0 : 4) { u32 v = __builtin_bswap32(w[i]), k = m >> 2; if (kind[k] == STATE && m != VP_START) reg[k] = v; else backend_method(m, v); }
}

// ---- the end of a frame, set aside
// The last commands of a frame blend the result of the post effects over the picture and show it. They wait for an SPU job, for some milliseconds in which the queue
// and the GPU have nothing to do although the next frame stands in the command buffer. So the queue reader (gcm.cpp) sets these commands aside and goes on. Their registers
// are kept in a second set. Here they only change the registers ("dry") and tell which memory they will use; once the job is done they run with their own registers.
// Nothing the game can observe changes its order: labels, reports and interrupts of the next frame stay behind a gate until the part set aside is done, and
// a command that would write main memory (the jobs read it) or touch what that part uses finishes it first.
static bool follow_settings;                                            // the game, not a tool: the menu may change the resolution
struct Context {
    u32 reg[0x800], vp_mem[512 * 4], vp_at, const_at, prim; float consts[512][4], attr[16][4]; std::vector<u16> unexpected; bool counting, drew, in_begin, indexed, render_on; s64 predicate; std::shared_ptr<Tally> tally; // predicate: the end of a frame must not depend on whether the GPU sees some object of the next one
    std::vector<Span> batches; std::vector<u32> words, index; std::vector<std::array<float, 64>> immediate;
};
static Context other; struct Used { u32 a, e; bool written; }; static std::vector<Used> used; static u64 aside_count, aside_early; static std::unordered_map<std::string, u32> aside_why;
static void save_context(Context& c) {
    memcpy(c.reg, reg, sizeof reg); memcpy(c.vp_mem, vp_mem, sizeof vp_mem); c.vp_at = vp_at; c.const_at = const_at; c.prim = prim; memcpy(c.consts, consts, sizeof consts); memcpy(c.attr, attr_value, sizeof attr_value); c.unexpected = unexpected;
    c.counting = counting; c.drew = drew_since_reset; c.in_begin = in_begin; c.indexed = indexed_batches; c.render_on = render_on; c.predicate = predicate; c.tally = tally; c.batches = batches_; c.words = inline_words; c.index = inline_index; c.immediate = immediate;
}
static void swap_context(Context& c) {
    pass_end(); std::swap_ranges(reg, reg + 0x800, c.reg); std::swap_ranges(vp_mem, vp_mem + 2048, c.vp_mem); std::swap_ranges(&consts[0][0], &consts[0][0] + 2048, &c.consts[0][0]); std::swap_ranges(&attr_value[0][0], &attr_value[0][0] + 64, &c.attr[0][0]);
    std::swap(vp_at, c.vp_at); std::swap(const_at, c.const_at); std::swap(prim, c.prim); unexpected.swap(c.unexpected); std::swap(counting, c.counting); std::swap(drew_since_reset, c.drew); std::swap(in_begin, c.in_begin); std::swap(indexed_batches, c.indexed); std::swap(render_on, c.render_on); std::swap(predicate, c.predicate);
    tally.swap(c.tally); batches_.swap(c.batches); inline_words.swap(c.words); inline_index.swap(c.index); immediate.swap(c.immediate); vp_dirty = true;
}
template <class F> static void each_target(F f) { // memory of the surfaces that the registers select: (first, end)
    static const u32 src[4][3] = { { DMA_COLOR_A, OFFSET_A, PITCH_A }, { DMA_COLOR_B, OFFSET_B, PITCH_B }, { DMA_COLOR_C, OFFSET_C, PITCH_C }, { DMA_COLOR_D, OFFSET_D, PITCH_D } };
    u32 fmt = R(RT_FORMAT), aa = fmt >> 12 & 15, h = (R(RT_VERT) >> 16) * (aa >= 4 ? 2 : 1), en = R(RT_ENABLE); bool swz = (fmt >> 8 & 15) == 2; u32 whole = swz ? 16u << ((fmt >> 16 & 255) + (fmt >> 24)) : 0;
    for (int i = 0; i < target_count(); i++) if (write_mask(i)) { auto& s = src[en == 2 ? 1 : i]; u32 ea = dma_ea(R(s[0]), R(s[1]), "colour surface"); f(ea, ea + (swz ? whole : R(s[2]) * h)); }
    if (R(DEPTH_TEST) & 1 || R(STENCIL_TEST) & 1 || R(BOUNDS_TEST) & 1) { u32 ea = dma_ea(R(DMA_ZETA), R(OFFSET_ZETA), "depth surface"); f(ea, ea + (swz ? whole : R(PITCH_ZETA) * h)); }
}
template <class F> static void each_texture(u32 mask, F f) {
    for (; mask; mask &= mask - 1) {
        u32 n = __builtin_ctz(mask); const u32* r = &reg[(TEX + n * 0x20) >> 2]; if (!(r[3] >> 31)) continue; u32 loc = r[1] & 3, fm = r[1] >> 8 & 0xFF, c3 = R(TEX_CONTROL3 + n * 4); if (loc != 1 && loc != 2) continue;
        TexDesc d; d.ea = dma_ea(loc == 1 ? 0xFEED0000 : 0xFEED0001, r[0], "texture"); d.w = (u16)(r[6] >> 16); d.h = (u16)r[6]; d.fmt = fm & 0x9F; d.linear = fm >> 5 & 1; d.cube = r[1] >> 2 & 1; d.dim = r[1] >> 4 & 15; d.d = d.dim == 3 ? (u16)std::max(c3 >> 20, 1u) : 1; d.pitch = d.linear ? c3 & 0xFFFFF : 0;
        if (d.dim == 1) d.h = 1; if (!d.w || !d.h || !format_of(d.fmt)) continue; d.levels = (u8)std::clamp<u32>(r[1] >> 16 & 15, 1, 32 - __builtin_clz(std::max({ d.w, d.h, d.d }))); f(d.ea, d.ea + tex_size(d));
    }
}
const char* where_now() { return dry ? "reading the end of the frame ahead" : aside_playing ? "end of the frame" : aside_on ? "next frame, end of the last one set aside" : "in order"; }
static FProg* current_fprog() { u32 sp = R(SHADER_PROGRAM); return fprog_get(dma_ea((sp & 3) == 1 ? 0xFEED0000 : 0xFEED0001, sp & ~3u, "fragment program"), R(SHADER_CONTROL)); }
static void dry_use(bool clears) { // a draw or clear of the part that is set aside
    each_target([](u32 a, u32 e) { used.push_back({ a, e, true }); }); if (clears) { if (u32 ea = dma_ea(R(DMA_ZETA), R(OFFSET_ZETA), "depth surface")) used.push_back({ ea, ea + R(PITCH_ZETA) * (R(RT_VERT) >> 16), true }); return; }
    u32 sp = R(SHADER_PROGRAM), fp = dma_ea((sp & 3) == 1 ? 0xFEED0000 : 0xFEED0001, sp & ~3u, "fragment program"); used.push_back({ fp, fp + 4096, false });
    if (FProg* fp = current_fprog()) each_texture(fp->info.tex_mask, [](u32 a, u32 e) { used.push_back({ a, e, a < LOCAL_EA }); }); // in main memory: a result of the jobs, so nobody reads it before
    u32 hi = 0; for (auto& b : batches_) hi = std::max(hi, b.first + b.count); if (indexed_batches) hi = 65536;
    for (u32 n = 0; n < 16; n++) if (u32 f = R(VTXFMT + n * 4); f >> 4 & 15 && inline_words.empty() && immediate.empty()) { u32 off = R(VTXBUF + n * 4), ea = dma_ea(off >> 31 ? 0xFEED0001 : 0xFEED0000, ((off & 0x7FFFFFFF) + R(VB_BASE_OFFSET)) & 0x7FFFFFFF, "vertex array"); used.push_back({ ea, ea + (f >> 8 & 255) * hi + 16, false }); }
}
static void aside_settle(const char* why, u32 ea) { if (!aside_on || aside_playing) return; aside_early++; static u32 n; if (aside_why[why]++ < 2 && n++ < 24) kz_log("gpu: the part of the frame set aside is needed early: %s %08X", why, ea); timeline("settle", ea); rsx_need_aside(); }
static bool clash(u32 a, u32 e, bool write) { for (auto& u : used) if (a < u.e && u.a < e && (write || u.written)) return true; return false; }
void aside_write(u32 ea, u32 size, const char* what) { if (aside_on && !aside_playing && (ea < LOCAL_EA || clash(ea, ea + size, true))) aside_settle(what, ea); } // the renderer is about to write guest memory
static bool aside_mind(bool clears) { // before a draw or clear of the next frame: true when the part set aside had to run, which disturbs the working storage of a draw
    if (!aside_on || aside_playing) return false; const char* why = nullptr; u32 at = 0;
    each_target([&](u32 a, u32 e) { if (a < LOCAL_EA) why = "surface in main memory", at = a; else if (clash(a, e, true)) why = "surface", at = a; });
    if (clears) { u32 ea = dma_ea(R(DMA_ZETA), R(OFFSET_ZETA), "depth surface"); if (ea < LOCAL_EA || clash(ea, ea + R(PITCH_ZETA) * (R(RT_VERT) >> 16), true)) why = "depth clear", at = ea; }
    else if (!why && fprog) each_texture(fprog->info.tex_mask, [&](u32 a, u32 e) { if (clash(a, e, false)) why = "texture", at = a; });
    if (why) aside_settle(why, at); return why != nullptr;
}
static bool options_differ(); static bool size_differs();
bool backend_aside_begin(const u32* mv, u32 n) { // pairs of method and value; false: not possible now
    if (aside_on || predicate >= 0 || !unexpected.empty() || in_begin || (follow_settings && (size_differs() || options_differ()))) return false;
    query_end(); save_context(other); aside_tally = tally; if (drew_since_reset) { auto t = std::make_shared<Tally>(); t->before = tally; tally = t; } else tally = std::make_shared<Tally>(); aside_tally->open++; // a count that goes on over both parts is known when the part set aside has run
    used.clear(); dry = true; drawing = true; bool ok = true; try { for (u32 i = 0; i < n; i++) backend_method(mv[i * 2], mv[i * 2 + 1]); } catch (const BadAddress&) { ok = false; } catch (const Unhandled&) { ok = false; } dry = drawing = false;
    if (!ok) { aside_tally->open--; swap_context(other); return false; }
    gate = std::make_shared<Tally>(); gate->open = 1; releases.push_back({ 0, 0, gate }); aside_on = true; aside_count++; return true;
}
void backend_aside_play(bool begin) { // around the methods themselves
    if (begin) { swap_context(other); aside_playing = true; return; }
    swap_context(other); aside_playing = aside_on = false; aside_tally->open--; aside_tally.reset(); gate->open = 0; gate.reset(); early_deliver(); deliver();
}

// ---- flips and bookkeeping
extern Image* shown_image; extern VkRect2D shown_rect; void pause_tick(); // pause_screen.cpp
void backend_tick(int why) {
    if (why != RSX_IDLE) { guest_tick++; watch_service(); return; }
    if ((!releases.empty() || cur->present.src) && !cur->cmds.empty()) batch_submit(); batch_poll(); deliver(); watch_service(); pause_tick();
}
static double us_per_draw() { return timed_draws ? draw_cycles / (double)timed_draws * ((gcm_time_ns() - ns0) / 1e3) / (double)(gpu_ticks() - tsc0) : 0; }
static u64 last_flip_ns, flip_count; static u32 shot_every; static std::string shot_dir = "build/shots"; std::string kz_shot_now; /* file for the next frame */ bool kz_shot_more = false; /* with it the surfaces and a check of the textures */ // KZ_SHOT=n: every nth frame goes to KZ_SHOT_DIR
static void set_size(u32 w, u32 h); static bool size_differs(); void backend_size(u32 w, u32 h); static void follow_options(bool first = false);
void flip_hidden(); // pause_screen.cpp
bool conv_log(); void conv_report(u64 frames); // texture.cpp
void backend_flip(u32 offset, u32 pitch, u32 w, u32 h) {
    u32 ea = LOCAL_EA + offset; pass_end(); Image* i = nullptr; bool drawn = false; flip_count++; extern u64 stat_flips; stat_flips = flip_count;
    if (Surface* s = surface_find(ea, pitch * (h - 1) + w * 4); s && s->samples() == 1 && !s->zfmt && s->pitch == pitch && s->bpp == 4) { surface_prepare(s, false); i = s->native; drawn = true; }
    else { TexDesc d; d.ea = ea; d.pitch = pitch; d.w = (u16)w; d.h = (u16)h; d.fmt = 0x85; d.linear = 1; i = texture_get(d); }
    if (!kz_shot_now.empty()) { image_to_bmp(i, kz_shot_now.c_str()); if (kz_shot_more) { const std::string b = kz_shot_now.substr(0, kz_shot_now.rfind('.')); surfaces_to_files(b); textures_check(b + "_textures.bin"); } kz_shot_now.clear(); }
    if (shot_every && flip_count % shot_every == 0) { char n[32]; snprintf(n, sizeof n, "/%06llu.bmp", flip_count); image_to_bmp(i, (shot_dir + n).c_str()); }
    { // tests: KZ_SHOT_FROM / KZ_SHOT_TO (seconds since the first frame): every frame in that window
        static const double from = getenv("KZ_SHOT_FROM") ? atof(getenv("KZ_SHOT_FROM")) : -1, to = getenv("KZ_SHOT_TO") ? atof(getenv("KZ_SHOT_TO")) : -1; static const u64 t0 = gcm_time_ns();
        if (from >= 0) if (const double t = (gcm_time_ns() - t0) / 1e9; t >= from && t <= to) { char n[40]; snprintf(n, sizeof n, "/w%06llu.bmp", flip_count); image_to_bmp(i, (shot_dir + n).c_str()); }
    }
    image_use(i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); cur->present.src = i; cur->present.rect = { { 0, 0 }, { std::min(drawn ? res_x.up(w) : w, i->w), std::min(drawn ? res_y.up(h) : h, i->h) } }; shown_image = i; shown_rect = cur->present.rect; flip_hidden(); counter_present(cur->present); if (conv_log() && flip_count % 600 == 0) conv_report(600);
    static u64 earlier[2]; u64 id = cur->id; batch_submit(); if (earlier[0] > batch_finished()) batch_wait(earlier[0]); earlier[0] = earlier[1]; earlier[1] = id; // at most two frames ahead of the display
    {
        // Report recent GPU frame time / fence-wait time to gcm.cpp so JIT input pacing
        // backs off when GPU work fills most of the frame budget.
        static u64 gpu_hist[8]; static u64 prev_wait_us = 0; static u32 gpu_hist_n = 0;
        const u64 wait_us = stat_wait_us >= prev_wait_us ? stat_wait_us - prev_wait_us : 0;
        prev_wait_us = stat_wait_us;
        const u32 slot = gpu_hist_n & 7u;
        const u64 avg_gpu_us = gpu_hist_n >= 8 && stat_gpu_ns >= gpu_hist[slot]
            ? (stat_gpu_ns - gpu_hist[slot]) / (8 * 1000) : 0;
        gpu_hist[slot] = stat_gpu_ns;
        gpu_hist_n++;
        const u64 est_us = std::min<u64>(std::max(avg_gpu_us, wait_us), 100000ull);
        gcm_gpu_frame_us.store((u32)est_us, std::memory_order_relaxed);
        gcm_gpu_flip_seq.fetch_add(1, std::memory_order_relaxed);
    }
    textures_trim(); total_draws += frame_stats.draws; u64 now = gcm_time_ns(); static u64 since, frames; frames++;
    if (now - since > 1000000000ull) { char t[160]; snprintf(t, sizeof t, "Killzone 2 - %.1f fps, %u draws, %u passes, %u batches%s", since ? frames * 1e9 / (now - since) : 0.0, frame_stats.draws, frame_stats.passes, frame_stats.batches, pipeline_pending() ? ", compiling" : ""); set_window_title(t); since = now; frames = 0; }
    static const double slow = [] { const char* e = getenv("KZ_SLOW"); return e ? atof(e) : 0.0; }(); if (slow) { // KZ_SLOW=ms: logs what was done in frames longer than that, next to the usual
        static u64 o[20]; const double k = 1e3 * ((now - ns0) / 1e9) / (double)(gpu_ticks() - tsc0) * 1e0; u64 v[20] = { stat_texture_hashes, stat_texture_uploads, stat_texture_bytes >> 10, stat_write_faults.load(), stat_read_faults.load(), stat_pipelines, stat_waits, stat_wait_us, stat_surface_loads, stat_flushes, stat_takeovers, stat_gpu_ns / 1000, draw_cycles, part[0], part[1], part[2], part[3], part[4], part[5] };
        double ms = (now - last_flip_ns) / 1e6; if (flip_count > 10 && (ms > slow || flip_count % 200 == 0)) kz_log("frame %llu: %.1f ms; %u draws, %u clears, %u passes, %u batches; hashes %llu, uploads %llu (%llu KB), write faults %llu, read faults %llu, pipelines %llu, waits %llu (%llu us), loads %llu, flushes %llu, takeovers %llu, gpu %llu us; draw() %.2f ms: indices %.2f, programs %.2f, targets %.2f, textures %.2f, vertices %.2f, state %.2f", flip_count, ms, frame_stats.draws, frame_stats.clears, frame_stats.passes, frame_stats.batches, v[0] - o[0], v[1] - o[1], v[2] - o[2], v[3] - o[3], v[4] - o[4], v[5] - o[5], v[6] - o[6], v[7] - o[7], v[8] - o[8], v[9] - o[9], v[10] - o[10], v[11] - o[11], (v[12] - o[12]) * k, (v[13] - o[13]) * k, (v[14] - o[14]) * k, (v[15] - o[15]) * k, (v[16] - o[16]) * k, (v[17] - o[17]) * k, (v[18] - o[18]) * k);
        memcpy(o, v, sizeof o); }
    static FILE* times = [] { const char* e = getenv("KZ_FRAMES"); return e ? fopen(e, "wb") : nullptr; }(); if (times) { fwrite(&now, 8, 1, times); fflush(times); } // KZ_FRAMES=file: the time of every flip in ns
    if (flip_count <= 3 || flip_count % 600 == 0 || (trace && flip_count % 50 == 0)) kz_log("gpu: flip %llu, %.2f us per draw, GPU %.2f ms per frame, buffer %08X, %u draws, %u clears, %u passes, %u batches; waits %llu (%llu us), surface loads %llu, copies to guest %llu, takeovers %llu, texture checks %llu, uploads %llu (%llu KB), write faults %llu, pipelines %llu (%llu stalls, %llu us)", flip_count, us_per_draw(), [] { static u64 n, f; double v = (stat_gpu_ns - n) / 1e6 / std::max<u64>(flip_count - f, 1); n = stat_gpu_ns; f = flip_count; return v; }(), offset, frame_stats.draws, frame_stats.clears, frame_stats.passes, frame_stats.batches, stat_waits, stat_wait_us, stat_surface_loads, stat_flushes, stat_takeovers, stat_texture_hashes, stat_texture_uploads, stat_texture_bytes >> 10, stat_write_faults.load(), stat_pipelines, stat_pipeline_stalls.load(), stat_pipeline_stall_us);
    if (flip_count % 600 == 0) kz_log("gpu: the end of %llu frames was set aside, %llu times needed early", aside_count, aside_early);
    if (flip_count % 600 == 0) { static u64 b[6]; double k = ((gcm_time_ns() - ns0) / 1e3) / (double)(gpu_ticks() - tsc0) / 600; kz_log("gpu: us per frame in draw(): indices %.0f, programs %.0f, targets %.0f, textures %.0f, vertices %.0f, state and pass %.0f", (part[0] - b[0]) * k, (part[1] - b[1]) * k, (part[2] - b[2]) * k, (part[3] - b[3]) * k, (part[4] - b[4]) * k, (part[5] - b[5]) * k); memcpy(b, part, sizeof b); }
    if (trace && flip_count % 50 == 0) { static u64 b[6]; double k = ((gcm_time_ns() - ns0) / 1e3) / (double)(gpu_ticks() - tsc0) / 50; kz_log("trace: us per frame in draw(): indices %.0f, programs %.0f, targets %.0f, textures %.0f, vertices %.0f, state and pass %.0f", (part[0] - b[0]) * k, (part[1] - b[1]) * k, (part[2] - b[2]) * k, (part[3] - b[3]) * k, (part[4] - b[4]) * k, (part[5] - b[5]) * k); memcpy(b, part, sizeof b); }
    frame_stats = {}; last_flip_ns = now; if (follow_settings && !aside_playing) { const PortSettings p = port_settings(); backend_size(p.width, p.height); follow_options(); }
}
void backend_report() {
    kz_log("gpu: %llu flips, %llu draws, %u validation errors, %llu pipelines, %llu stalls (%llu us), %llu waits for the GPU (%llu us), %llu surface copies to the guest, %llu read faults", flip_count, total_draws, vk_errors.load(), stat_pipelines, stat_pipeline_stalls.load(), stat_pipeline_stall_us, stat_waits, stat_wait_us, stat_flushes, stat_read_faults.load());
    kz_log("gpu: the end of %llu frames was set aside, %llu times needed early", aside_count, aside_early); for (auto& [w, n] : aside_why) kz_log("gpu:   %u times: %s", n, w.c_str());
    kz_log("gpu: %.2f us of queue-thread time per draw call on average, waits excluded", us_per_draw());
    std::string s; for (auto& n : TABLE) if (n.k == NOTED || n.k == EXPECT) for (u32 m = n.from; m <= n.to; m += 4) if (written[m >> 2]) { char b[160]; snprintf(b, sizeof b, "  %04X = %08X  %s%s\n", m, reg[m >> 2], n.what, n.k == EXPECT ? " (default)" : ""); s += b; if (n.to - n.from > 64) break; }
    if (!s.empty()) fprintf(stderr, "gpu: state that was recorded but changes nothing in this renderer:\n%s", s.c_str());
    pipeline_save();
}
static void set_size(u32 w, u32 h) { // w 0: 16:9
    if (!w) w = h * 16 / 9; if (h < 720 || h > 4320 || w < 1280 || w > 16384) kz_fatal(nullptr, "gpu: internal resolution %ux%u", w, h); const u32 a = std::gcd(w, 1280u), b = std::gcd(h, 720u); res_x = { w / a, 1280 / a }; res_y = { h / b, 720 / b }; }
static bool size_is(u32 w, u32 h) { return (u64)w * res_x.den == 1280ull * res_x.num && (u64)h * res_y.den == 720ull * res_y.num; } static bool size_differs() { const PortSettings p = port_settings(); return !size_is(p.width, p.height); }
void backend_size(u32 w, u32 h) { if (size_is(w, h)) return; surfaces_reset(); set_size(w, h); kz_log("gpu: internal resolution is now %ux%u", res_x.up(1280), res_y.up(720)); }
// MSAA, POST RESOLUTION and the effects that are off, from the settings (or for tests from KZ_MSAA = 0 original, 1 off, 2, 4, 8; KZ_POST_HEIGHT = 0, 720, 1080, 1440, 2160; KZ_FX_OFF = bits, gpu/post.h).
struct Options { u32 n, resolve, scale, off; bool operator==(const Options&) const = default; };
static Options wanted_options() {
    static const auto env = [](const char* n) { const char* e = getenv(n); return e ? atoi(e) : -1; }; static const int em = env("KZ_MSAA"), ep = env("KZ_POST_HEIGHT"), ef = env("KZ_FX_OFF"); const PortSettings p = follow_settings ? port_settings() : PortSettings{};
    const u32 m = em >= 0 ? em : p.msaa, ph = ep >= 0 ? ep : p.post_height, height = res_y.up(720); Options o{ 2, m == 0 ? 0u : m == 1 ? 2u : 1u, 1, ef >= 0 ? (u32)ef : p.fx_off };
    const VkPhysicalDeviceLimits& l = vk.props.limits; const u32 can = l.framebufferColorSampleCounts & l.framebufferDepthSampleCounts & l.framebufferStencilSampleCounts & l.sampledImageColorSampleCounts & l.sampledImageDepthSampleCounts & l.sampledImageStencilSampleCounts;
    for (u32 n = m; n > 2; n /= 2) if (can & n && vk.feat.sampleRateShading) { o.n = n; break; }
    if (ph) o.scale = std::max(1u, std::min(ph, height) / 360); else if (res_shape() != 1) o.scale = 2; /* ORIGINAL: with another shape than 16:9 the console's pictures are too coarse to keep a glow round (docs/POST.md) */ return o; // never larger than the picture itself
}
static Options now_options() { return { ms_n, ms_resolve, post_scale, post_off }; }
static bool options_differ() { return !(wanted_options() == now_options()); }
static void follow_options(bool first) {
    const Options o = wanted_options(), w = now_options(); if (o == w) return; if (!first && (o.n != w.n || o.scale != w.scale)) surfaces_reset(); ms_n = o.n; ms_resolve = o.resolve; post_scale = o.scale; post_off = o.off; surface_epoch++;
    kz_log("gpu: %u samples%s, post effects at %ux%u%s", ms_n, ms_resolve == 0 ? " with the console's filter" : ms_resolve == 2 ? ", one of them shown" : "", 640 * post_scale, 360 * post_scale, post_off ? ", some off" : ""); pipelines_for(ms_n, ms_resolve);
}
void backend_start(const VulkanOptions& o) {
    tsc0 = gpu_ticks(); ns0 = gcm_time_ns(); set_defaults(); set_size(o.width, o.height); batch_closing = closing; InitOptions io; io.window = o.window; io.validate = o.validate; vk_init(io); if (o.load_programs) { const char* p = getenv("KZ_PROGRAMS"); programs_load(p ? p : "gamedata/shaders/programs.bin"); }
    pipeline_init(o.cache_dir); follow_options(true); watch_init(surface_flush_page, surface_holds); if (const char* s = getenv("KZ_SHOT")) { shot_every = atoi(s); std::error_code ec; if (const char* d = getenv("KZ_SHOT_DIR")) shot_dir = d; std::filesystem::create_directories(shot_dir, ec); }
}
static void start() {
    auto on = [](const char* n) { const char* e = getenv(n); return e && *e && *e != '0'; }; VulkanOptions o; o.validate = on("KZ_VALIDATE"); o.window = !on("KZ_NO_WINDOW"); { const PortSettings p = port_settings(); o.width = p.width; o.height = p.height; } follow_settings = true;
    std::error_code ec; const char* own = getenv("KZ_GPU_CACHE"); std::string cd = own ? own : "userdata/gpu"; std::filesystem::create_directories(cd, ec); if (!ec) o.cache_dir = cd; backend_start(o);
}
}
const RsxBackend rsx_vulkan = { rsx::start, rsx::backend_method, rsx::backend_methods, rsx::backend_sync, rsx::backend_flip, rsx::backend_tick, rsx::backend_report, rsx::watch_discard, rsx::release, rsx::backend_aside_begin, rsx::backend_aside_play };
void rsx_report_wait(u32 ea) { rsx::report_wait(ea); }
