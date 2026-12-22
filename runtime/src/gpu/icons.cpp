#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <pthread.h>
#endif
#include "icons.h"
#include "memory.h"
#include "watch.h"
#include "vk.h"
#include "../runtime.h"
#include "../port_text.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

namespace rsx {
static constexpr int W = 1024, H = 512, S = 4, CAP = 28, X0 = 624, Y0 = 334, X1 = 944, Y1 = 506; // the empty part
struct Px { u8 b, g, r, a; };
static std::mutex lock; static std::vector<KeyCap> wanted; static u32 sheet, generation, drawn; static bool building; static std::vector<Px> canvas; static std::atomic<bool> shown; static std::atomic<u32> ready;

// ---- drawing
static int text_width(const std::string& utf8, int height, std::vector<u8>* cover, int* rows) { // coverage of white text, one byte per pixel
#ifdef _WIN32
    HDC dc = CreateCompatibleDC(nullptr); const std::wstring s = text_wide(utf8.c_str()); HFONT f = CreateFontW(-height, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, VARIABLE_PITCH | FF_SWISS, s.size() > 3 ? L"Arial Narrow" : L"Arial"); HGDIOBJ of = SelectObject(dc, f); SIZE z{}; GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &z);
    if (cover) {
        BITMAPINFO bi{}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), z.cx, -z.cy, 1, 32, BI_RGB }; void* bits = nullptr; HBITMAP b = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); HGDIOBJ ob = SelectObject(dc, b); SetBkColor(dc, 0); SetTextColor(dc, 0xFFFFFF); TextOutW(dc, 0, 0, s.c_str(), (int)s.size()); GdiFlush();
        cover->resize((size_t)z.cx * z.cy); for (size_t i = 0; i < cover->size(); i++) (*cover)[i] = ((u8*)bits)[i * 4 + 1]; *rows = z.cy; SelectObject(dc, ob); DeleteObject(b);
    }
    SelectObject(dc, of); DeleteObject(f); DeleteDC(dc); return z.cx;
#elif defined(__APPLE__)
    CTFontRef font = CTFontCreateWithName(utf8.size() > 3 ? CFSTR("HelveticaNeue-CondensedBold") : CFSTR("HelveticaNeue-Bold"), height, nullptr);
    CFStringRef cf = CFStringCreateWithCString(nullptr, utf8.c_str(), kCFStringEncodingUTF8);
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGFloat white_c[2] = { 1.0, 1.0 }; CGColorRef white = CGColorCreate(gray, white_c);
    const void* keys[] = { kCTFontAttributeName, kCTForegroundColorAttributeName };
    const void* vals[] = { font, white };
    CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(nullptr, cf, attrs);
    CTLineRef line = CTLineCreateWithAttributedString(as);
    CGFloat asc = 0, desc = 0, lead = 0;
    int cx = std::max(1, (int)std::ceil(CTLineGetTypographicBounds(line, &asc, &desc, &lead)));
    int cy = std::max(1, (int)std::ceil(asc + desc));
    if (cover) {
        cover->assign((size_t)cx * cy, 0);
        CGContextRef cg = CGBitmapContextCreate(cover->data(), cx, cy, 8, cx, gray, kCGImageAlphaNone);
        if (cg) {
            CGContextSetTextPosition(cg, 0, desc);
            CTLineDraw(line, cg);
            CGContextRelease(cg);
        }
        if (rows) *rows = cy;
    }
    CFRelease(line); CFRelease(as); CFRelease(attrs); CGColorRelease(white); CGColorSpaceRelease(gray); CFRelease(cf); CFRelease(font);
    return cx;
