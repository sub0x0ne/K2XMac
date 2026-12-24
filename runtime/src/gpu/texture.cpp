#include "icons.h"
#include "memory.h"
#include "watch.h"
#include "../runtime.h"
#include "../rsx_backend.h"
#include <algorithm>
#include <array>
#include <unordered_map>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <cstdio>
#include "../gcm.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace rsx {
u32 guest_tick = 1, texture_epoch = 1; u64 stat_texture_hashes, stat_texture_uploads, stat_texture_bytes;
u8* guest(u32 ea) { return g_mem + ea; }

// Channel sources are given as Vulkan components after upload. A = 0 and so on follow the RSX remap order A, R, G, B.
static const struct { u8 code; Format f; } FORMATS[] = {
    { 0x81, { VK_FORMAT_R8_UNORM, VK_FORMAT_UNDEFINED, 1, 1, 0, SW_R, SW_R, SW_R, SW_R } },                                                  // B8
    { 0x82, { VK_FORMAT_A1R5G5B5_UNORM_PACK16, VK_FORMAT_UNDEFINED, 2, 1, 2, SW_A, SW_R, SW_G, SW_B } },
    { 0x83, { VK_FORMAT_B4G4R4A4_UNORM_PACK16, VK_FORMAT_UNDEFINED, 2, 1, 2, SW_A, SW_B, SW_G, SW_R, 12 } },                                 // ARGB rotated to RGBA, read as BGRA
    { 0x84, { VK_FORMAT_R5G6B5_UNORM_PACK16, VK_FORMAT_UNDEFINED, 2, 1, 2, SW_1, SW_R, SW_G, SW_B } },
    { 0x85, { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, 4, 1, 4, SW_A, SW_R, SW_G, SW_B } },
    { 0x86, { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8, 4, 0, SW_A, SW_R, SW_G, SW_B } },
    { 0x87, { VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC2_SRGB_BLOCK, 16, 4, 0, SW_A, SW_R, SW_G, SW_B } },
    { 0x88, { VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK, 16, 4, 0, SW_A, SW_R, SW_G, SW_B } },
    { 0x8B, { VK_FORMAT_R8G8_UNORM, VK_FORMAT_UNDEFINED, 2, 1, 2, SW_G, SW_R, SW_G, SW_R } },                                                // G8B8: B in the low byte
    { 0x90, { VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_UNDEFINED, 4, 1, 4, SW_R, SW_R, SW_R, SW_R, 0, true } },                                // DEPTH24_D8
    { 0x92, { VK_FORMAT_D16_UNORM, VK_FORMAT_UNDEFINED, 2, 1, 2, SW_R, SW_R, SW_R, SW_R, 0, true } },                                        // DEPTH16
    { 0x94, { VK_FORMAT_R16_UNORM, VK_FORMAT_UNDEFINED, 2, 1, 2, SW_1, SW_R, SW_1, SW_R } },                                                 // X16
    { 0x95, { VK_FORMAT_R16G16_UNORM, VK_FORMAT_UNDEFINED, 4, 1, 4, SW_G, SW_R, SW_G, SW_R } },                                              // Y16_X16
    { 0x97, { VK_FORMAT_A1R5G5B5_UNORM_PACK16, VK_FORMAT_UNDEFINED, 2, 1, 2, SW_A, SW_R, SW_G, SW_B, 1 } },                                  // R5G5B5A1
    { 0x9A, { VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED, 8, 1, 2, SW_A, SW_R, SW_G, SW_B } },
    { 0x9B, { VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_UNDEFINED, 16, 1, 4, SW_A, SW_R, SW_G, SW_B } },
    { 0x9C, { VK_FORMAT_R32_SFLOAT, VK_FORMAT_UNDEFINED, 4, 1, 4, SW_R, SW_R, SW_R, SW_R } },
    { 0x9D, { VK_FORMAT_A1R5G5B5_UNORM_PACK16, VK_FORMAT_UNDEFINED, 2, 1, 2, SW_1, SW_R, SW_G, SW_B } },                                     // D1R5G5B5
    { 0x9E, { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, 4, 1, 4, SW_1, SW_R, SW_G, SW_B } },                                        // D8R8G8B8
    { 0x9F, { VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_UNDEFINED, 4, 1, 4, SW_G, SW_R, SW_G, SW_R } },                                             // Y16_X16_FLOAT
};
const Format* format_of(u32 code) { for (auto& f : FORMATS) if (f.code == (code & 0x9F)) return &f.f; return nullptr; }

