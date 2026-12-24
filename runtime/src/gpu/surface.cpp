// Render targets. See memory.h. Three representations exist:
//   guest memory: big-endian texels, the samples of a pixel side by side
//   texel image:  the same texels on the GPU, one per sample
//   native image: what Vulkan renders to, multisampled or depth
// Conversions run on the GPU; only the step to or from guest memory involves the CPU, and only reading back has to wait.
#include "memory.h"
#include "../rsx_backend.h"
#include "watch.h"
#include "post.h"
#include "../runtime.h"
#include "../gcm.h"
#include <algorithm>
#include <map>
#include <memory>
#include <string>

namespace rsx {
static void settle(u32 ea, u32 size); static Image* texel_storage(Surface* s); static Image* texel_image(Surface* s, bool stencil = true, u32 channels = 15); static void from_texel(Surface* s);
Ratio res_x, res_y; u32 post_scale = 1, ms_n = 2, ms_resolve = 0, surface_epoch = 1; u64 stat_flushes, stat_flush_bytes, stat_surface_loads;
static std::vector<std::unique_ptr<Surface>> all;
static VkSampler nearest() { static VkSampler s = [] { SamplerKey k; k.min = k.mag = 0; return sampler_get(k); }(); return s; }
static u32 swap_of(const Surface& s) { return s.bpp == 8 ? 2 : s.bpp == 16 ? 4 : s.bpp == 1 ? 0 : s.bpp; }
static VkFormat texel_format(const Surface& s) { return s.zfmt == 2 ? VK_FORMAT_B8G8R8A8_UNORM : s.zfmt == 1 ? VK_FORMAT_R16_UNORM : s.native->fmt; }

// KZ_GPU_PASSES: names for the conversions and copies of each surface
static u32 mark_ea; struct Mark { const char* name; u32 id; };
static Mark mark_of(const char* kind, const Image* d, u32 area) {
    if (!marks_on) return { kind, 1 }; static std::map<std::string, u32> ids; static std::map<std::string, std::string> keep; char b[96]; snprintf(b, sizeof b, "%s %08X %ux%u", kind, mark_ea, d->w, d->h);
    auto [i, fresh] = ids.emplace(b, 10000 + (u32)ids.size()); (void)area; return { i->first.c_str(), i->second };
}
// One full-screen triangle into a target, outside any render pass of the engine.
static void convert(Util u, Image* dst, Image* src, UtilPush push, bool depth_write, u32 stencil_bit, const VkRect2D* only = nullptr) { // only: the part of dst to do
    pass_end(); bool dz = dst->aspect & VK_IMAGE_ASPECT_DEPTH_BIT, sz = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT; VkImageLayout sl = sz ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    image_use(src, sl, false); image_use(dst, dz ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, true);
    TargetKey t; t.samples = (u16)dst->samples; if (dz) t.depth = (u16)(dst->fmt | (dst->general ? DEPTH_GENERAL : 0)); else t.color[0] = (u16)dst->fmt;
    if (sz && src->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) push.flags |= 1;
    VkRenderPass rp = render_pass(t); VkImageView v = image_view(dst, VK_IMAGE_VIEW_TYPE_2D, dst->fmt, dst->aspect, SW_ID, 0, 1); VkFramebuffer fb = framebuffer(rp, &v, 1, dst->w, dst->h); VkPipeline p = util_pipeline(u, t, 15, depth_write, stencil_bit);
    TexBind b[2]; u32 mask = 1; b[0] = { image_view(src, VK_IMAGE_VIEW_TYPE_2D, src->fmt, sz ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, SW_ID, 0, 1), nearest(), image_layout(src, sl), src->uid };
    if (sz && src->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { b[1] = b[0]; b[1].view = image_view(src, VK_IMAGE_VIEW_TYPE_2D, src->fmt, VK_IMAGE_ASPECT_STENCIL_BIT, SW_ID, 0, 1); mask = 3; }
    VkDescriptorSet set = texture_set(b, mask); const VkRect2D area{ { 0, 0 }, { dst->w, dst->h } }, part = only ? *only : area;
    static const char* const kinds[] = { "util 0", "util 1", "util 2", "util 3", "util 4", "util 5", "util 6", "util 7", "util 8", "util 9", "util 10", "util 11", "util 12", "util 13" }; if (trace) kz_log("trace: convert util %d for %08X into %ux%u part %u,%u %ux%u", (int)u, mark_ea, dst->w, dst->h, part.offset.x, part.offset.y, part.extent.width, part.extent.height); const Mark mk = mark_of(only ? "util partly" : kinds[std::min((u32)u, 13u)], dst, 0);
    cmd_fn([=](VkCommandBuffer cb) {
        VkRenderPassBeginInfo bi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; bi.renderPass = rp; bi.framebuffer = fb; bi.renderArea = area; vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport vp{ 0, 0, (float)area.extent.width, (float)area.extent.height, 0, 1 }; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &part); vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, SET_TEX, 1, &set, 0, nullptr); vkCmdPushConstants(cb, pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push); vkCmdDraw(cb, 3, 1, 0, 0); vkCmdEndRenderPass(cb); }, mk.name, mk.id);
}
static void blit(Image* s, VkRect2D a, Image* d, VkRect2D b, VkFilter f) {
    pass_end(); image_use(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); image_use(d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true); VkImage si = s->i, di = d->i; bool same = a.extent.width == b.extent.width && a.extent.height == b.extent.height; if (trace) kz_log("trace: %s near %08X into %ux%u: %ux%u to %ux%u", same ? "copy" : "blit", mark_ea, d->w, d->h, a.extent.width, a.extent.height, b.extent.width, b.extent.height); const Mark mk = mark_of(same ? "copy" : "blit", d, 0);
    cmd_fn([=](VkCommandBuffer cb) {
        if (same) { VkImageCopy c{}; c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.srcOffset = { a.offset.x, a.offset.y, 0 }; c.dstOffset = { b.offset.x, b.offset.y, 0 }; c.extent = { a.extent.width, a.extent.height, 1 }; vkCmdCopyImage(cb, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c); return; } // bit copy, also between formats
        VkImageBlit c{}; c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.srcOffsets[0] = { a.offset.x, a.offset.y, 0 }; c.srcOffsets[1] = { a.offset.x + (s32)a.extent.width, a.offset.y + (s32)a.extent.height, 1 }; c.dstOffsets[0] = { b.offset.x, b.offset.y, 0 }; c.dstOffsets[1] = { b.offset.x + (s32)b.extent.width, b.offset.y + (s32)b.extent.height, 1 };
        vkCmdBlitImage(cb, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c, f); }, mk.name, mk.id);
}
// Texels of the guest -> texels of the image. Samples of a pixel stay neighbours, so it is pixels that are scaled.
static u32 up_x(const Surface* s, u32 v) { return s->up_x(v / s->ax) * s->ax + v % s->ax; } static u32 up_y(const Surface* s, u32 v) { return s->up_y(v / s->ay) * s->ay + v % s->ay; }
static VkRect2D fine(const Surface* s, u32 x, u32 y, u32 w, u32 h) { u32 x0 = up_x(s, x), y0 = up_y(s, y); return { { (s32)x0, (s32)y0 }, { up_x(s, x + w) - x0, up_y(s, y + h) - y0 } }; }
static void resize(const Surface* s, Image* from, Image* to) { UtilPush p; p.ax = s->ax; p.ay = s->ay; p.color[0] = (float)(from->w / s->ax) / (float)(to->w / s->ax); p.color[1] = (float)(from->h / s->ay) / (float)(to->h / s->ay); convert(U_TEXEL_RESIZE, to, from, p, false, 0); }
static VkRect2D whole(const Image* i) { return { { 0, 0 }, { i->w, i->h } }; }
static Image* color_image(VkFormat f, u32 w, u32 h) { return image_create({ f, w, h, 1, 1, 1, 1, false, true, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT }); }

