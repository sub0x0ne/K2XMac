// cellFont, as far as the engine uses it: glyph outlines from a system font set.
// The game draws its own text with vector fonts from its archive and turns to the system font for characters those lack. The console's
// system fonts are part of its firmware, not of the game, so installed host fonts stand in. Such characters therefore look slightly different
// from a PS3; each one is logged the first time it is used.
#include "hle.h"
#ifdef __APPLE__
#include <CoreText/CoreText.h>
#include <CoreGraphics/CoreGraphics.h>
#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#pragma comment(lib, "gdi32.lib")
#endif
#include <algorithm>
#include <mutex>
#include <set>
#include <vector>

static constexpr u32 ARENA = 0xE1000000, SLOT = 0x4000, SLOTS = 256; // one glyph per slot
static constexpr u32 NO_GLYPH = 0x80540023;
static constexpr int EM = 2048;
static std::mutex lock; static std::vector<u32> free_slots;

struct Pt { float x, y; u8 on; };
struct Glyph { float w, h, bx, by, adv; std::vector<Pt> pts; std::vector<u16> ends; };

static void close_contour(Glyph& g, size_t first) {
    // The guest closes contours implicitly.
    while (g.pts.size() > first + 1 && g.pts.back().on &&
           g.pts.back().x == g.pts[first].x && g.pts.back().y == g.pts[first].y) g.pts.pop_back();
    g.ends.push_back((u16)(g.pts.size() - 1));
}

#ifdef __APPLE__
struct Outline {
    Glyph& g;
    size_t first = 0;

    void close() {
        if (g.pts.size() > first) close_contour(g, first);
        first = g.pts.size();
    }
    void add(CGPoint p, u8 on = 1) { g.pts.push_back({float(p.x), float(p.y), on}); }

    // CFF fonts use cubics. Subdivide until the midpoint-matched quadratic
    // differs by less than 0.1 font unit per axis (error <= |third difference| / 20).
    void cubic(CGPoint a, CGPoint b, CGPoint c, CGPoint d) {
        if (std::abs(d.x - a.x + 3 * (b.x - c.x)) <= 2 && std::abs(d.y - a.y + 3 * (b.y - c.y)) <= 2) {
            add({(3 * (b.x + c.x) - a.x - d.x) / 4, (3 * (b.y + c.y) - a.y - d.y) / 4}, 0);
            add(d);
            return;
        }
        auto mid = [](CGPoint p, CGPoint q) { return CGPoint{(p.x + q.x) / 2, (p.y + q.y) / 2}; };
        CGPoint ab = mid(a, b), bc = mid(b, c), cd = mid(c, d);
        CGPoint left = mid(ab, bc), right = mid(bc, cd), center = mid(left, right);
        cubic(a, ab, left, center);
        cubic(center, right, cd, d);
    }
    static void visit(void* data, const CGPathElement* element) {
        auto& out = *static_cast<Outline*>(data);
        auto* p = element->points;
        switch (element->type) {
        case kCGPathElementMoveToPoint: out.close(); out.add(p[0]); break;
        case kCGPathElementAddLineToPoint: out.add(p[0]); break;
        case kCGPathElementAddQuadCurveToPoint: out.add(p[0], 0); out.add(p[1]); break;
        case kCGPathElementAddCurveToPoint: {
            auto a = out.g.pts.back();
            out.cubic({a.x, a.y}, p[0], p[1], p[2]);
            break;
        }
        case kCGPathElementCloseSubpath: out.close(); break;
        }
    }
};