// ---- measurements: KZ_CONV_LOG=1 says every 600 frames what the conversions between guest memory and the GPU cost, by kind
bool conv_log() { static const bool on = getenv("KZ_CONV_LOG") != nullptr; return on; }
static std::mutex conv_lock; static std::map<std::string, std::array<u64, 3>> conv; // calls, bytes, ns
void conv_note(const char* kind, bool swizzled, u32 w, u32 h, u32 bpp, u64 ns) {
    char k[96]; snprintf(k, sizeof k, "%s %s %ux%u x%u", kind, swizzled ? "swizzled" : "linear", w, h, bpp); std::lock_guard g(conv_lock); auto& c = conv[k]; c[0]++; c[1] += (u64)w * h * bpp; c[2] += ns;
}
void conv_report(u64 frames) {
    std::lock_guard g(conv_lock); std::vector<std::pair<u64, std::string>> v; u64 all = 0; for (auto& [k, c] : conv) { v.push_back({ c[2], k }); all += c[2]; }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; }); kz_log("conversions over %llu frames: %.2f ms per frame", (unsigned long long)frames, all / 1e6 / frames);
    for (size_t i = 0; i < v.size() && i < 10; i++) { auto& c = conv[v[i].second]; kz_log("  %6.3f ms/frame  %5.1f calls/frame  %7.0f KB/frame  %s", c[2] / 1e6 / frames, (double)c[0] / frames, c[1] / 1024.0 / frames, v[i].second.c_str()); }
    conv.clear();
}

// ---- layouts
static void swap_row(u8* dst, const u8* src, size_t n, u32 unit) {
    size_t i = 0;
    if (unit == 4) {
#if defined(__aarch64__)
        for (; i + 16 <= n; i += 16) vst1q_u8(dst + i, vrev32q_u8(vld1q_u8(src + i)));
#else
        const __m256i m = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
        for (; i + 32 <= n; i += 32) _mm256_storeu_si256((__m256i*)(dst + i), _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(src + i)), m));
#endif
        for (; i < n; i += 4) { u32 v; memcpy(&v, src + i, 4); v = __builtin_bswap32(v); memcpy(dst + i, &v, 4); }
    } else if (unit == 2) {
#if defined(__aarch64__)
        for (; i + 16 <= n; i += 16) vst1q_u8(dst + i, vrev16q_u8(vld1q_u8(src + i)));
#else
        const __m256i m = _mm256_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14, 1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
        for (; i + 32 <= n; i += 32) _mm256_storeu_si256((__m256i*)(dst + i), _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(src + i)), m));