// Images for one conversion at a raised resolution: a few per frame, always of the same sizes.
static std::vector<Image*> spare;
static Image* temp_image(VkFormat f, u32 w, u32 h) { for (size_t k = 0; k < spare.size(); k++) if (Image* i = spare[k]; i->fmt == f && i->w == w && i->h == h) { spare.erase(spare.begin() + k); return i; } return color_image(f, w, h); }
static void temp_done(Image* i) { release_later([i] { if (spare.size() < 32) spare.push_back(i); else { framebuffers_drop(i); image_destroy_now(i); } }); }
static Image* texel_storage(Surface* s) {
    if (s->samples() == 1 && !s->zfmt) return s->native;
    if (!s->texel) s->texel = color_image(texel_format(*s), s->up_x(s->w) * s->ax, s->up_y(s->h) * s->ay);
    return s->texel;
}
static void texel_current(Surface* s) { s->channels = 0; s->texel_version = s->version; s->texel_depth = s->depth_version; s->dx0 = s->dy0 = ~0u; s->dx1 = s->dy1 = 0; } // nothing has changed since
static Image* texel_image(Surface* s, bool stencil, u32 channels) { // current contents, one texel per sample; stencil = false: that byte may be an old one; channels: those that matter
    const bool had = s->texel != nullptr && s->texel_version; Image* t = texel_storage(s); if (t == s->native || s->texel_version == s->version || (!stencil && had && s->zfmt && s->texel_depth == s->depth_version) || (had && !s->zfmt && !(s->channels & channels))) return t; // decals read the alpha of a surface whose colours they change
    UtilPush p; p.ax = s->ax; p.ay = s->ay; mark_ea = s->ea; if (!s->pick) p.flags |= 8;
    // The engine adds its lights one by one, each within a small rectangle, and reads depth (and what is lit so far) in between: 12 times a frame. Only what has changed is converted again.
    VkRect2D part{}, *only = nullptr; static const bool partly = [] { const char* e = getenv("KZ_PART_CONVERT"); return !e || *e != '0'; }();
    if (const u32 kx = t->w / s->native->w, ky = t->h / s->native->h; partly && had && s->dx1 <= s->native->w && s->dy1 <= s->native->h && kx * s->native->w == t->w && ky * s->native->h == t->h) {
        if (s->dx0 >= s->dx1 || s->dy0 >= s->dy1) { s->texel_version = s->version; return t; }
        part = { { (s32)(s->dx0 * kx), (s32)(s->dy0 * ky) }, { (s->dx1 - s->dx0) * kx, (s->dy1 - s->dy0) * ky } }; only = &part; }
    bool ms = s->samples() > 1; convert(!s->zfmt ? U_MS_TO_TEXEL : s->zfmt == 1 ? (ms ? U_MS_DEPTH16_TO_TEXEL : U_DEPTH16_TO_TEXEL) : ms ? U_MS_DEPTH_TO_TEXEL : U_DEPTH_TO_TEXEL, t, s->native, p, false, 0, only); texel_current(s); return t;
}
static void from_texel(Surface* s) { // texel image -> native image
    Image* t = texel_storage(s); if (t == s->native) return; mark_ea = s->ea;
    UtilPush p; p.ax = s->ax; p.ay = s->ay; p.flags |= s->native->samples << 8; if (s->zfmt == 1) p.flags |= 2; if (s->samples() > 1) p.flags |= 4;
    if (!s->zfmt) convert(U_TEXEL_TO_MS, s->native, t, p, false, 0);
    else {
        convert(U_TEXEL_TO_DEPTH, s->native, t, p, true, 0);
        if (s->native->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
            image_use(s->native, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true); VkImage i = s->native->i;
            cmd_fn([i](VkCommandBuffer cb) { VkClearDepthStencilValue z{}; VkImageSubresourceRange r{ VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1 }; vkCmdClearDepthStencilImage(cb, i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r); });
            for (int b = 0; b < 8; b++) { p.bit = 1 << b; convert(U_TEXEL_TO_STENCIL, s->native, t, p, false, 1u << b); }
        }
    }
    texel_current(s);
}