static bool load_glyph(wchar_t ch, Glyph& g) {
    // Reject lone surrogates and BMP noncharacters even if a font maps them.
    if ((ch >= 0xD800 && ch <= 0xDFFF) || (ch >= 0xFDD0 && ch <= 0xFDEF) || ch >= 0xFFFE) return false;
    UniChar c = static_cast<UniChar>(ch);
    CTFontRef font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, EM, nullptr);
    if (!font) return false;
    CGGlyph id;
    if (!CTFontGetGlyphsForCharacters(font, &c, &id, 1) || !id) {
        CFStringRef text = CFStringCreateWithCharacters(nullptr, &c, 1);
        CTFontRef fallback = text ? CTFontCreateForString(font, text, CFRangeMake(0, 1)) : nullptr;
        if (text) CFRelease(text);
        CFRelease(font);
        if (!fallback) return false;
        font = fallback;
        // LastResort maps missing characters to generic placeholder outlines.
        CFStringRef name = CTFontCopyPostScriptName(font);
        bool placeholder = CFEqual(name, CFSTR("LastResort"));
        CFRelease(name);
        if (placeholder || !CTFontGetGlyphsForCharacters(font, &c, &id, 1) || !id) {
            CFRelease(font);
            return false;
        }
    }
    CGRect b = CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationHorizontal, &id, nullptr, 1);
    double advance = CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &id, nullptr, 1);
    g = {float(b.size.width), float(b.size.height), float(CGRectGetMinX(b)), float(CGRectGetMaxY(b)), float(advance), {}, {}};
    CGPathRef path = CTFontCreatePathForGlyph(font, id, nullptr);
    CFRelease(font);
    if (path) {
        Outline out{g};
        CGPathApply(path, &out, Outline::visit);
        out.close();
        CGPathRelease(path);
    }
    return !g.ends.empty() || CGRectIsEmpty(b); // spaces have an advance but no outline
}
#else
static bool load_glyph(wchar_t ch, Glyph& g) { // in font units, y up
    static HDC dc = CreateCompatibleDC(nullptr); static std::vector<HFONT> fonts;
    if (fonts.empty()) for (auto n : { L"Segoe UI", L"Yu Gothic UI", L"Malgun Gothic", L"Microsoft YaHei UI", L"Segoe UI Symbol" })
        fonts.push_back(CreateFontW(-EM, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_ONLY_PRECIS, 0, 0, 0, n));
    for (HFONT f : fonts) {
        SelectObject(dc, f); WORD gi = 0xFFFF;
        if (GetGlyphIndicesW(dc, &ch, 1, &gi, GGI_MARK_NONEXISTING_GLYPHS) == GDI_ERROR || gi == 0xFFFF) continue;
        GLYPHMETRICS m; MAT2 id = { {0, 1}, {0, 0}, {0, 0}, {0, 1} }; UINT fmt = GGO_NATIVE | GGO_UNHINTED | GGO_GLYPH_INDEX;
        DWORD n = GetGlyphOutlineW(dc, gi, fmt, &m, 0, nullptr, &id); if (n == GDI_ERROR) continue;
        std::vector<u8> b(n); if (n && GetGlyphOutlineW(dc, gi, fmt, &m, n, b.data(), &id) == GDI_ERROR) continue;
        auto fx = [](FIXED v) { return v.value + v.fract / 65536.0f; };
        g = { (float)(n ? m.gmBlackBoxX : 0), (float)(n ? m.gmBlackBoxY : 0), (float)m.gmptGlyphOrigin.x, (float)m.gmptGlyphOrigin.y, (float)m.gmCellIncX, {}, {} };
        for (size_t at = 0; at + sizeof(TTPOLYGONHEADER) <= n;) {
            auto* h = (TTPOLYGONHEADER*)&b[at]; size_t end = at + h->cb, first = g.pts.size(); if (h->cb < sizeof *h || end > n) return false;
            g.pts.push_back({ fx(h->pfxStart.x), fx(h->pfxStart.y), 1 });
            for (size_t p = at + sizeof *h; p < end;) {
                auto* c = (TTPOLYCURVE*)&b[p]; if (c->wType != TT_PRIM_LINE && c->wType != TT_PRIM_QSPLINE) return false;
                for (int i = 0; i < c->cpfx; i++) g.pts.push_back({ fx(c->apfx[i].x), fx(c->apfx[i].y), (u8)(c->wType == TT_PRIM_LINE || i == c->cpfx - 1) });
                p += sizeof(TTPOLYCURVE) + (c->cpfx - 1) * sizeof(POINTFX);
            }
            close_contour(g, first); at = end;
        }
        return true;
    }
    return false;
}
#endif
static float rf(u32 a) { return std::bit_cast<float>(ld32(P(a))); }
static void wf(u32 a, float v) { st32(P(a), std::bit_cast<u32>(v)); }
static void put_metrics(u32 o, const Glyph& g, float sx, float sy) { // {w, h, horizontal {x, y, advance}, vertical {x, y, advance}}
    wf(o, g.w * sx); wf(o + 4, g.h * sy); wf(o + 8, g.bx * sx); wf(o + 12, g.by * sy); wf(o + 16, g.adv * sx);
    wf(o + 20, -g.w * sx / 2); wf(o + 24, 0); wf(o + 28, EM * sy);
}

