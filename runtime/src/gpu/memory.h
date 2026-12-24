// Textures and surfaces: the two ways guest memory becomes Vulkan images.
//
// A texture is a cached copy of guest memory, checked through watch.h each time it is used. A surface lives on the GPU: once it has been
// drawn to, its image is the truth and guest memory is only brought up to date when something really reads it.
#pragma once
#include "pipeline.h"
#include <algorithm>
#include <cmath>

namespace rsx {
// Internal resolution: every surface is as many times as wide and as high as the engine asked for as the picture is wider and higher than the console's 1280x720. At 16:9 the two are
// the same; with another ASPECT RATIO they differ, the engine still draws 1280x720 and only its camera knows better (aspect.cpp).
struct Ratio { u32 num = 1, den = 1; u32 up(u32 v) const { return (v * num + den - 1) / den; } float f() const { return (float)num / den; } }; extern Ratio res_x, res_y;
// The picture's shape as a part of 16:9; a screen of 1366x768 counts as 16:9
inline float res_shape() { const float s = res_x.f() / res_y.f(); return std::fabs(s - 1) < .001f ? 1 : s; }
inline bool res_scaled() { return res_x.num != res_x.den || res_y.num != res_y.den; } inline float res_factor() { return std::min(res_x.f(), res_y.f()); } // the factor of lines and points
// POST RESOLUTION: the pictures the RSX draws for the post effects (640x360 and 320x180, in main memory) are post_scale times as large as the engine asked for, and so is everything the
// effects make of them (post.cpp). 1: the console's sizes, with those pictures at the internal resolution and scaled down.
extern u32 post_scale; inline bool post_input(u32 ea, u32 w, u32 h, u32 bpp) { return post_scale > 1 && ea < 0xC0000000 && bpp == 4 && ((w == 640 && h == 360) || (w == 320 && h == 180)); }
// MSAA: how many samples the engine's two-sample surfaces really have (2, 4 or 8), and how they become one picture: 0 the console's filter, 1 their mean, 2 the first one alone (no antialiasing).
extern u32 ms_n, ms_resolve; inline u32 ms_of(u32 samples) { return samples == 2 ? ms_n : samples; }
void surfaces_reset();                                                 // gives everything back to the guest and forgets all surfaces, before the factor changes
extern u32 guest_tick;                                                 // advances whenever the guest may legitimately have changed memory the RSX will read

struct Format {                                                        // an RSX texture format
    VkFormat vk, srgb; u8 block_bytes, block_dim, swap;                // swap: size of the big-endian unit, 0 = bytes
    u8 a, r, g, b;                                                     // where the RSX channels come from (SW_*)
    u8 rotate;                                                         // 16-bit texels are rotated right by this many bits to match the Vulkan format
    bool depth;
};
const Format* format_of(u32 code);                                     // code & 0x9F; nullptr when unsupported

struct TexDesc {
    u32 ea = 0, pitch = 0; u16 w = 0, h = 0, d = 1; u8 fmt = 0, linear = 0, levels = 1, cube = 0, dim = 2;
    u8 order = 0;                                                      // 0, or an RSX remap selection (A, R, G, B, two bits each) applied to 32-bit texels while uploading
    bool operator==(const TexDesc&) const = default;
};
u32 tex_size(const TexDesc& d);                                        // bytes of guest memory it covers
Image* texture_get(const TexDesc& d);                                  // up to date and in a shader-readable layout; may submit the current batch
void textures_trim();                                                  // once per frame
// Copies guest texels into tightly packed host rows in Vulkan's byte order.
void texels_from_guest(u8* dst, const u8* src, const TexDesc& d, const Format& f, u32 w, u32 h, u32 depth);
// Plain two-dimensional blocks of texels, linear or in swizzled order. to_guest selects the direction.
void copy_texels(u8* host, u32 host_pitch, u8* guest, u32 pitch, u32 w, u32 h, u32 bpp, u32 swap, bool swizzled, bool to_guest);

struct Surface {
    u32 ea = 0, pitch = 0, w = 0, h = 0;                               // size in pixels
    u8 ax = 1, ay = 1, bpp = 4, zfmt = 0; bool swizzled = false;       // samples of a pixel are ax by ay neighbouring texels; zfmt 0 = colour
    Image* native = nullptr, * texel = nullptr;                        // texel: one texel per sample, as in guest memory; the same image when there is one sample and no depth
    bool valid = false, owned = false;                                 // native has contents; owned: newer than guest memory
    u64 version = 1, texel_version = 0, depth_version = 1, texel_depth = 0, /* of the depth alone: lights change the stencil dozens of times without touching it */ sum = 0, stamp = 0; u64 used = 0; u32 guest_reads = 0; u64 pending = 0; // pending: batch whose end brings the contents to the guest
    // Surfaces may share memory. The one drawn to last owns the texels they have in common; the others keep the rest, and remember here
    // which rectangles (in texels) they have lost. stamp orders them: the higher one is newer.
    struct Rect { u32 x, y, w, h; }; std::vector<Rect> lost;
    u8 channels = 15;                                                  // of a colour surface: the components (x = 1 .. w = 8) of native that may have changed since texel was brought up to date
    u32 dx0 = 0, dy0 = 0, dx1 = ~0u, dy1 = ~0u;                        // pixels of native that have changed since texel was brought up to date (texel_version)
    u64 inner = 0; u32 rounds = 0; std::vector<u8> edges;                              // see unchanged() in surface.cpp
    struct Crop { u32 x, y, w, h; u64 version; Image* i; }; std::vector<Crop> crops;
    bool pick = false;                                                 // with more than two samples: texel holds single samples instead of means
    u32 own = 0;                                                       // not 0: this many times as large as asked for, whatever the internal resolution is (post_input)
    u32 up_x(u32 v) const { return own ? v * own : res_x.up(v); } u32 up_y(u32 v) const { return own ? v * own : res_y.up(v); } bool scaled() const { return own ? own != 1 : res_scaled(); }
    u32 samples() const { return ax * ay; }
    u32 size() const { return swizzled ? w * ax * h * ay * bpp : pitch * (h * ay - 1) + w * ax * bpp; }
    bool overlaps(u32 a, u32 n) const { return a < (u64)ea + size() && ea < (u64)a + n; }
};
struct SurfaceDesc { u32 ea, pitch, w, h; u8 ax, ay, bpp, zfmt; bool swizzled; VkFormat fmt; };
Surface* surface_get(const SurfaceDesc& d);                            // finds or creates; contents are not prepared
void surface_prepare(Surface* s, bool overwrite);                      // before drawing to it: load what the guest has, unless everything is about to be overwritten
void surface_written(Surface* s, const VkRect2D* area = nullptr, bool stencil_only = false, u32 channels = 15); // after a command that draws to it; area: the pixels it can have changed, all if none is given
Image* surface_alias(Surface* s, Image* i, VkFormat f);                // i, an image of s made for two view formats (vk.view_lists), in a third: a copy bit for bit, kept until s changes; ready to sample
bool surface_textures(const TexDesc& d, Surface* const* bound, u32 nbound, Image*& image, Surface*& from, bool stencil = true, u32 channels = 15, u8* direct = nullptr); // direct: see surface.cpp // stencil: of a depth surface read as colours, the byte with the stencil is wanted too. A surface holds this texture's memory; image is ready to sample
extern bool trace;                                                     // KZ_GPU_TRACE=1: log every transfer between surfaces and the guest
// Ownership is tracked by pages, surfaces by bytes: data next to a surface is only reachable once the surface has left its page.
void surfaces_flush_pages(u32 ea, u32 size, const char* why);
void surfaces_flush(u32 ea, u32 size, const char* why = "read");                                 // guest memory is up to date in this range on return
std::function<void()>* surfaces_flush_auto();                           // starts copying back those the guest keeps reading; nullptr if none. The returned function, to be set by the caller, runs when they have arrived
u32 surface_gap(u32 ea, u32 n);                                        // how many of the n bytes from ea on come before the next picture for the post effects: those are in memory
bool surface_holds(u32 ea);                                            // a texel whose newest value is on the GPU
void surface_flush_page(u32 ea);                                       // for watch_service
Surface* surface_find(u32 ea, u32 size);                               // the owned surface that starts at ea, if any
bool surface_copy(Surface* s, u32 sx, u32 sy, u32 sw, u32 sh, Surface* d, u32 dx, u32 dy, u32 dw, u32 dh, bool linear); // scaled copy between surfaces, false if the formats do not allow it
Image* surface_own_image(u32 ea, u32 w, u32 h, u32 scale);             // the picture drawn there at scale times the console's size (post_hd.cpp), or nullptr
bool surface_to_buffer(u32 ea, u32 pitch, u32 h, VkBuffer b, VkDeviceSize at, u32 scale = 1, bool ask = false); // the picture drawn there, at the size the engine asked for times scale, as words in host order; false: guest memory has the newest, or it is not of that size. ask: only say whether it could
// Is this address in a page that a surface, or a picture of the post effects, has ever covered? If not, a texture there can only be an ordinary one.
void surface_mark(u32 ea, u32 size); bool surface_near(u32 ea);
extern u32 texture_epoch;                                              // changes when images of textures are destroyed or replaced: whoever remembers one forgets it
extern u32 surface_epoch;                                              // changes when a surface appears, disappears or changes owner
extern u64 stat_flushes, stat_flush_bytes, stat_takeovers, stat_surface_loads, stat_texture_hashes, stat_texture_uploads, stat_texture_bytes;
void pass_end();                                                       // state.cpp: closes the open render pass, if any
u8* guest(u32 ea);
void guest_read(u32 ea, u32 size);                                     // call before reading guest memory: brings GPU results back, and records the memory when capturing
void surfaces_to_files(const std::string& prefix);                      // F9: every colour surface as this card has it, a file each
void textures_check(const std::string& file);                          // F9: reads every texture back from the card and compares it with the game's memory; what differs goes to the log and to file
void image_to_bmp(Image* i, const char* path);                         // debugging and tests; waits for the GPU
std::vector<u8> image_read(Image* i, u32 bytes_per_texel);             // tightly packed level 0; waits for the GPU
}
