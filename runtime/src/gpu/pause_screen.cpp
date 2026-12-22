// The picture while a movie is paused (movie_pause.cpp): the last frame shown, darkened, with a menu of one entry. The game stands still meanwhile, so the
// command queue only idles; on each idle tick (backend_tick) the picture goes to the screen again, some 60 times a second. It is put together once on the
// CPU with GDI text and uploaded as an image; the present blit scales it to the window like any frame.
#include "state.h"
#include "../gcm.h"
#include "../port_text.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#endif
#include <atomic>
#include <cstring>
#include <string>
#include <vector>

bool pad_xbox_prompts(); // input.cpp
namespace rsx {
Image* shown_image = nullptr; VkRect2D shown_rect{}; // the frame last sent to the screen (backend_flip)
static std::atomic<int> wanted{ 0 }; static std::atomic<bool> keys{ false }; static std::atomic<float> progress{ 0 }; // wanted: 1 the menu, 2 LOADING
static Image* screen = nullptr; static u64 last_ns = 0;

static std::vector<u8> compose(u32& w, u32& h, int state = 1, float done = 0) { // BGRA, top row first; state 2: LOADING, its bar at done
    const VkRect2D r = shown_rect; const u32 sw = r.extent.width, sh = r.extent.height; h = std::min(sh ? sh : 720u, 1080u); w = sh ? (u32)((u64)sw * h / sh) : 1280;
    std::vector<u8> out((size_t)w * h * 4, 0);
#ifdef _WIN32
    HDC dc = CreateCompatibleDC(nullptr); BITMAPINFO bi{}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)w, -(LONG)h, 1, 32, BI_RGB }; void* bits = nullptr;
    HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); HGDIOBJ old = SelectObject(dc, bm);
    if (state == 1 && shown_image && (shown_image->fmt == VK_FORMAT_B8G8R8A8_UNORM || shown_image->fmt == VK_FORMAT_B8G8R8A8_SRGB)) { // the frame, scaled down and darkened
        std::vector<u8> px = image_read(shown_image, 4); const u32 iw = shown_image->w;
        for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) { const u8* s = &px[((size_t)(y * sh / h) * iw + x * sw / w) * 4]; u8* d = (u8*)bits + ((size_t)y * w + x) * 4; for (int c = 0; c < 3; c++) d[c] = (u8)(s[c] * 3 / 10); d[3] = 255; }
    }
    SetBkMode(dc, TRANSPARENT); const int u = (int)h / 72; // one unit is 10 lines of a 720-line picture
    auto font = [&](int px, int weight) { return CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Arial"); };
    auto text = [&](const wchar_t* t, int y, int px, int weight, COLORREF c) { HFONT f = font(px, weight); HGDIOBJ o = SelectObject(dc, f); SetTextColor(dc, c); RECT rc{ 0, y, (LONG)w, y + px * 2 }; DrawTextW(dc, t, -1, &rc, DT_CENTER | DT_TOP | DT_SINGLELINE); SelectObject(dc, o); DeleteObject(f); };
    auto say = [](const char* t) { return text_wide(tr(t)); }; const std::wstring back = keys ? L"[ESC] " : pad_xbox_prompts() ? L"[MENU] " : L"[START] ";
    const int mid = (int)h / 2; HBRUSH band = CreateSolidBrush(RGB(14, 14, 14)), bar = CreateSolidBrush(RGB(70, 70, 66)), red = CreateSolidBrush(RGB(170, 24, 20));
    RECT b{ 0, mid - 9 * u, (LONG)w, mid + 9 * u }; FillRect(dc, &b, band); RECT rl{ 0, mid - 9 * u, (LONG)w, mid - 9 * u + u / 3 + 1 }; FillRect(dc, &rl, red);
    RECT sel{ (LONG)w / 2 - 14 * u, mid - u / 2, (LONG)w / 2 + 14 * u, mid + 3 * u };
    if (state == 2) { // the game is not ready to skip: a bar fills until it is
        text(say("LOADING").c_str(), mid - 7 * u, 4 * u, FW_BOLD, RGB(225, 225, 220));
        HBRUSH dim = CreateSolidBrush(RGB(34, 34, 32)); FillRect(dc, &sel, dim); DeleteObject(dim);
        RECT fill{ sel.left, sel.top, sel.left + (LONG)((sel.right - sel.left) * std::min(std::max(done, 0.f), 1.f)), sel.bottom }; FillRect(dc, &fill, red);
        text(say("SKIP").c_str(), mid, 2 * u + u / 2, FW_BOLD, RGB(150, 150, 146));
        text((back + say("BACK TO THE FILM")).c_str(), mid + 5 * u, 2 * u - u / 4, FW_NORMAL, RGB(170, 170, 165));
    } else {
        text(say("PAUSED").c_str(), mid - 7 * u, 4 * u, FW_BOLD, RGB(225, 225, 220));
        FillRect(dc, &sel, bar); RECT mark{ sel.left, sel.top, sel.left + u / 2, sel.bottom }; FillRect(dc, &mark, red);
        text(say("SKIP").c_str(), mid, 2 * u + u / 2, FW_BOLD, RGB(255, 255, 255));
        text((std::wstring(keys ? L"[ENTER] " : pad_xbox_prompts() ? L"[A] " : L"[X] ") + say("SKIP") + L"      " + back + say("RESUME")).c_str(), mid + 5 * u, 2 * u - u / 4, FW_NORMAL, RGB(170, 170, 165));
    }
    DeleteObject(band); DeleteObject(bar); DeleteObject(red); GdiFlush();
    for (size_t i = 0; i < out.size(); i += 4) { memcpy(&out[i], (u8*)bits + i, 3); out[i + 3] = 255; }
    if (const char* e = getenv("KZ_PAUSE_OUT")) if (FILE* f = fopen((std::string(e) + (state == 2 ? "_loading" : "_paused")).c_str(), "wb")) { fwrite(&w, 4, 1, f); fwrite(&h, 4, 1, f); fwrite(out.data(), 1, out.size(), f); fclose(f); } // tests
    SelectObject(dc, old); DeleteObject(bm); DeleteDC(dc); return out;
#elif defined(__APPLE__)
    if (state == 1 && shown_image && (shown_image->fmt == VK_FORMAT_B8G8R8A8_UNORM || shown_image->fmt == VK_FORMAT_B8G8R8A8_SRGB)) {
        std::vector<u8> px = image_read(shown_image, 4); const u32 iw = shown_image->w;
        for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) { const u8* s = &px[((size_t)(y * sh / h) * iw + x * sw / w) * 4]; u8* d = &out[((size_t)y * w + x) * 4]; for (int c = 0; c < 3; c++) d[c] = (u8)(s[c] * 3 / 10); d[3] = 255; }
    } else { for (size_t i = 3; i < out.size(); i += 4) out[i] = 255; }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(out.data(), w, h, 8, w * 4, cs, uint32_t(kCGBitmapByteOrder32Little) | uint32_t(kCGImageAlphaPremultipliedFirst));
    if (cg) {
        auto fill = [&](float x0, float y0, float x1, float y1, int rr, int gg, int bb) {
            CGContextSetRGBFillColor(cg, rr / 255.0, gg / 255.0, bb / 255.0, 1.0);
            CGContextFillRect(cg, CGRectMake(x0, h - y1, x1 - x0, y1 - y0));
        };
        auto text = [&](const std::string& t, float y, float px, bool bold, int rr, int gg, int bb) {
            CTFontRef f = CTFontCreateWithName(bold ? CFSTR("HelveticaNeue-Bold") : CFSTR("HelveticaNeue"), px, nullptr);
            CGFloat comps[4] = { rr / 255.0, gg / 255.0, bb / 255.0, 1.0 }; CGColorRef col = CGColorCreate(cs, comps);
            CFStringRef cf = CFStringCreateWithCString(nullptr, t.c_str(), kCFStringEncodingUTF8);
            const void* ks[] = { kCTFontAttributeName, kCTForegroundColorAttributeName }; const void* vs[] = { f, col };
            CFDictionaryRef attrs = CFDictionaryCreate(nullptr, ks, vs, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFAttributedStringRef as = CFAttributedStringCreate(nullptr, cf, attrs);
            CTLineRef line = CTLineCreateWithAttributedString(as);
            double tw = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr);
            CGContextSetTextPosition(cg, (w - tw) * 0.5, h - (y + CTFontGetAscent(f)));
            CTLineDraw(line, cg);
            CFRelease(line); CFRelease(as); CFRelease(attrs); CFRelease(cf); CGColorRelease(col); CFRelease(f);
        };
        const float u = (float)h / 72.f, mid = (float)h / 2.f;
        const std::string back = keys ? "[ESC] " : pad_xbox_prompts() ? "[MENU] " : "[START] ";
        fill(0, mid - 9 * u, (float)w, mid + 9 * u, 14, 14, 14);
        fill(0, mid - 9 * u, (float)w, mid - 9 * u + u / 3 + 1, 170, 24, 20);
        const float sl = w * 0.5f - 14 * u, sr = w * 0.5f + 14 * u, st = mid - u * 0.5f, sb = mid + 3 * u;
        if (state == 2) {
            text(tr("LOADING"), mid - 7 * u, 4 * u, true, 225, 225, 220);
            fill(sl, st, sr, sb, 34, 34, 32);
            fill(sl, st, sl + (sr - sl) * std::min(std::max(done, 0.f), 1.f), sb, 170, 24, 20);
            text(tr("SKIP"), mid, 2.5f * u, true, 150, 150, 146);
            text(back + tr("BACK TO THE FILM"), mid + 5 * u, 1.75f * u, false, 170, 170, 165);
        } else {
            text(tr("PAUSED"), mid - 7 * u, 4 * u, true, 225, 225, 220);
            fill(sl, st, sr, sb, 70, 70, 66);
            fill(sl, st, sl + u * 0.5f, sb, 170, 24, 20);
            text(tr("SKIP"), mid, 2.5f * u, true, 255, 255, 255);
            text(std::string(keys ? "[ENTER] " : pad_xbox_prompts() ? "[A] " : "[X] ") + tr("SKIP") + "      " + back + tr("RESUME"), mid + 5 * u, 1.75f * u, false, 170, 170, 165);
        }
        CGContextRelease(cg);
    }
    CGColorSpaceRelease(cs);
    for (size_t i = 3; i < out.size(); i += 4) out[i] = 255;
    if (const char* e = getenv("KZ_PAUSE_OUT")) if (FILE* f = fopen((std::string(e) + (state == 2 ? "_loading" : "_paused")).c_str(), "wb")) { fwrite(&w, 4, 1, f); fwrite(&h, 4, 1, f); fwrite(out.data(), 1, out.size(), f); fclose(f); }
    return out;
