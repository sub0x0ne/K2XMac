// Unpacking (RFC 1950, 1951): entries of the game's PSARC archives.
#pragma once
#include "runtime.h"
#include <cstring>
#include <vector>

struct Inflate {
    const u8* p, * e; u32 bits = 0, n = 0; bool bad = false; std::vector<u8>& o;
    u32 get(u32 k) { while (n < k) { if (p == e) { bad = true; return 0; } bits |= (u32)*p++ << n; n += 8; } u32 v = bits & ((1u << k) - 1); bits >>= k; n -= k; return v; }
    struct Huff { u16 count[16]{}, sym[288]; };
    static void build(Huff& h, const u8* len, u32 k) { memset(h.count, 0, sizeof h.count); for (u32 i = 0; i < k; i++) h.count[len[i]]++; h.count[0] = 0; u16 at[16]{}; for (int i = 1; i < 15; i++) at[i + 1] = at[i] + h.count[i]; for (u32 i = 0; i < k; i++) if (len[i]) h.sym[at[len[i]]++] = (u16)i; }
    u32 decode(const Huff& h) { int code = 0, first = 0, index = 0; for (int l = 1; l < 16; l++) { code |= get(1); if (bad) return 0; int c = h.count[l]; if (code - c < first) return h.sym[index + code - first]; index += c; first = (first + c) << 1; code <<= 1; } bad = true; return 0; }
    void codes(const Huff& lit, const Huff& dist) {
        static const u16 lb[] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 }, db[] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
        static const u8 le[] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 }, de[] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
        while (!bad) {
            u32 s = decode(lit); if (s < 256) { o.push_back((u8)s); continue; } if (s == 256) return; s -= 257; if (s >= 29) { bad = true; return; }
            u32 len = lb[s] + get(le[s]), d = decode(dist); if (d >= 30) { bad = true; return; } size_t back = db[d] + get(de[d]); if (back > o.size()) { bad = true; return; } while (len--) o.push_back(o[o.size() - back]);
        }
    }
    bool run() {
        if (e - p < 6 || (p[0] & 15) != 8 || (p[0] << 8 | p[1]) % 31 || p[1] & 32) return false; p += 2; return blocks();
    }
    bool blocks() {
        for (bool last = false; !last && !bad;) {
            last = get(1); u32 type = get(2);
            if (type == 0) { bits = n = 0; if (e - p < 4) return false; u32 len = p[0] | p[1] << 8; p += 4; if ((size_t)(e - p) < len) return false; o.insert(o.end(), p, p + len); p += len; }
            else if (type == 1) { u8 l[320]; for (int i = 0; i < 288; i++) l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8; memset(l + 288, 5, 30); Huff a, b; build(a, l, 288); build(b, l + 288, 30); codes(a, b); }
            else if (type == 2) {
                u32 hl = get(5) + 257, hd = get(5) + 1, hc = get(4) + 4; static const u8 ord[] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 }; u8 l[320]{}; for (u32 i = 0; i < hc; i++) l[ord[i]] = (u8)get(3); Huff c, a, b; build(c, l, 19); memset(l, 0, sizeof l); if (hl > 286 || hd > 30) return false;
                for (u32 i = 0; i < hl + hd && !bad;) { u32 s = decode(c), r; u8 v = 0; if (s < 16) { l[i++] = (u8)s; continue; } if (s == 16) { if (!i) return false; v = l[i - 1]; r = 3 + get(2); } else r = s == 17 ? 3 + get(3) : 11 + get(7); if (i + r > hl + hd) return false; while (r--) l[i++] = v; }
                build(a, l, hl); build(b, l + hl, hd); codes(a, b);
            } else return false;
        }
        return !bad;
    }
};
