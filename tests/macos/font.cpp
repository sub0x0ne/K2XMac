#include "runtime.h"
#include <CoreText/CoreText.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "font:%d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main() {
    mem_init();
    mem_commit(0x20000, 0x10000);
    PPUContext c{};
    auto call = [&](const char* name, std::initializer_list<u64> args) {
        auto fn = import_lookup(name);
        if (!fn) { std::fprintf(stderr, "missing %s\n", name); std::exit(1); }
        std::copy(args.begin(), args.end(), c.r + 3);
        fn(c, g_mem);
        return u32(c.r[3]);
    };
    auto f32 = [](u32 addr) { return std::bit_cast<float>(ld32(g_mem + addr)); };
    constexpr u32 library = 0x20000, type = 0x20100, font = 0x20200, metrics = 0x20400;
    CHECK(!call("cellFontInitializeWithRevision", {0, 0}));
    CHECK(!call("cellFontInitLibraryFreeTypeWithRevision", {0, 0, library}));
    const u32 handle = ld32(g_mem + library);
    CHECK(handle);
    st32(g_mem + type + 4, 1); // Unicode map
    CHECK(!call("cellFontOpenFontset", {handle, type, font}));
    CHECK(f32(font + 4) == 16 && f32(font + 8) == 16);
    c.f[1].d = 32; c.f[2].d = 48;
    CHECK(!call("cellFontSetScalePixel", {font}));
    CHECK(!call("cellFontGetCharGlyphMetrics", {font, 'O', metrics}));
    CTFontRef system = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 2048, nullptr);
    CHECK(system);
    UniChar ch = 'O'; CGGlyph id;
    CHECK(CTFontGetGlyphsForCharacters(system, &ch, &id, 1));
    CGRect b = CTFontGetBoundingRectsForGlyphs(system, kCTFontOrientationHorizontal, &id, nullptr, 1);
    double advance = CTFontGetAdvancesForGlyphs(system, kCTFontOrientationHorizontal, &id, nullptr, 1);
    CFRelease(system);
    CHECK(f32(metrics) == b.size.width * 32 / 2048);
    CHECK(f32(metrics + 4) == b.size.height * 48 / 2048);
    CHECK(f32(metrics + 8) == CGRectGetMinX(b) * 32 / 2048);
    CHECK(f32(metrics + 12) == CGRectGetMaxY(b) * 48 / 2048);
    CHECK(f32(metrics + 16) == advance * 32 / 2048 && f32(metrics + 28) == 48);
    constexpr u32 result = 0x20500;
    CHECK(!call("cellFontGenerateCharGlyph", {font, 'O', result}));
    const u32 glyph = ld32(g_mem + result);
    CHECK(glyph == 0xE1000000 && g_mem[result] == 0xE1);
    CHECK(!std::memcmp(g_mem + metrics, g_mem + glyph + 8, 32));
    const u16 contours = ld16(g_mem + glyph + 0x28), points = ld16(g_mem + glyph + 0x2A);
    CHECK(contours == 2 && points >= 8);
    const u32 xy = ld32(g_mem + glyph + 0x2C), tags = ld32(g_mem + glyph + 0x30), ends = ld32(g_mem + glyph + 0x34);
    CHECK(xy == glyph + 0x40 && ends == xy + 8 * points && tags == ends + 2 * contours);
    CHECK(tags + points <= glyph + 0x4000);
    float left = INFINITY, right = -INFINITY, bottom = INFINITY, top = -INFINITY;
    unsigned first = 0;
    for (unsigned i = 0; i < contours; ++i) {
        unsigned last = ld16(g_mem + ends + 2 * i);
        CHECK(last > first && last < points && g_mem[tags + first] == 1);
        bool curved = false;
        for (unsigned j = first; j <= last; ++j) {
            CHECK(g_mem[tags + j] <= 1);
            curved |= !g_mem[tags + j];
            float x = f32(xy + j * 8), y = f32(xy + j * 8 + 4);
            CHECK(std::isfinite(x) && std::isfinite(y));
            if (g_mem[tags + j]) {
                left = std::min(left, x); right = std::max(right, x);
                bottom = std::min(bottom, y); top = std::max(top, y);
            }
        }
        CHECK(curved);
        first = last + 1;
    }
    CHECK(first == points);
    // The outer O reaches its extrema at on-curve points. Check y-up coordinates and scaling.
    CHECK(std::abs(left - f32(metrics + 8)) < 0.1f && std::abs(top - f32(metrics + 12)) < 0.1f);
    CHECK(std::abs(right - left - f32(metrics)) < 0.1f && std::abs(top - bottom - f32(metrics + 4)) < 0.1f);
    CHECK(!call("cellFontDeleteGlyph", {font, glyph}));
    CHECK(!call("cellFontGenerateCharGlyph", {font, ' ', result}));
    CHECK(ld32(g_mem + result) == glyph && !ld32(g_mem + glyph + 0x28) && f32(glyph + 24) > 0);
    CHECK(!call("cellFontDeleteGlyph", {font, glyph}));
    for (u32 invalid : {0x0378, 0xD800, 0xFDD0, 0xFFFF, 0x10000}) {
        CHECK(call("cellFontGetCharGlyphMetrics", {font, invalid, metrics}) == 0x80540023);
        CHECK(call("cellFontGenerateCharGlyph", {font, invalid, result}) == 0x80540023);
    }
    // A kana glyph requires the system font cascade rather than the UI face.
    CHECK(!call("cellFontGenerateCharGlyph", {font, 0x3042, result}));
    const u32 kana = ld32(g_mem + result);
    CHECK(ld16(g_mem + kana + 0x28) && ld16(g_mem + kana + 0x2A) && f32(kana + 24) > 0);
    CHECK(!call("cellFontDeleteGlyph", {font, kana}));
    CHECK(!call("cellFontCloseFont", {font}));
    CHECK(!call("cellFontEndLibrary", {handle}));
    CHECK(!call("cellFontEnd", {}));
}