#endif
        for (; i < n; i += 2) { u16 v; memcpy(&v, src + i, 2); v = __builtin_bswap16(v); memcpy(dst + i, &v, 2); }
    } else memcpy(dst, src, n);
}
// Swizzled order interleaves the coordinate bits, x lowest; a coordinate that runs out of bits leaves the rest to the others.
struct Morton {
    u32 mx = 0, my = 0, mz = 0;
    Morton(u32 w, u32 h, u32 d) { for (u32 bit = 0, at = 0; 1u << bit < std::max({ w, h, d }); bit++) { if (1u << bit < w) mx |= 1u << at++; if (1u << bit < h) my |= 1u << at++; if (1u << bit < d) mz |= 1u << at++; } }
};
template <class T> static void unswizzle(u8* dst, u32 dpitch, u8* src, u32 w, u32 h, u32 d, bool reverse) {
    Morton m(w, h, d); u32 z = 0;
    for (u32 k = 0; k < d; k++, z = (z - m.mz) & m.mz) { u32 y = 0; for (u32 j = 0; j < h; j++, y = (y - m.my) & m.my) { T* row = (T*)(dst + (size_t)(k * h + j) * dpitch); u32 x = z | y; for (u32 i = 0; i < w; i++) { T* g = (T*)src + x; if (reverse) *g = row[i]; else row[i] = *g; x = z | y | (((x & m.mx) - m.mx) & m.mx); } } }
}
static void unswizzle_any(u8* dst, u32 dpitch, u8* src, u32 w, u32 h, u32 d, u32 bpp, bool reverse) {
    struct B16 { u64 a, b; };
    switch (bpp) { case 1: return unswizzle<u8>(dst, dpitch, src, w, h, d, reverse); case 2: return unswizzle<u16>(dst, dpitch, src, w, h, d, reverse); case 4: return unswizzle<u32>(dst, dpitch, src, w, h, d, reverse); case 8: return unswizzle<u64>(dst, dpitch, src, w, h, d, reverse); case 16: return unswizzle<B16>(dst, dpitch, src, w, h, d, reverse); default: kz_fatal(nullptr, "gpu: swizzled texels of %u bytes", bpp); }
}
void copy_texels(u8* host, u32 hp, u8* g, u32 pitch, u32 w, u32 h, u32 bpp, u32 swap, bool swizzled, bool to_guest) {
    if (!swizzled) { for (u32 y = 0; y < h; y++) if (to_guest) swap_row(g + (size_t)y * pitch, host + (size_t)y * hp, w * bpp, swap); else swap_row(host + (size_t)y * hp, g + (size_t)y * pitch, w * bpp, swap); return; }
    if (to_guest) { std::vector<u8> t(w * bpp * h); for (u32 y = 0; y < h; y++) swap_row(&t[(size_t)y * w * bpp], host + (size_t)y * hp, w * bpp, swap); unswizzle_any(t.data(), w * bpp, g, w, h, 1, bpp, true); }
    else { unswizzle_any(host, hp, g, w, h, 1, bpp, false); for (u32 y = 0; y < h; y++) swap_row(host + (size_t)y * hp, host + (size_t)y * hp, w * bpp, swap); }
}
// dst is upload memory, which is quick to write and very slow to read: everything that takes more than one step happens in a buffer of its own.
// 32-bit texels whose channels are put in another order (TexDesc::order) and their bytes are turned around in one go.
static void order_row(u8* dst, const u8* src, u32 texels, u32 order) {
    alignas(32) u8 m[32]; for (u32 i = 0; i < 32; i++) m[i] = (u8)((i & 12) + (order >> (2 * (3 - (i & 3))) & 3)); u32 i = 0;
#if defined(__aarch64__)
    const uint8x16_t mask = vld1q_u8(m);
    for (; i + 4 <= texels; i += 4) vst1q_u8(dst + i * 4, vqtbl1q_u8(vld1q_u8(src + i * 4), mask));
#else
    const __m256i mask = _mm256_load_si256((const __m256i*)m);
    for (; i + 8 <= texels; i += 8) _mm256_storeu_si256((__m256i*)(dst + i * 4), _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(src + i * 4)), mask));