// ---- lookup
static std::atomic<u64> near_pages[1 << 14];                             // one bit per 4 KB page, never taken back
void surface_mark(u32 ea, u32 size) { for (u32 p = ea >> 12, e = (u32)(((u64)ea + size + 4095) >> 12); p < e; p++) near_pages[p >> 6].fetch_or(1ull << (p & 63), std::memory_order_relaxed); }
bool surface_near(u32 ea) { return near_pages[ea >> 18].load(std::memory_order_relaxed) >> (ea >> 12 & 63) & 1; }
Surface* surface_get(const SurfaceDesc& d) {
    Surface* old = nullptr;
    for (auto& s : all) if (s->ea == d.ea && s->pitch == d.pitch && s->bpp == d.bpp && s->zfmt == d.zfmt && s->ax == d.ax && s->ay == d.ay && s->swizzled == d.swizzled) { if (s->w >= d.w && s->h >= d.h && (!s->swizzled || (s->w == d.w && s->h == d.h))) { s->used = cur->id; return s.get(); } if (!s->swizzled) old = s.get(); }
    auto s = std::make_unique<Surface>(); s->ea = d.ea; s->pitch = d.pitch; s->ax = d.ax; s->ay = d.ay; s->bpp = d.bpp; s->zfmt = d.zfmt; s->swizzled = d.swizzled; s->w = std::max(d.w, old ? old->w : 0); s->h = std::max(d.h, old ? old->h : 0); s->used = cur->id;
    surface_mark(s->ea, s->size()); if (!d.zfmt && s->samples() == 1 && post_input(s->ea, s->w, s->h, s->bpp)) s->own = post_scale; ImageDesc i{ d.fmt, s->up_x(s->w), s->up_y(s->h), 1, 1, 1, ms_of(s->samples()), false, !d.zfmt, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (VkImageUsageFlags)(d.zfmt ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) };
    s->native = image_create(i); s->native->mutable_fmt = !d.zfmt; s->native->general = vk.depth_general && d.fmt == VK_FORMAT_D32_SFLOAT_S8_UINT; // image_layout in vk.h
    if (old) { // grown: go through guest memory, which is exact and happens once
        surfaces_flush(old->ea, old->size());
        for (auto& o : all) if (o.get() == old) { for (auto& c : old->crops) image_release(c.i); framebuffers_drop(old->native); if (old->texel) { framebuffers_drop(old->texel); image_release(old->texel); } image_release(old->native); o = std::move(s); surface_epoch++; return o.get(); }
    }
    kz_log("gpu: surface %08X pitch %u %ux%u, %u sample(s), %s, %u bytes per texel%s", s->ea, s->pitch, s->w, s->h, s->samples(), s->zfmt ? "depth" : "colour", s->bpp, s->swizzled ? ", swizzled" : "");
    all.push_back(std::move(s)); surface_epoch++; return all.back().get();
}
Surface* surface_find(u32 ea, u32 size) { for (auto& s : all) if (s->valid && s->ea == ea && s->size() >= size) return s.get(); return nullptr; }