#endif
}
// LOADING (state 2): the game runs on, so its frames come as always; each is replaced here, in the flip itself (backend_flip), by the menu,
// as the idle tick must not end the passes of a running game. The picture is made again as the bar moves (every half second).
static Image* loading = nullptr; static int loading_step = -1;
void flip_hidden() { // queue thread, backend_flip
    if (wanted != 2) { if (loading) { image_release(loading); loading = nullptr; loading_step = -1; } return; }
    const float done = progress; const int step = (int)(done * 36);
    if (!loading || step != loading_step) {
        if (loading) image_release(loading); loading_step = step; u32 w, h; std::vector<u8> px = compose(w, h, 2, done);
        loading = image_create({ VK_FORMAT_B8G8R8A8_UNORM, w, h, 1, 1, 1, 1, false, false, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT });
        ring_room(px.size() + 64, 0); RingPtr r = ring_alloc((u32)px.size(), 16); memcpy(r.p, px.data(), px.size()); VkBufferImageCopy c{}; c.bufferOffset = r.off; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { w, h, 1 };
        pre_upload(loading, { c });
        if (const char* d = getenv("KZ_SHOT_DIR"); d && getenv("KZ_SHOT")) image_to_bmp(loading, (std::string(d) + "/loading.bmp").c_str()); // for tests, which have no window
    }
    loading->last_batch = cur->id; image_use(loading, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); cur->present.src = loading; cur->present.rect = { { 0, 0 }, { loading->w, loading->h } }; cur->present.filter = true;
}
void pause_tick() { // queue thread
    const int want = wanted.load();
    if (want != 1) { if (screen) { image_release(screen); screen = nullptr; } return; } // LOADING is shown by flip_hidden
    const u64 now = gcm_time_ns(); if (screen && now - last_ns < 16000000) return; last_ns = now; pass_end();
    if (!screen) {
        u32 w, h; std::vector<u8> px = compose(w, h); screen = image_create({ VK_FORMAT_B8G8R8A8_UNORM, w, h, 1, 1, 1, 1, false, false, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT });
        ring_room(px.size() + 64, 0); RingPtr r = ring_alloc((u32)px.size(), 16); memcpy(r.p, px.data(), px.size()); VkBufferImageCopy c{}; c.bufferOffset = r.off; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { w, h, 1 };
        pre_upload(screen, { c });
        if (const char* d = getenv("KZ_SHOT_DIR"); d && getenv("KZ_SHOT")) image_to_bmp(screen, (std::string(d) + "/pause.bmp").c_str()); // for tests, which have no window
    }
    screen->last_batch = cur->id; image_use(screen, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false); cur->present.src = screen; cur->present.rect = { { 0, 0 }, { screen->w, screen->h } }; cur->present.filter = true; batch_submit();
}
}
void rsx_pause_screen(int state, bool keyboard) { rsx::keys = keyboard; rsx::wanted = state; }
void rsx_pause_progress(float done) { rsx::progress = done; }