#endif
    for (; i < texels; i++) for (u32 k = 0; k < 4; k++) dst[i * 4 + k] = src[i * 4 + m[k]];
}
void texels_from_guest(u8* out, const u8* src, const TexDesc& d, const Format& f, u32 w, u32 h, u32 depth) {
    static thread_local std::vector<u8> work; const bool later = f.rotate || f.vk == VK_FORMAT_D24_UNORM_S8_UINT; const size_t all = (size_t)((w + f.block_dim - 1) / f.block_dim) * ((h + f.block_dim - 1) / f.block_dim) * depth * f.block_bytes;
    u8* dst = out; if (later) { if (work.size() < all) work.resize(all); dst = work.data(); }
    auto turn = [&](u8* to, const u8* from, size_t n) { if (d.order) order_row(to, from, (u32)(n / 4), d.order); else swap_row(to, from, n, f.swap); };
    u32 bw = (w + f.block_dim - 1) / f.block_dim, bh = (h + f.block_dim - 1) / f.block_dim, row = bw * f.block_bytes;
    if (d.linear || f.block_dim > 1) { u32 p = d.linear ? d.pitch : row; for (u32 y = 0; y < bh * depth; y++) turn(dst + (size_t)y * row, src + (size_t)y * p, row); }
    else { if (work.size() < all) { work.resize(all); if (later) dst = work.data(); } unswizzle_any(work.data(), row, (u8*)src, w, h, depth, f.block_bytes, false); turn(dst, work.data(), all); }
    if (f.rotate) for (u16* p = (u16*)dst, * e = p + (size_t)w * h * depth; p < e; p++) *p = (u16)(*p >> f.rotate | *p << (16 - f.rotate));
    if (f.vk == VK_FORMAT_D24_UNORM_S8_UINT) for (u32* p = (u32*)dst, * e = p + (size_t)w * h * depth; p < e; p++) { u32 v = *p >> 8; if (vk.depth24 == VK_FORMAT_D24_UNORM_S8_UINT) *p = v; else { float z = (float)(v / 16777215.0); memcpy(p, &z, 4); } }
    if (later) memcpy(out, dst, all);
}
static u32 level_size(const TexDesc& d, const Format& f, u32 l) {
    u32 w = std::max(d.w >> l, 1), h = std::max(d.h >> l, 1), z = std::max(d.d >> l, 1), bw = (w + f.block_dim - 1) / f.block_dim, bh = (h + f.block_dim - 1) / f.block_dim;
    return (d.linear ? d.pitch : bw * f.block_bytes) * bh * z;
}
u32 tex_size(const TexDesc& d) {
    const Format& f = *format_of(d.fmt); u32 n = 0; for (u32 l = 0; l < d.levels; l++) n += level_size(d, f, l);
    if (d.linear && d.levels == 1) n -= d.pitch - std::min<u32>(d.pitch, (d.w + f.block_dim - 1) / f.block_dim * f.block_bytes); // the last row ends with its texels
    return d.cube ? ((n + 127) & ~127u) * 5 + n : n;
}

// ---- cache
struct Entry { Image* image = nullptr; u64 sum = 0, hash = 0, used = 0; u32 epoch = 0, tick = 0, bytes = 0; bool hot = false; };
struct DescHash { size_t operator()(const TexDesc& d) const { return hash_bytes(&d, sizeof d); } };
static std::unordered_map<TexDesc, Entry, DescHash> cache; static u64 cache_bytes;
// Images that textures no longer use, by shape. The engine writes up to 500 light probes of 8x8 texels per frame, always at new addresses; creating an image
// for each takes 40 to 80 us. They come back in thousands when textures_trim() drops what was not used for a while.
static std::map<std::array<u32, 5>, std::vector<Image*>> pool;
static std::array<u32, 5> shape(const Image* i) { return { (u32)i->fmt, i->w << 16 | i->h, i->d, i->levels, (u32)i->cube }; }
static void retire_image(Image* i) { if (!i) return; release_later([i] { auto& p = pool[shape(i)]; if (p.size() < (i->w * i->h <= 4096 ? 16384u : 256u)) p.push_back(i); else { texture_epoch++; image_destroy_now(i); } }); i->gen++; }