// ---- guest memory -> surface
// Has the guest written to s since the GPU and the guest had the same contents? Changes are noticed by pages, and the first and last page usually belong
// to a neighbour as well, which the engine writes every frame. Of those two the bytes of s are kept and compared.
static void remember(Surface* s) {
    if (++s->rounds % 128 == 0) watch_cool(s->ea, s->size()); // what was written all the time in the menu may be left alone in the game
    bool hot; s->sum = watch_sum(s->ea, s->size(), true, hot); const u32 a = (s->ea + WATCH_PAGE_MASK) & ~WATCH_PAGE_MASK, e = (s->ea + s->size()) & ~WATCH_PAGE_MASK; s->edges.clear(); if (a >= e) return;
    s->inner = watch_sum(a, e - a, false, hot); s->edges.assign(guest(s->ea), guest(s->ea) + (a - s->ea)); s->edges.insert(s->edges.end(), guest(e), guest(e) + (s->ea + s->size() - e));
}
static bool unchanged(Surface* s) {
    bool hot; if (watch_sum(s->ea, s->size(), false, hot) == s->sum && !hot) return true;
    const u32 a = (s->ea + WATCH_PAGE_MASK) & ~WATCH_PAGE_MASK, e = (s->ea + s->size()) & ~WATCH_PAGE_MASK, head = a - s->ea, tail = s->ea + s->size() - e; if (a >= e || s->edges.size() != head + tail || watch_sum(a, e - a, false, hot) != s->inner || hot) return false;
    if ((head && watch_is_gpu_owned(s->ea, head)) || (tail && watch_is_gpu_owned(e, tail))) return false;
    return !memcmp(guest(s->ea), s->edges.data(), head) && !memcmp(guest(e), s->edges.data() + head, tail);
}
bool conv_log(); void conv_note(const char* kind, bool swizzled, u32 w, u32 h, u32 bpp, u64 ns); // texture.cpp, KZ_CONV_LOG
// around: other surfaces hold part of s and are put over it next (surface_prepare). Memory has old texels there, and fetching the newest from the GPU first would hold up the frame.
static void load(Surface* s, bool around = false) {
    if (trace) kz_log("trace: load %08X %ux%u x%u pitch %u bpp %u", s->ea, s->w, s->h, s->samples(), s->pitch, s->bpp);
    u32 tw = s->w * s->ax, th = s->h * s->ay, row = tw * s->bpp; if (!around) { guest_read(s->ea, s->size()); remember(s); }
    ring_room((u64)row * th + 64, 0); RingPtr r = ring_alloc(row * th, 16); const u64 t0 = conv_log() ? gcm_time_ns() : 0; auto copy = [&] { copy_texels(r.p, row, guest(s->ea), s->pitch, tw, th, s->bpp, swap_of(*s), s->swizzled, false); }; if (around) watch_peek(s->ea, s->size(), copy); else copy(); if (t0) conv_note("surface load", s->swizzled, tw, th, s->bpp, gcm_time_ns() - t0);
    pass_end(); Image* t = texel_storage(s), * at = t; if (s->scaled()) at = temp_image(t->fmt, tw, th);
    image_use(at, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true); VkImage i = at->i; VkBufferImageCopy c{}; c.bufferOffset = r.off; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { tw, th, 1 };
    cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyBufferToImage(cb, ring.b, i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c); });
    if (at != t) { resize(s, at, t); temp_done(at); }
    from_texel(s); s->version++; texel_current(s); stat_surface_loads++;
}
// Where two surfaces with the same pitch and texel size overlap, in texels of each. False when they do not line up.
static bool common(const Surface& a, const Surface& b, Surface::Rect& ra, Surface::Rect& rb) {
    if (a.pitch != b.pitch || a.bpp != b.bpp || a.swizzled || b.swizzled) return false;
    if (b.ea < a.ea) return common(b, a, rb, ra);
    u32 d = b.ea - a.ea, x = d % a.pitch, y = d / a.pitch; if (x % a.bpp) return false;
    x /= a.bpp; u32 aw = a.w * a.ax, ah = a.h * a.ay, bw = b.w * b.ax, bh = b.h * b.ay; if (x + bw > a.pitch / a.bpp) return false; // b wraps around the row
    u32 w = x < aw ? std::min(aw - x, bw) : 0, h = y < ah ? std::min(ah - y, bh) : 0; ra = { x, y, w, h }; rb = { 0, 0, w, h }; return true;
}
static bool whole_surface(const Surface& s, const Surface::Rect& r) { return !r.x && !r.y && r.w == s.w * s.ax && r.h == s.h * s.ay; }
static u64 stamps; u64 stat_takeovers;
void surface_prepare(Surface* s, bool overwrite) {
    s->used = cur->id; if (s->pending) { if (trace) kz_log("trace: %08X is drawn to while its copy is under way", s->ea); batch_wait(s->pending); } // the guest gets what was drawn before, not what comes now
    if (s->valid && s->owned && s->lost.empty()) return;
    settle(s->ea, s->size()); const bool refill = s->valid && s->owned; // s holds the newest texels except where others have taken some: only those come back, never what older surfaces still hold
    struct Other { Surface* o; Surface::Rect there, here; }; std::vector<Other> others; bool covered = false; // covered: one of them holds all of s
    for (bool again = true; again;) {
        again = false; others.clear(); covered = false;
        for (auto& o : all) if (o.get() != s && o->owned && o->overlaps(s->ea, s->size())) {
            Other x{ o.get() }; if (common(*s, *o, x.here, x.there)) { others.push_back(x); bool intact = true; for (auto& l : o->lost) intact &= l.x >= x.there.x + x.there.w || x.there.x >= l.x + l.w || l.y >= x.there.y + x.there.h || x.there.y >= l.y + l.h; covered |= whole_surface(*s, x.here) && intact; continue; }
            static u32 n; if (++n <= 8 || n % 1000 == 0) kz_log("gpu: surface %08X (pitch %u, %u bytes per texel) replaces %08X (pitch %u, %u bytes per texel) in the same memory; copied back to the guest first, time %u", s->ea, s->pitch, s->bpp, o->ea, o->pitch, o->bpp, n);
            surfaces_flush(o->ea, o->size()); again = true; break; } // may have flushed more than this one
    }
    if (!overwrite) {
        if (refill) std::erase_if(others, [&](auto& x) { return x.o->stamp < s->stamp; });
        bool stale = !refill && (!s->valid || (!s->owned && !unchanged(s)));
        if (stale && !covered) { // the pause menu's blurred backdrop: ten small pictures one over the other, 11 trips to memory and back in each frame
            static const bool can = [] { const char* e = getenv("KZ_LOAD_AROUND"); return !e || *e != '0'; }(); bool around = can && !others.empty() && !s->zfmt && !s->swizzled && !rsx_capturing(); for (auto& x : others) around &= !x.o->zfmt;
            load(s, around); if (!around) others.clear(); } // without it everything comes back to the guest first
        std::sort(others.begin(), others.end(), [](auto& a, auto& b) { return a.o->stamp < b.o->stamp; }); bool any = false;
        static const bool straight = [] { const char* e = getenv("KZ_STRAIGHT"); return !e || *e != '0'; }();
        // Two samples on one side, one on the other: the texels go straight from image to image. With old contents of s in place only the shared rectangle is written.
        bool direct = straight && !s->zfmt && !others.empty(); for (auto& x : others) direct &= !x.o->zfmt && x.o->native->fmt == s->native->fmt && x.o->samples() * s->samples() == 2 && x.o->ax <= 2 && s->ax <= 2 && !(x.here.x % s->ax) && !(x.there.x % x.o->ax) && !(x.here.w % 2);
        if (direct) {
            for (auto& x : others) if (x.here.w && x.here.h) {
                UtilPush p; p.ax = 2; p.ay = 1; const bool to_ms = s->samples() == 2; p.flags |= to_ms ? (s32)s->native->samples << 8 : 8; VkRect2D a = fine(x.o, x.there.x, x.there.y, x.there.w, x.there.h), b = fine(s, x.here.x, x.here.y, x.here.w, x.here.h); mark_ea = s->ea; stat_takeovers++; // in texels of the images
                if (to_ms) { b.offset.x /= 2; b.extent.width /= 2; } p.color[0] = (float)(a.offset.x - b.offset.x * (to_ms ? 2 : 1)); p.color[1] = (float)(a.offset.y - b.offset.y);
                convert(to_ms ? U_TEXEL_TO_MS : U_MS_TO_TEXEL, s->native, x.o->native, p, false, 0, &b); any = true; }
            if (any) { s->version++; s->depth_version++; if (s->samples() == 1) texel_current(s); else { s->channels = 15; s->dx0 = s->dy0 = 0; s->dx1 = s->dy1 = ~0u; } } any = false; }
        else for (auto& x : others) if (x.here.w && x.here.h) {
            if (trace) kz_log("trace: %08X %ux%u x%u takes %ux%u texels at %u,%u from %08X %ux%u x%u", s->ea, s->w, s->h, s->samples(), x.here.w, x.here.h, x.there.x, x.there.y, x.o->ea, x.o->w, x.o->h, x.o->samples());
            Image* from = texel_image(x.o), * to = any || covered ? texel_storage(s) : texel_image(s); any = true; stat_takeovers++; mark_ea = s->ea;
            blit(from, fine(x.o, x.there.x, x.there.y, x.there.w, x.there.h), to, fine(s, x.here.x, x.here.y, x.here.w, x.here.h), VK_FILTER_NEAREST);
        }
        if (any) { from_texel(s); s->version++; texel_current(s); }
    }
    for (auto& x : others) if (x.there.w && x.there.h) { if (whole_surface(*x.o, x.there)) { x.o->owned = x.o->valid = false; x.o->lost.clear(); } else x.o->lost.push_back(x.there); s->owned = false; }
    s->lost.clear(); s->stamp = ++stamps; surface_epoch++; s->valid = true;
    if (!others.empty()) surface_written(s);
}
// The pictures for the post effects begin and end inside pages with other things in them, shader programs above all. While the effects run on the GPU nobody reads these pictures in memory, so those
// two pages stay open: closed, each look at a program beside them brought the whole picture back and held up the thread that asked.
static bool for_post(const Surface& s) { return post_on_gpu && !post_check && s.ea < 0xC0000000 && s.bpp == 4 && !s.zfmt && ((s.w == 640 && s.h == 360) || (s.w == 320 && s.h == 180)); }
static void own_pages(const Surface& s) { if (!for_post(s)) return watch_gpu_owned(s.ea, s.size()); const u32 a = (s.ea + WATCH_PAGE_MASK) & ~WATCH_PAGE_MASK, e = (s.ea + s.size()) & ~WATCH_PAGE_MASK; if (a < e) watch_gpu_owned(a, e - a); }
u32 surface_gap(u32 ea, u32 n) { for (auto& s : all) if (s->owned && for_post(*s) && s->ea > ea && s->ea - ea < n) n = s->ea - ea; return n; }
void surface_written(Surface* s, const VkRect2D* a, bool stencil_only, u32 channels) {
    s->version++; s->channels |= channels; if (!stencil_only) s->depth_version++; if (!a) { s->dx0 = s->dy0 = 0; s->dx1 = s->dy1 = ~0u; } else if (a->extent.width && a->extent.height) { s->dx0 = std::min(s->dx0, (u32)a->offset.x); s->dy0 = std::min(s->dy0, (u32)a->offset.y); s->dx1 = std::max(s->dx1, a->offset.x + a->extent.width); s->dy1 = std::max(s->dy1, a->offset.y + a->extent.height); }
    if (s->owned) return; s->stamp = ++stamps; own_pages(*s); s->owned = true; surface_epoch++; }