HLE(cellFontInitializeWithRevision) {
    std::lock_guard g(lock); if (free_slots.empty()) { mem_commit(ARENA, SLOT * SLOTS); for (u32 i = SLOTS; i--;) free_slots.push_back(ARENA + i * SLOT); } RET(OK);
}
HLE(cellFontEnd) { RET(OK); }
HLE(cellFontInitLibraryFreeTypeWithRevision) { st32(P(A(2)), ARENA); RET(OK); } // (revision, config*, library**): an opaque non-null handle
HLE(cellFontEndLibrary) { RET(OK); }
HLE(cellFontOpenFontset) { // (library, {type, map}*, font*): the font keeps its scale at +4 and +8
    u32 t = A32(1), f = A32(2); if (ld32(P(t + 4)) != 1) kz_fatal(&ctx, "cellFontOpenFontset: character map %u is not Unicode", ld32(P(t + 4)));
    kz_log("system font set %X opened: host fonts stand in for the console's", ld32(P(t))); wf(f + 4, 16); wf(f + 8, 16); RET(OK);
}
HLE(cellFontCloseFont) { RET(OK); }
HLE(cellFontSetScalePixel) { u32 f = A32(0); wf(f + 4, (float)ctx.f[1].d); wf(f + 8, (float)ctx.f[2].d); RET(OK); }
HLE(cellFontGetCharGlyphMetrics) { // (font, code, metrics*)
    std::lock_guard l(lock); Glyph g; if (A32(1) > 0xFFFF || !load_glyph((wchar_t)A32(1), g)) RET(NO_GLYPH);
    put_metrics(A32(2), g, rf(A32(0) + 4) / EM, rf(A32(0) + 8) / EM); RET(OK);
}
HLE(cellFontGenerateCharGlyph) { // (font, code, glyph**)
    std::lock_guard l(lock); u32 code = A32(1); Glyph g; bool ok = code <= 0xFFFF && load_glyph((wchar_t)code, g);
    static std::set<u32> seen; if (seen.insert(code).second) kz_log("system font used for character U+%04X%s", code, ok ? "" : " (no glyph)");
    if (!ok) RET(NO_GLYPH);
    size_t nv = g.pts.size(), nc = g.ends.size(); if (0x40 + nv * 9 + nc * 2 + 2 > SLOT) { kz_log("glyph U+%04X is too complex (%zu points)", code, nv); RET(NO_GLYPH); }
    if (free_slots.empty()) kz_fatal(&ctx, "all %u glyph slots are in use", SLOTS);
    u32 o = free_slots.back(); free_slots.pop_back(); float sx = rf(A32(0) + 4) / EM, sy = rf(A32(0) + 8) / EM;
    u32 vx = o + 0x40, ci = vx + (u32)nv * 8, tg = ci + (u32)nc * 2; memset(P(o), 0, 0x40);
    put_metrics(o + 8, g, sx, sy);
    st16(P(o + 0x28), (u16)nc); st16(P(o + 0x2A), (u16)nv); st32(P(o + 0x2C), vx); st32(P(o + 0x30), tg); st32(P(o + 0x34), ci);
    for (u32 i = 0; i < nv; i++) { wf(vx + i * 8, g.pts[i].x * sx); wf(vx + i * 8 + 4, g.pts[i].y * sy); st8(P(tg + i), g.pts[i].on); }
    for (u32 i = 0; i < nc; i++) st16(P(ci + i * 2), g.ends[i]);
    st32(P(A(2)), o); RET(OK);
}
HLE(cellFontDeleteGlyph) { // (font, glyph*)
    std::lock_guard l(lock); u32 g = A32(1); if (g < ARENA || g >= ARENA + SLOT * SLOTS || g % SLOT || std::count(free_slots.begin(), free_slots.end(), g)) kz_fatal(&ctx, "cellFontDeleteGlyph: %08X is not a live glyph", g);
    free_slots.push_back(g); RET(OK);
}