// A quick turn of the view makes it 640 probes per frame instead of 200. The pool then ran dry before the next trim, and for half a second every frame created all of its images: 50 to 100 ms.
// So before small images are created, the textures of that shape that have not been used for longest give up theirs, several hundred at a time.
static std::map<std::array<u32, 5>, std::deque<TexDesc>> small_ones;   // in the order they were made
static u64 stat_reclaimed, stat_created;
static bool reclaim(const std::array<u32, 5>& key) {
    auto o = small_ones.find(key); if (o == small_ones.end()) return false; auto& q = o->second; auto& free = pool[key]; size_t got = 0;
    for (size_t n = std::min<size_t>(q.size(), 1024); n-- && got < 512;) {
        TexDesc d = q.front(); q.pop_front(); auto i = cache.find(d); if (i == cache.end()) continue; // trimmed
        Entry& e = i->second; if (!e.image || shape(e.image) != key) continue;
        if (std::max(e.used, e.image->last_batch) + 100 > cur->id) { q.push_back(d); continue; }
        e.image->gen++; free.push_back(e.image); cache_bytes -= e.bytes; cache.erase(i); got++;
    }
    stat_reclaimed += got; return got != 0;
}

void guest_read(u32 ea, u32 size) { if (watch_is_gpu_owned(ea, size)) surfaces_flush_pages(ea, size, "read"); if (rsx_capturing()) rsx_capture_memory(ea, size); }