// ---- surface -> guest memory
struct Readback { Buffer b; bool busy = false; }; static std::vector<std::unique_ptr<Readback>> readbacks;
static Readback* readback_take(u32 size) {
    for (auto& r : readbacks) if (!r->busy && r->b.size >= size) { r->busy = true; return r.get(); }
    readbacks.push_back(std::make_unique<Readback>()); auto* r = readbacks.back().get(); r->b = buffer_create(std::max(size, 4u << 20), VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true); r->busy = true; return r;
}
// Records the copies; what is left to do when the batch has finished is returned.
static std::function<void()> flush_record(std::vector<Surface*> list) {
    u32 total = 0; std::vector<u32> at; for (Surface* s : list) { at.push_back(total); total += (s->w * s->ax * s->bpp * s->h * s->ay + 63) & ~63u; }
    Readback* rb = readback_take(total);
    for (u32 k = 0; k < list.size(); k++) {
        Surface* s = list[k]; u32 tw = s->w * s->ax, th = s->h * s->ay; Image* t = texel_image(s), * from = t; if (s->scaled()) { from = temp_image(t->fmt, tw, th); resize(s, t, from); }
        pass_end(); image_use(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); VkImage i = from->i; VkBuffer b = rb->b.b; VkBufferImageCopy c{}; c.bufferOffset = at[k]; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { tw, th, 1 };
        cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyImageToBuffer(cb, i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &c); }); if (from != t) temp_done(from);
        s->pending = cur->id;
    }
    cmd_fn([](VkCommandBuffer cb) { VkMemoryBarrier m{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; m.dstAccessMask = VK_ACCESS_HOST_READ_BIT; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, nullptr, 0, nullptr); });
    return [list = std::move(list), at = std::move(at), rb] {
        timeline("copy starts", (u32)list.size(), list.empty() ? 0 : list[0]->ea);
        for (u32 k = 0; k < list.size(); k++) { // oldest first
            Surface* s = list[k]; u32 tw = s->w * s->ax, th = s->h * s->ay, row = tw * s->bpp; watch_write_begin(s->ea, s->size()); const u64 t0 = conv_log() ? gcm_time_ns() : 0; copy_texels(rb->b.mem.map + at[k], row, guest(s->ea), s->pitch, tw, th, s->bpp, swap_of(*s), s->swizzled, true); if (t0) conv_note("copy to guest", s->swizzled, tw, th, s->bpp, gcm_time_ns() - t0); stat_flushes++; stat_flush_bytes += s->size();
        }
        for (Surface* s : list) { remember(s); /* protects the pages against writing, except those written all the time */ s->owned = false; s->pending = 0; if (!s->lost.empty()) { s->lost.clear(); s->valid = false; } }
        // The pages are open again. Where a surface that was not part of this shares one, it must stay closed: its newest texels are still on the GPU.
        for (auto& o : all) if (o->owned) for (Surface* s : list) if ((o->ea >> WATCH_PAGE_SHIFT) <= (u32)(((u64)s->ea + s->size() - 1) >> WATCH_PAGE_SHIFT) && (s->ea >> WATCH_PAGE_SHIFT) <= (u32)(((u64)o->ea + o->size() - 1) >> WATCH_PAGE_SHIFT)) { own_pages(*o); break; }
        watch_wake(); rb->busy = false; surface_epoch++; timeline("copy done");
    };
}
extern bool trace;
static void settle(u32 ea, u32 size) { for (bool again = true; again;) { again = false; for (auto& s : all) if (s->pending && s->overlaps(ea, size)) { if (trace) kz_log("trace: wait for the copy of %08X under way", s->ea); batch_wait(s->pending); again = true; break; } } } // let copies already under way arrive
// Surfaces that share memory go back together, oldest first, so that the newest texels win.
static void grow_group(std::vector<Surface*>& l) {
    for (size_t i = 0; i < l.size(); i++) for (auto& o : all) if (o->owned && o->overlaps(l[i]->ea, l[i]->size()) && std::find(l.begin(), l.end(), o.get()) == l.end()) l.push_back(o.get());
    std::sort(l.begin(), l.end(), [](Surface* a, Surface* b) { return a->stamp < b->stamp; });
}
bool trace = [] { const char* e = getenv("KZ_GPU_TRACE"); return e && *e == '1'; }();
void surfaces_flush(u32 ea, u32 size, const char* why) {
    settle(ea, size); std::vector<Surface*> l; for (auto& s : all) if (s->owned && s->overlaps(ea, size)) l.push_back(s.get());
    if (l.empty()) return;
    if (trace) for (Surface* s : l) kz_log("trace: flush %08X %ux%u x%u bpp %u because of %s at %08X+%X", s->ea, s->w, s->h, s->samples(), s->bpp, why, ea, size);
    grow_group(l); for (Surface* s : l) if (s->pending) { surfaces_flush(s->ea, s->size()); return surfaces_flush(ea, size); }
    auto done = flush_record(l); batch_wait(cur->id); done();
}
bool surface_holds(u32 ea) { for (auto& s : all) if (s->owned && ea >= s->ea && ea - s->ea < s->size() && (s->swizzled || (ea - s->ea) % s->pitch < s->w * s->ax * s->bpp)) return true; return false; }
void surfaces_flush_pages(u32 ea, u32 size, const char* why) { u32 a = ea & ~WATCH_PAGE_MASK; surfaces_flush(a, (u32)((((u64)ea + size + WATCH_PAGE_MASK) & ~(u64)WATCH_PAGE_MASK) - a), why); }
void surface_flush_page(u32 ea) {
    const u32 page = ea & ~WATCH_PAGE_MASK;
    for (auto& s : all) if (s->owned && s->overlaps(page, WATCH_PAGE_SIZE)) { s->guest_reads++; static u32 n; if (++n <= 10 || n % 1000 == 0) kz_log("gpu: the guest reads surface %08X at %08X (time %u)", s->ea, ea, n); }
    // The asking thread sleeps until the copy has arrived; the queue goes on.
    std::vector<Surface*> l; for (auto& s : all) if (s->owned && !s->pending && s->overlaps(page, WATCH_PAGE_SIZE)) l.push_back(s.get());
    if (!l.empty()) { grow_group(l); bool mixed = false; for (Surface* s : l) mixed |= s->pending != 0; if (mixed) return surfaces_flush(page, WATCH_PAGE_SIZE, "guest access"); if (trace) kz_log("trace: guest access at %08X", ea); cur->done.push_back(flush_record(l)); }
    for (auto& s : all) if (s->pending == cur->id) { batch_submit(); break; }
}
std::function<void()>* surfaces_flush_auto() {
    std::vector<Surface*> l; // The pictures for the post effects: the SPUs read them while a level begins, but the effects run on the GPU, so nobody reads them in memory then. A frame that goes to the SPUs after all fetches them by its faults.
    for (auto& s : all) if (s->owned && s->guest_reads >= 2 && !s->pending && !for_post(*s)) l.push_back(s.get());
    if (l.empty()) return nullptr;
    grow_group(l); for (Surface* s : l) if (s->pending) return nullptr; // shares memory with one that is under way: a fault will fetch it if needed
    static std::vector<std::unique_ptr<std::function<void()>>> hooks; hooks.push_back(std::make_unique<std::function<void()>>()); auto* h = hooks.back().get();
    cur->done.push_back([done = flush_record(l), h] { done(); (*h)(); std::erase_if(hooks, [&](auto& p) { return p.get() == h; }); }); return h;
}