#endif
}
static float box(float x, float y, float cx, float cy, float hw, float hh, float r) { float dx = std::fabs(x - cx) - hw + r, dy = std::fabs(y - cy) - hh + r; return std::min(std::max(dx, dy), 0.f) + std::hypot(std::max(dx, 0.f), std::max(dy, 0.f)) - r; } // distance to a rounded box, negative inside
static float in(float d, float soft = .6f) { return std::clamp(.5f - d / soft, 0.f, 1.f); }
static void draw_pad(const KeyCap& k, Px* out, int pitch) { // our own controller buttons (KeyCap::pad)
    const bool turn = k.pad >= 6; const float cx = k.w / 2.f, cy = k.h / 2.f, scx = turn ? cx : cx, scy = turn ? cy + 3 : cy, R = turn ? 12.f : std::min(cx, cy) - 1.5f;
    std::vector<u8> ink; int rows = 0, cols = 0; const int room = (int)((k.pad == 1 || k.pad == 4 || turn ? 2 * R - 8 : k.w - 10) * S);
    int size = (int)((k.pad == 1 ? R * 1.25f : k.pad == 5 ? 9.f : k.pad >= 4 ? R * .9f : std::min(k.h - 7.f, 17.f)) * S); while ((cols = text_width(k.text, size, nullptr, nullptr)) > room && size > 5 * S) size--; cols = text_width(k.text, size, &ink, &rows);
    const float tr = ((k.color >> 16) & 255) / 255.f, tg = ((k.color >> 8) & 255) / 255.f, tb = (k.color & 255) / 255.f;
    for (int y = 0; y < k.h * S; y++) for (int x = 0; x < k.w * S; x++) {
        const float u = (x + .5f) / S, v = (y + .5f) / S; float d;
        switch (k.pad) { case 2: d = box(u, v, cx, cy, cx - 1, cy - 1.5f, cy - 2.f); break; case 3: d = std::max(box(u, v, cx, cy, cx - 1, cy - 1.5f, 5), -box(u, v, cx, cy + k.h, cx * 1.6f, cy + 2.f, cy * 2)) ; d = std::min(d, box(u, v, cx, cy, cx - 1, cy - 1.5f, 9)); break;
            default: d = std::hypot(u - scx, v - scy) - R; }
        float shape = in(d), light = .04f + .22f * std::max(0.f, 1 - (v - (scy - R)) / (R * 1.1f)) * in(d + 2.5f, 2.f), white = 0, arrow = 0;
        if (k.pad == 2 || k.pad == 3) light = .04f + .2f * std::max(0.f, 1 - v / (k.h * .55f)) * in(d + 2.f, 2.f);
        light = std::max(light, in(std::fabs(d + 1.1f) - .45f) * .32f); if (k.pad == 4 || turn) light = std::max(light, in(std::fabs(d + 4.2f) - .5f) * .18f); // the rim, and a stick's hollow
        const int tx = x - (int)(scx * S) + cols / 2, ty = y - (int)(scy * S) + rows / 2; if (tx >= 0 && ty >= 0 && tx < cols && ty < rows) white = ink[(size_t)ty * cols + tx] / 255.f;
        if (turn) { // an arc round the stick, open at the bottom, with a head at the end it turns to
            const float A = 19, way = k.pad == 7 ? 1.f : -1.f, a = std::atan2(u - scx, -(v - scy)) * way, r = std::fabs(std::hypot(u - scx, v - scy) - A); if (a > -2.2f && a < 1.7f) arrow = in(r - 1.4f);
            const float e = 1.7f, ex = scx + way * A * std::sin(e), ey = scy - A * std::cos(e), dx = way * std::cos(e), dy = std::sin(e), along = (u - ex) * dx + (v - ey) * dy, across = std::fabs((u - ex) * dy - (v - ey) * dx);
            if (along > -1 && along < 7) arrow = std::max(arrow, in(across - (7 - along) * .75f)); }
        float a = std::max(std::max(shape, white * shape), arrow), body = light; if (k.dim) { a *= .55f; body *= .8f; }
        const float tw = white * shape * (k.dim ? .6f : 1.f); auto mix = [&](float t) { return (u8)std::clamp((body * (1 - tw) + t * tw * .97f) * 255 + .5f, 0.f, 255.f); };
        Px p{ mix(tb), mix(tg), mix(tr), (u8)(a * 255 + .5f) }; if (arrow > shape) { const u8 g = (u8)(arrow * 235); p.b = std::max(p.b, g); p.g = std::max(p.g, g); p.r = std::max(p.r, g); }
        out[(size_t)y * pitch + x] = p;
    }
}
static void draw(const KeyCap& k, Px* out, int pitch) { // out: the cap's place at S times the size
    if (k.pad) { draw_pad(k, out, pitch); return; }
    std::vector<u8> ink; int rows = 0, cols = 0; if (!k.mouse) { int size = (k.text.size() > 3 ? 15 : 16) * S; while ((cols = text_width(k.text, size, nullptr, nullptr)) > (k.w - 6) * S && size > 6 * S) size--; cols = text_width(k.text, size, &ink, &rows); }
    for (int y = 0; y < k.h * S; y++) for (int x = 0; x < k.w * S; x++) {
        float u = (x + .5f) / S, v = (y + .5f) / S, cx = k.w / 2.f, cy = k.h / 2.f, shape, light = 0, white = 0;
        if (!k.mouse) { // black with a faint sheen at the top, like the game's own L and R caps
            shape = in(box(u, v, cx, cy, cx - 1, cy - 1.5f, 6)); light = .03f + .20f * std::max(0.f, 1 - v / (k.h * .55f)) * in(box(u, v, cx, cy, cx - 3, cy - 3.5f, 5), 2); float rim = in(std::fabs(box(u, v, cx, cy, cx - 1.6f, cy - 2.1f, 5.5f)) - .5f); light = std::max(light, rim * .34f);
            int tx = x - (k.w * S - cols) / 2, ty = y - (k.h * S - rows) / 2; if (tx >= 0 && ty >= 0 && tx < cols && ty < rows) white = ink[(size_t)ty * cols + tx] / 255.f;
        } else { // a mouse seen from above
            float body = box(u, v, cx, cy, 9.5f, 12.5f, 9); shape = in(body - .4f); light = .05f; white = in(std::fabs(body + .9f) - .75f); bool top = v < cy - 1; float inner = in(body + 2.1f);
            white = std::max(white, in(std::fabs(v - (cy - 1)) - .55f) * inner); white = std::max(white, in(std::fabs(u - cx) - .55f) * inner * (top ? 1.f : 0.f));
            if (k.mouse == 1 && top && u < cx - .3f) white = std::max(white, inner); if (k.mouse == 2 && top && u > cx + .3f) white = std::max(white, inner); float wheel = box(u, v, cx, cy - 6, 1.9f, 3.4f, 1.8f); if ((k.mouse >= 3 && k.mouse <= 5) || k.mouse == 9) { white = std::min(white, 1 - in(wheel - 1.1f)); white = std::max(white, in(wheel)); }
            auto arrow = [&](float ax, float ay, float dx, float dy) { float along = (u - ax) * dx + (v - ay) * dy, across = std::fabs((u - ax) * dy - (v - ay) * dx); float L = k.mouse == 7 || k.mouse == 8 ? 7.f : 5.f, a = along < 0 || along > L ? 0 : in(across - (L - along) * .8f); if (a > 0) { white = std::max(white, a); shape = std::max(shape, a); } };
            if (k.mouse == 4) arrow(cx + 15, cy + 2, 0, -1); if (k.mouse == 5) arrow(cx + 15, cy - 2, 0, 1); if (k.mouse == 9) { arrow(cx + 15, cy - 1, 0, -1); arrow(cx + 15, cy + 1, 0, 1); } if (k.mouse == 7 || k.mouse == 8) { // an arc round it, open at the bottom, with a head at the end it turns to
                const float R = 20, way = k.mouse == 8 ? 1.f : -1.f, a = std::atan2(u - cx, -(v - cy - 2)) * way, d = std::fabs(std::hypot(u - cx, v - cy - 2) - R); if (a > -2.1f && a < 1.75f) { white = std::max(white, in(d - 1.3f)); shape = std::max(shape, in(d - 1.3f)); }
                const float e = 1.75f, ex = cx + way * R * std::sin(e), ey = cy + 2 - R * std::cos(e); arrow(ex, ey - 1, way * std::cos(e), std::sin(e)); }
            if (k.mouse == 6) { arrow(cx - 12.5f, cy, -1, 0); arrow(cx + 12.5f, cy, 1, 0); }
        }
        float c = std::max(light, white * .96f); u8 g = (u8)(c * 255 + .5f), a = (u8)(std::max(shape, white) * 255 + .5f); out[(size_t)y * pitch + x] = { g, g, g, a };
    }
}
static void decode_bc3(const u8* d, std::vector<Px>& o) {
    o.resize(W * H); auto c565 = [](u32 c) { return Px{ (u8)((c & 31) * 255 / 31), (u8)((c >> 5 & 63) * 255 / 63), (u8)((c >> 11) * 255 / 31), 255 }; };
    for (int by = 0; by < H; by += 4) for (int bx = 0; bx < W; bx += 4, d += 16) {
        u32 al[8] = { d[0], d[1] }; if (d[0] > d[1]) for (u32 i = 1; i < 7; i++) al[i + 1] = ((7 - i) * d[0] + i * d[1]) / 7; else { for (u32 i = 1; i < 5; i++) al[i + 1] = ((5 - i) * d[0] + i * d[1]) / 5; al[6] = 0; al[7] = 255; }
        u64 ab = 0; memcpy(&ab, d + 2, 6); u16 c0, c1; u32 cb; memcpy(&c0, d + 8, 2); memcpy(&c1, d + 10, 2); memcpy(&cb, d + 12, 4); Px p[4] = { c565(c0), c565(c1) }; auto mix = [](u8 a, u8 b) { return (u8)((2 * a + b) / 3); }; p[2] = { mix(p[0].b, p[1].b), mix(p[0].g, p[1].g), mix(p[0].r, p[1].r), 255 }; p[3] = { mix(p[1].b, p[0].b), mix(p[1].g, p[0].g), mix(p[1].r, p[0].r), 255 };
        for (int i = 0; i < 16; i++) { Px q = p[cb >> (2 * i) & 3]; q.a = (u8)al[ab >> (3 * i) & 7]; o[(by + i / 4) * W + bx + i % 4] = q; }
    }
}
static void build(std::vector<u8> texels, std::vector<KeyCap> caps, u32 gen) { // the enlargement is what the linear filter would show in between
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
    std::vector<Px> src; decode_bc3(texels.data(), src); std::vector<Px> big((size_t)W * S * H * S);
    for (int y = 0; y < H * S; y++) { float fy = (y + .5f) / S - .5f; int y0 = (int)std::floor(fy); int wy = (int)((fy - y0) * 256); const Px* a = &src[std::clamp(y0, 0, H - 1) * W], * b = &src[std::clamp(y0 + 1, 0, H - 1) * W]; Px* o = &big[(size_t)y * W * S];
        for (int x = 0; x < W * S; x++) { float fx = (x + .5f) / S - .5f; int x0 = (int)std::floor(fx), wx = (int)((fx - x0) * 256), i = std::clamp(x0, 0, W - 1), j = std::clamp(x0 + 1, 0, W - 1); auto f = [&](u8 p, u8 q, u8 r, u8 s) { return (u8)(((p * (256 - wx) + q * wx) * (256 - wy) + (r * (256 - wx) + s * wx) * wy + 32768) >> 16); }; o[x] = { f(a[i].b, a[j].b, b[i].b, b[j].b), f(a[i].g, a[j].g, b[i].g, b[j].g), f(a[i].r, a[j].r, b[i].r, b[j].r), f(a[i].a, a[j].a, b[i].a, b[j].a) }; } }
    for (auto& k : caps) if (k.over) for (int y = (k.y - 1) * S; y < (k.y + k.h + 1) * S; y++) for (int x = (k.x - 4) * S; x < std::min((k.x + k.w + 4) * S, W * S); x++) big[(size_t)y * W * S + x].a = 0; // nothing of the original's rim
    for (auto& k : caps) draw(k, &big[(size_t)k.y * S * W * S + k.x * S], W * S);
    if (const char* e = getenv("KZ_ICONS_OUT")) if (FILE* f = fopen(e, "wb")) { fwrite(big.data(), 4, big.size(), f); fclose(f); }
    std::lock_guard g(lock); building = false; if (gen == generation) { canvas = std::move(big); ready = gen; }
}