static void upload(const TexDesc& d, const Format& f, Entry& e) {
    u32 faces = d.cube ? 6 : 1, total = 0, levels = d.levels; std::vector<VkBufferImageCopy> rg;
    for (u32 l = 0; l < levels; l++) { u32 w = std::max(d.w >> l, 1), h = std::max(d.h >> l, 1), z = std::max(d.d >> l, 1); total += (((w + f.block_dim - 1) / f.block_dim) * ((h + f.block_dim - 1) / f.block_dim) * z * f.block_bytes + 31) & ~15u; }
    ring_room((u64)total * faces + 64, 0); RingPtr r = ring_alloc(total * faces, 16); u32 at = 0, face = 0; for (u32 l = 0; l < levels; l++) face += level_size(d, f, l); face = (face + 127) & ~127u;
    for (u32 k = 0; k < faces; k++) { const u8* src = guest(d.ea) + (size_t)k * face;
        for (u32 l = 0; l < levels; l++) {
            u32 w = std::max(d.w >> l, 1), h = std::max(d.h >> l, 1), z = std::max(d.d >> l, 1); const u64 t0 = conv_log() ? gcm_time_ns() : 0; 
            Chore job{ [](const Chore& c) { TexDesc t; static_assert(sizeof t <= 24 && std::is_trivially_copyable_v<TexDesc>); memcpy(&t, c.more, sizeof t); texels_from_guest(c.dst, c.src, t, *(const Format*)c.more[3], c.a, c.b, c.c); }, r.p + at, src, level_size(d, f, l), w, h, z };
            memcpy(job.more, &d, sizeof d); job.more[3] = (u64)&f; if (t0) job.run(job); else chore(job);
            if (t0) conv_note(d.order ? "texture (remapped)" : "texture", !d.linear && f.block_dim == 1, w, h * z, f.block_bytes, gcm_time_ns() - t0);
            src += level_size(d, f, l);
            VkBufferImageCopy c{}; c.bufferOffset = r.off + at; c.imageSubresource = { (VkImageAspectFlags)(f.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), l, k, 1 }; c.imageExtent = { w, h, z }; rg.push_back(c);
            at += (((w + f.block_dim - 1) / f.block_dim) * ((h + f.block_dim - 1) / f.block_dim) * z * f.block_bytes + 15) & ~15u;
        } }
    if (e.image && e.image->last_batch > batch_finished()) { retire_image(e.image); e.image = nullptr; } // draws that the GPU has not done still need the old contents: another image, so that nothing waits
    if (!e.image) {
        const std::array<u32, 5> key{ (u32)(f.vk == VK_FORMAT_D24_UNORM_S8_UINT ? vk.depth24 : f.vk), (u32)d.w << 16 | d.h, d.d, levels, (u32)d.cube }; const bool small = d.w * d.h <= 4096;
        auto& p = pool[key]; if (p.empty() && small) reclaim(key);
        if (!p.empty()) { e.image = p.back(); p.pop_back(); } else stat_created++;
        if (small) small_ones[key].push_back(d);
    }
    if (!e.image) { ImageDesc i{ f.vk == VK_FORMAT_D24_UNORM_S8_UINT ? vk.depth24 : f.vk, d.w, d.h, d.d, levels, faces, 1, d.cube != 0, f.srgb != VK_FORMAT_UNDEFINED, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (VkImageUsageFlags)(f.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : 0) }; e.image = image_create(i); }
    pre_upload(e.image, std::move(rg)); stat_texture_uploads++; stat_texture_bytes += total * faces;
}
Image* texture_get(const TexDesc& d) {
    Entry& e = cache[d]; e.used = cur->id; u32 ep = watch_epoch.load(std::memory_order_acquire);
    if (e.image && e.epoch == ep && (!e.hot || e.tick == guest_tick)) return e.image;
    const Format& f = *format_of(d.fmt); if (!e.bytes) { e.bytes = tex_size(d); cache_bytes += e.bytes; if ((u64)d.ea + e.bytes > 1ull << 32) kz_fatal(nullptr, "gpu: texture at %08X, %ux%u format %02X, runs out of memory", d.ea, d.w, d.h, d.fmt); }
    guest_read(d.ea, e.bytes); bool hot; u64 s = watch_sum(d.ea, e.bytes, false, hot);
    if (e.image && s == e.sum && !hot) { e.epoch = ep; e.hot = false; return e.image; }
    // Protect first, then read: a write that races with the copy is seen next time. Skip page protection
    // for tiny textures (<= 1 KB): light probes are written into fresh memory every frame and 16 KB page faults cost far more than hashing.
    static const u32 small = [] { const char* v = getenv("KZ_SMALL_WATCH"); return v ? (u32)atoi(v) : 1024u; }();
    s = watch_sum(d.ea, e.bytes, e.bytes > small, hot);
    stat_texture_hashes++; u64 h = hash_bytes(guest(d.ea), e.bytes); e.epoch = ep; e.tick = guest_tick; e.hot = hot; e.sum = s;
    if (e.image && h == e.hash) return e.image;                          // a neighbour on the same page changed
    if (trace) kz_log("trace: upload %08X %ux%u format %02X levels %u, %u bytes%s%s", d.ea, d.w, d.h, d.fmt, d.levels, e.bytes, e.image ? ", changed" : ", new", hot ? ", hot" : "");
    e.hash = h; upload(d, f, e); return e.image;
}
// What the card made of each upload. A fault of the card, of its driver or of our copies shows here as a difference; the game's own mistakes do not.
void textures_check(const std::string& file) {
    constexpr u32 ROOM = 64u << 20; static Buffer b; if (!b.b) b = buffer_create(ROOM, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true);
    struct Item { const TexDesc* d; const Entry* e; u32 at, size; }; std::vector<Item> list; u32 at = 0, n = 0, bad = 0, skipped = 0; u64 bytes = 0; FILE* out = nullptr; std::vector<u8> want;
    auto run = [&] {
        if (list.empty()) return; cmd_fn([](VkCommandBuffer cb) { VkMemoryBarrier m{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; m.dstAccessMask = VK_ACCESS_HOST_READ_BIT; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, nullptr, 0, nullptr); }); batch_wait(cur->id);
        for (auto& i : list) { // faces and levels lie in the buffer as upload() puts them
            const TexDesc& d = *i.d; const Format& f = *format_of(d.fmt); u32 faces = d.cube ? 6 : 1, face = 0, p = 0, wrong = 0, first = 0; for (u32 l = 0; l < d.levels; l++) face += level_size(d, f, l); face = (face + 127) & ~127u; n++; bytes += i.size;
            for (u32 k = 0; k < faces; k++) { const u8* src = guest(d.ea) + (size_t)k * face; for (u32 l = 0; l < d.levels; l++) {
                const u32 w = std::max(d.w >> l, 1), h = std::max(d.h >> l, 1), z = std::max(d.d >> l, 1), size = ((w + f.block_dim - 1) / f.block_dim) * ((h + f.block_dim - 1) / f.block_dim) * z * f.block_bytes; want.resize(size); texels_from_guest(want.data(), src, d, f, w, h, z);
                const u8* got = b.mem.map + i.at + p; for (u32 q = 0; q < size; q++) if (got[q] != want[q]) { if (!wrong++) first = p + q; } src += level_size(d, f, l); p += (size + 15) & ~15u; } }
            if (wrong) { bad++; if (bad <= 30) kz_log("texture check: %08X %ux%ux%u format %02X levels %u%s: %u of %u bytes differ on the card, the first at %u", d.ea, d.w, d.h, d.d, d.fmt, d.levels, d.cube ? " cube" : "", wrong, i.size, first);
                if (bad <= 30) { if (!out) out = fopen(file.c_str(), "wb"); if (out) { const u32 head[4] = { 0x58455443, (u32)sizeof d, i.size, 0 }; fwrite(head, 4, 4, out); fwrite(&d, 1, sizeof d, out); fwrite(b.mem.map + i.at, 1, i.size, out); } } } }
        list.clear(); at = 0; };
    for (auto& [d, e] : cache) {
        if (!e.image || !e.bytes) continue; const Format& f = *format_of(d.fmt); if (f.depth || watch_is_gpu_owned(d.ea, e.bytes) || hash_bytes(guest(d.ea), e.bytes) != e.hash) { skipped++; continue; } // the game has written there since
        u32 size = 0; std::vector<VkBufferImageCopy> rg; for (u32 k = 0; k < (d.cube ? 6u : 1u); k++) for (u32 l = 0; l < d.levels; l++) { const u32 w = std::max(d.w >> l, 1), h = std::max(d.h >> l, 1), z = std::max(d.d >> l, 1); VkBufferImageCopy c{}; c.bufferOffset = size; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, k, 1 }; c.imageExtent = { w, h, z }; rg.push_back(c); size += (((w + f.block_dim - 1) / f.block_dim) * ((h + f.block_dim - 1) / f.block_dim) * z * f.block_bytes + 15) & ~15u; }
        if (size > ROOM) { skipped++; continue; } if (at + size > ROOM) run(); for (auto& c : rg) c.bufferOffset += at;
        pass_end(); Image* i = e.image; image_use(i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); VkImage h = i->i; VkBuffer to = b.b; cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyImageToBuffer(cb, h, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, (u32)rg.size(), rg.data()); }); image_use(i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false);
        list.push_back({ &d, &e, at, size }); at += size;
    }
    run(); if (out) fclose(out); kz_log("texture check: %u textures (%llu KB) read back from the card, %u differ from the game's memory, %u left out", n, (unsigned long long)(bytes >> 10), bad, skipped);
}
void textures_trim() {
    if (icon_sheet_changed()) texture_epoch++;
    static constexpr u64 BUDGET = 640ull << 20; static size_t settled = 4096; if (cache_bytes < BUDGET && cache.size() < settled) return;
    for (auto i = cache.begin(); i != cache.end();) if (i->second.used + 800 < cur->id) { retire_image(i->second.image); cache_bytes -= i->second.bytes; i = cache.erase(i); } else ++i;
    settled = std::max<size_t>(4096, cache.size() + 1024);
}
}