void surfaces_reset() {
    pass_end(); for (bool again = true; again;) { again = false; for (auto& s : all) if (s->owned) { surfaces_flush(s->ea, s->size(), "new resolution"); again = true; break; } }
    batch_wait(cur->id); for (auto& s : all) { for (auto& c : s->crops) image_release(c.i); framebuffers_drop(s->native); if (s->texel) { framebuffers_drop(s->texel); image_release(s->texel); } image_release(s->native); }
    all.clear(); surface_epoch++;
}

// ---- surface as texture
bool surface_textures(const TexDesc& d, Surface* const* bound, u32 nb, Image*& image, Surface*& from, bool stencil, u32 channels, u8* direct) { // direct: in: the program reads single samples and could take them from a multisampled colour (1) or depth (2) image; out: image is that one
    const u8 may = direct ? *direct : 0; if (direct) *direct = 0; if (!surface_near(d.ea)) return false; u32 n = 0; Surface* s = nullptr; const Format* f = format_of(d.fmt);
    for (auto& o : all) if (o->valid && d.ea >= o->ea && d.ea < (u64)o->ea + o->size()) { if (!n) n = tex_size(d); if (o->owned || d.ea == o->ea) { if (!s || (o->owned && (!s->owned || o->stamp > s->stamp))) s = o.get(); } }
    if (!s) return false;
    // Prefer a surface of exactly this shape when a newer one only overlaps part of it: the parts are put together again on the GPU.
    for (auto& o : all) if (o->owned && o.get() != s && o->ea == d.ea && d.linear && o->pitch == d.pitch && o->w * o->ax == d.w && o->h * o->ay == d.h && !(s->ea == d.ea && s->w * s->ax == d.w && s->h * s->ay == d.h)) s = o.get();
    auto missing = [&] { // does the texture touch texels that other surfaces have taken?
        if (!s->owned || s->lost.empty()) return false; if (!d.linear || d.pitch != s->pitch || f->block_bytes != s->bpp || f->block_dim != 1) return true;
        u32 off = d.ea - s->ea, x = off % s->pitch / s->bpp, y = off / s->pitch; for (auto& l : s->lost) if (x < l.x + l.w && l.x < x + d.w && y < l.y + l.h && l.y < y + d.h) return true; return false; };
    if (missing()) { bool is_target = false; for (u32 k = 0; k < nb; k++) is_target |= bound[k] == s; if (!is_target) surface_prepare(s, false); }
    if (!s->owned && !unchanged(s)) return false; // the guest has changed it: an ordinary texture
    u32 off = d.ea - s->ea, x = 0, y = 0, tw = s->w * s->ax, th = s->h * s->ay; bool fits = d.levels == 1 && !d.cube && d.d == 1 && f->block_dim == 1 && f->block_bytes == s->bpp && !f->rotate && (d.linear != 0) != s->swizzled;
    if (d.linear) { fits = fits && (d.pitch == s->pitch || d.h == 1); if (fits) { y = off / s->pitch; x = off % s->pitch / s->bpp; } } else fits = fits && !off && d.w == tw && d.h == th;
    if (fits && (x + d.w > tw || y + d.h > th)) fits = false;
    if (fits && f->depth && !(s->zfmt == (s->bpp == 2 ? 1 : 2) && s->samples() == 1)) fits = false;
    if (!fits) {
        if (!s->owned) return false;
        static u32 k; if (++k <= 20 || k % 1000 == 0) kz_log("gpu: texture %08X %ux%u pitch %u format %02X does not match surface %08X %ux%u pitch %u: copied through guest memory (time %u)", d.ea, d.w, d.h, d.pitch, d.fmt, s->ea, tw, th, s->pitch, k);
        surfaces_flush(d.ea, n, "texture"); return false;
    }
    from = s; s->used = cur->id; bool is_bound = false; for (u32 k = 0; k < nb; k++) is_bound |= bound[k] == s;
    bool exact = !x && !y && d.w == tw && d.h == th; const VkRect2D at = fine(s, x, y, d.w, d.h);
    if (f->depth) { // comparison needs a real depth image
        if (exact && !is_bound) { pass_end(); image_use(image = s->native, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, false); return true; }
        Surface::Crop* c = nullptr; for (auto& q : s->crops) if (q.x == x && q.y == y && q.w == d.w && q.h == d.h && q.i->fmt == s->native->fmt) c = &q; // a copy, kept until the surface changes
        if (!c) { s->crops.push_back({ x, y, d.w, d.h, 0, image_create({ s->native->fmt, at.extent.width, at.extent.height, 1, 1, 1, 1, false, false, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT }) }); c = &s->crops.back(); }
        if (c->version != s->version) {
            c->version = s->version; pass_end(); image_use(s->native, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); image_use(c->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true); VkImage a = s->native->i, b = c->i->i; VkImageCopy r{}; r.srcSubresource = r.dstSubresource = { s->native->aspect, 0, 0, 1 }; r.srcOffset = { at.offset.x, at.offset.y, 0 }; r.extent = { at.extent.width, at.extent.height, 1 };
            cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyImage(cb, a, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r); });
        }
        if (c->i->layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) { pass_end(); image_use(c->i, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, false); } c->i->last_batch = cur->id; image = c->i; return true;
    }
    if (may & (s->zfmt ? 2 : 1) && exact && s->samples() == 2 && s->ax == 2 && (s->zfmt ? s->zfmt == 2 && !stencil && s->native->fmt == VK_FORMAT_D24_UNORM_S8_UINT : !is_bound)) {
        const VkImageLayout l = s->zfmt ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; if (s->native->layout != l) { pass_end(); image_use(s->native, l, false); }
        s->native->last_batch = cur->id; image = s->native; *direct = may; return true; }
    if (ms_n > 2 && s->samples() == 2 && !s->zfmt) if (const bool pick = d.fmt != 0x85; pick != s->pick) { s->pick = pick; s->texel_version = 0; }
    Image* t = texel_image(s, stencil, channels); if (exact && !(is_bound && t == s->native)) { if (t->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) { pass_end(); image_use(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false); } t->last_batch = cur->id; image = t; return true; }
    // a part of a surface, or a surface that is being drawn to: take a copy, kept until the surface changes
    for (auto& c : s->crops) if (c.x == x && c.y == y && c.w == d.w && c.h == d.h && c.i->fmt == t->fmt) {
        if (c.version != s->version) { blit(t, at, c.i, whole(c.i), VK_FILTER_NEAREST); c.version = s->version; }
        if (c.i->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) { pass_end(); image_use(c.i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false); } c.i->last_batch = cur->id; image = c.i; return true; }
    s->crops.push_back({ x, y, d.w, d.h, 0, color_image(t->fmt, at.extent.width, at.extent.height) }); if (direct) *direct = may; return surface_textures(d, bound, nb, image, from, stencil, channels, direct);
}
// Kept with the crops, which go when the surface goes: x ~0 marks it, y is the image it copies, w the format.
Image* surface_alias(Surface* s, Image* i, VkFormat f) {
    Surface::Crop* c = nullptr; for (auto& q : s->crops) if (q.x == ~0u && q.y == i->uid && q.w == (u32)f) c = &q;
    if (c && (c->i->w != i->w || c->i->h != i->h)) { image_release(c->i); c->i = nullptr; }
    if (!c) { s->crops.push_back({ ~0u, i->uid, (u32)f, 0, 0, nullptr }); c = &s->crops.back(); }
    if (!c->i) { c->i = image_create({ f, i->w, i->h, 1, 1, 1, 1, false, false, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT }); c->version = 0; }
    if (c->version != s->version) { mark_ea = s->ea; blit(i, whole(i), c->i, whole(c->i), VK_FILTER_NEAREST); c->version = s->version; }
    if (c->i->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) { pass_end(); image_use(c->i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false); } c->i->last_batch = cur->id; return c->i;
}
bool surface_copy(Surface* s, u32 sx, u32 sy, u32 sw, u32 sh, Surface* d, u32 dx, u32 dy, u32 dw, u32 dh, bool linear) {
    if (s == d || s->bpp != d->bpp || d->samples() != 1 || d->zfmt || sx + sw > s->w * s->ax || sy + sh > s->h * s->ay || dx + dw > d->w || dy + dh > d->h) return false;
    surface_prepare(d, !dx && !dy && dw == d->w && dh == d->h); Image* t = texel_image(s); if (t->fmt != d->native->fmt && (sw != dw || sh != dh)) return false;
    blit(t, fine(s, sx, sy, sw, sh), d->native, fine(d, dx, dy, dw, dh), linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST); surface_written(d); return true;
}