// ---- interface
bool icon_caps(u32 ea, std::vector<KeyCap>& caps) {
    int x = X0, y = Y0; for (auto& k : caps) { if (k.over) continue; k.h = CAP; k.w = k.mouse ? (k.mouse >= 4 ? 44 : 28) : std::max(32, text_width(k.text, (k.text.size() > 3 ? 15 : 16) * S, nullptr, nullptr) / S + 16); if (x + k.w > X1) { x = X0; y += CAP + 1; } if (y + CAP > Y1) return false; k.x = x; k.y = y; x += k.w + 2; }
    std::lock_guard g(lock); sheet = ea; wanted = caps; generation++; return true;
}
void icon_caps_show(bool on) { shown = on; }
bool icon_sheet_changed() { static bool was; static u32 gen; bool on = shown; u32 r = ready; if (on == was && r == gen) return false; was = on; gen = r; return true; }
Image* icon_sheet_image(const TexDesc& d) {
    static Image* image; static u32 in_image; if (!shown || d.w != W || d.h != H || d.linear || (d.fmt & 0x9F) != 0x88) return nullptr; std::lock_guard g(lock); if (d.ea != sheet) return nullptr;
    if (drawn != generation && !building) { drawn = generation; building = true; guest_read(d.ea, W * H); std::thread(build, std::vector<u8>(guest(d.ea), guest(d.ea) + W * H), wanted, generation).detach(); }
    if (!canvas.empty()) { // just finished
        texture_epoch++; if (image) { release_later([i = image] { image_destroy_now(i); }); image = nullptr; } const u32 n = (u32)(canvas.size() * 4); ring_room((u64)n + 64, 0); RingPtr r = ring_alloc(n, 16); memcpy(r.p, canvas.data(), n); canvas = {};
        image = image_create({ VK_FORMAT_B8G8R8A8_UNORM, W * S, H * S, 1, 1, 1, 1, false, true, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT }); VkBufferImageCopy c{}; c.bufferOffset = r.off; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { W * S, H * S, 1 }; pre_upload(image, { c }); in_image = ready;
    }
    return image && in_image == generation ? image : nullptr;
}
}