Image* surface_own_image(u32 ea, u32 w, u32 h, u32 scale) {
    if (!surface_to_buffer(ea, w * 4, h, VK_NULL_HANDLE, 0, scale, true)) return nullptr;
    Surface* s = surface_find(ea, w * 4 * h);
    if (!s || s->w != w || s->h != h || scale < 2) return nullptr;
    s->used = cur->id;
    return s->native;
}
bool surface_to_buffer(u32 ea, u32 pitch, u32 h, VkBuffer b, VkDeviceSize at, u32 scale, bool ask) {
    Surface* s = surface_find(ea, pitch * h); if (!s || (!s->owned && !post_check) || !s->lost.empty() || s->bpp != 4 || s->zfmt || s->swizzled || s->pitch != pitch || s->w * s->ax * 4 != pitch || s->h * s->ay < h) return false;
    if (scale > 1) { // drawn at that size already
        if (s->own != scale || s->samples() != 1) return false; if (ask) return true; s->used = cur->id; pass_end(); image_use(s->native, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); VkImage i = s->native->i; VkBufferImageCopy c{}; c.bufferOffset = at; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { s->w * scale, h * scale, 1 };
        cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyImageToBuffer(cb, i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &c); }); return true; }
    if (ask) return true; s->used = cur->id; Image* t = texel_image(s), * from = t; if (s->scaled()) { from = temp_image(t->fmt, s->w * s->ax, s->h * s->ay); resize(s, t, from); }
    pass_end(); image_use(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); VkImage i = from->i; VkBufferImageCopy c{}; c.bufferOffset = at; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { pitch / 4, h, 1 };
    cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyImageToBuffer(cb, i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &c); }); if (from != t) temp_done(from); return true;
}

// ---- reading images, for tests and pictures
std::vector<u8> image_read(Image* i, u32 bpp) {
    Buffer b = buffer_create((u64)i->w * i->h * bpp, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true); pass_end(); image_use(i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); VkImage h = i->i; VkBufferImageCopy c{}; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { i->w, i->h, 1 };
    cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyImageToBuffer(cb, h, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.b, 1, &c); VkMemoryBarrier m{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; m.dstAccessMask = VK_ACCESS_HOST_READ_BIT; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, nullptr, 0, nullptr); });
    batch_wait(cur->id); std::vector<u8> r(b.mem.map, b.mem.map + (size_t)i->w * i->h * bpp); buffer_destroy(b); return r;
}
void surfaces_to_files(const std::string& prefix) {
    for (auto& s : all) if (s->valid && s->bpp == 4 && !s->zfmt && !s->swizzled && s->w * s->ax >= 320) { char n[64]; snprintf(n, sizeof n, "_%08X_%ux%u_x%u.bmp", s->ea, s->w, s->h, s->samples()); image_to_bmp(texel_image(s.get()), (prefix + n).c_str()); }
}
void image_to_bmp(Image* i, const char* path) {
    std::vector<u8> d = image_read(i, 4); FILE* f = fopen(path, "wb"); if (!f) { kz_log("gpu: cannot write %s", path); return; } u32 n = (u32)d.size(), h[13] = { 54 + n, 0, 54, 40, i->w, (u32)-(s32)i->h, 1 | 32 << 16, 0, n, 2835, 2835, 0, 0 };
    for (u32 k = 3; k < n; k += 4) d[k] = 255;
    fwrite("BM", 1, 2, f); fwrite(h, 4, 13, f); fwrite(d.data(), 1, n, f); fclose(f); kz_log("gpu: wrote %s (%ux%u)", path, i->w, i->h);
}
}
