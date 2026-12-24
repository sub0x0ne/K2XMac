#include "eval.h"
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if !defined(__aarch64__)
#include <immintrin.h>
#endif
namespace ref {
#if defined(__aarch64__)
static u16 to_half(float v) { return std::bit_cast<u16>((_Float16)v); }
static float from_half(u16 h) { return (float)std::bit_cast<_Float16>(h); }
#else
static u16 to_half(float v) { return (u16)_mm_extract_epi16(_mm_cvtps_ph(_mm_set_ss(v), 0), 0); }
static float from_half(u16 h) { return _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128(h))); }
#endif
float half_round(float v) { return from_half(to_half(v)); }
static float sat(float v) { return v > 0 ? v < 1 ? v : 1.f : 0.f; }    // NaN gives 0
static float lim(float v, float a, float b) { return v > a ? v < b ? v : b : a; }
static bool test(u32 cc, float v) { switch (cc) { case 0: return false; case 1: return v < 0; case 2: return v == 0; case 3: return v <= 0; case 4: return v > 0; case 5: return v != 0; case 6: return v >= 0; default: return true; } }
[[noreturn]] static void bad(const char* w, u32 v) { fprintf(stderr, "reference evaluator: %s %X\n", w, v); exit(4); }

struct Regs {
    u32 r[64][4]{}; float cc[2][4]{};
    float full(u32 n, u32 c) const { return std::bit_cast<float>(r[n][c]); }
    float half(u32 n, u32 c) const { u32 w = r[n / 2][(n & 1) * 2 + c / 2]; return from_half((u16)(c & 1 ? w >> 16 : w)); }
    void set_half(u32 n, u32 c, float v) { u32& w = r[n / 2][(n & 1) * 2 + c / 2]; u32 h = to_half(v); w = c & 1 ? (w & 0xFFFF) | h << 16 : (w & 0xFFFF0000) | h; }
};
static u32 word(const u8* p) { return (u32)(p[2] << 8 | p[3]) << 16 | (u32)(p[0] << 8 | p[1]); }

void fragment(const u8* code, u32 control, const Pixel in[4], Result out[4], const Texture& tex, Noise& nz) {
    Regs g[4]; bool dead[4]{}; u32 wrote_r[64]{}, wrote_h[64]{};
    for (u32 q = 0;; q++) {
        const u8* p = code + q * 16; u32 w[4] = { word(p), word(p + 4), word(p + 8), word(p + 12) }; u32 op = (w[0] >> 24 & 63) | (w[2] >> 31 << 6); if (op >= 0x40) bad("flow control", op);
        u32 cond = w[1] >> 18 & 7, swc = w[1] >> 21 & 255, cr = w[1] >> 31; bool have_const = false; int ns = 0;
        switch (op) { case 0x00: case 0x12: case 0x20: case 0x21: case 0x3D: case 0x3E: ns = 0; break; case 0x04: case 0x1F: case 0x2E: case 0x19: ns = 3; break;
        case 0x02: case 0x03: case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F: case 0x26: case 0x2F: case 0x31: case 0x36: case 0x38: case 0x3A: case 0x3B: ns = 2; break; default: ns = 1; }
        for (int k = 0; k < ns; k++) have_const |= (w[1 + k] & 3) == 2;
        const u8* cp = p + 16; float k4[4]; if (have_const) for (int i = 0; i < 4; i++) k4[i] = std::bit_cast<float>(word(cp + i * 4));
        float a[4][3][4]{}; // lane, operand, component
        for (int L = 0; L < 4; L++) for (int k = 0; k < ns; k++) {
            u32 s = w[1 + k], type = s & 3, reg = s >> 2 & 63; bool hf = s >> 8 & 1, neg = s >> 17 & 1, ab = k ? s >> 18 & 1 : s >> 29 & 1; u32 pr = w[2] >> (19 + 3 * k) & 7, inp = w[0] >> 13 & 15;
            for (int c = 0; c < 4; c++) { u32 z = s >> (9 + 2 * c) & 3; float v;
                if (type == 0) v = hf ? g[L].half(reg, z) : g[L].full(reg, z); else if (type == 1) { v = in[L].in[inp][z]; if (w[3] >> 31) v *= in[L].in[0][3]; } else if (type == 2) v = k4[z]; else bad("source type", type);
                if (ab) v = std::fabs(v); if (pr == 2) v = lim(std::nearbyintf(v * 1024) / 1024, -2, 2047 / 1024.f); if (pr == 3) v = lim(std::nearbyintf(v * 256) / 256, -1, 1); if (pr == 4) v = lim(v, 0, 1); a[L][k][c] = neg ? -v : v; }
        }
        float res[4][4]{}; u32 bits[4]{}; bool packed = false;
        for (int L = 0; L < 4; L++) {
            float* A = a[L][0], * B = a[L][1], * C = a[L][2], * R = res[L]; auto all = [&](float v) { for (int c = 0; c < 4; c++) R[c] = v; }; auto dot = [&](int n) { float s = 0; for (int c = 0; c < n; c++) s = c ? s + A[c] * B[c] : A[c] * B[c]; return s; };
            switch (op) {
            case 0x00: case 0x12: case 0x3D: case 0x3E: break;
            case 0x01: for (int c = 0; c < 4; c++) R[c] = A[c]; break; case 0x02: for (int c = 0; c < 4; c++) R[c] = nz.rel(A[c] * B[c], 1); break; case 0x03: for (int c = 0; c < 4; c++) R[c] = nz.rel(A[c] + B[c], 1); break;
            case 0x04: for (int c = 0; c < 4; c++) R[c] = nz.rel(nz.rel(A[c] * B[c], 1) + C[c], 1); break; case 0x05: all(nz.rel(dot(3), 2)); break; case 0x06: all(nz.rel(dot(4), 2)); break; case 0x38: all(nz.rel(dot(2), 2)); break;
            case 0x07: R[0] = 1; R[1] = A[1] * B[1]; R[2] = A[2]; R[3] = B[3]; break; case 0x08: for (int c = 0; c < 4; c++) R[c] = std::fmin(A[c], B[c]); break; case 0x09: for (int c = 0; c < 4; c++) R[c] = std::fmax(A[c], B[c]); break;
            case 0x0A: for (int c = 0; c < 4; c++) R[c] = A[c] < B[c]; break; case 0x0B: for (int c = 0; c < 4; c++) R[c] = A[c] >= B[c]; break; case 0x0C: for (int c = 0; c < 4; c++) R[c] = A[c] <= B[c]; break; case 0x0D: for (int c = 0; c < 4; c++) R[c] = A[c] > B[c]; break; case 0x0E: for (int c = 0; c < 4; c++) R[c] = A[c] != B[c]; break; case 0x0F: for (int c = 0; c < 4; c++) R[c] = A[c] == B[c]; break;
            case 0x10: for (int c = 0; c < 4; c++) R[c] = A[c] - std::floor(A[c]); break; case 0x11: for (int c = 0; c < 4; c++) R[c] = std::floor(A[c]); break;
            case 0x15: for (int c = 0; c < 4; c++) R[c] = a[L | 1][0][c] - a[L & ~1][0][c]; break; case 0x16: for (int c = 0; c < 4; c++) R[c] = a[L | 2][0][c] - a[L & ~2][0][c]; break;
            case 0x17: tex(w[0] >> 17 & 15, A, R); break; case 0x18: { float t[4] = { A[0] / A[3], A[1] / A[3], A[2] / A[3], 1 }; tex(w[0] >> 17 & 15, t, R); break; }
            case 0x1A: all(nz.rel(1 / A[0], 3)); break; case 0x1B: all(nz.rel(1 / std::sqrt(std::fabs(A[0])), 3)); break; case 0x1C: all(nz.rel(std::exp2(A[0]), 4 + 2 * std::fabs(A[0]))); break; case 0x1D: all(nz.abs(nz.rel(std::log2(std::fabs(A[0])), 4), 5e-7f)); break;
            case 0x1E: R[0] = 1; R[1] = std::fmax(A[0], 0.f); R[2] = A[0] > 0 ? nz.rel(std::pow(std::fmax(A[1], 0.f), A[3]), 16) : 0; R[3] = 1; break; case 0x1F: for (int c = 0; c < 4; c++) R[c] = nz.rel(A[c] * B[c] + (1 - A[c]) * C[c], 2); break; case 0x20: all(1); break; case 0x21: all(0); break; case 0x22: all(nz.abs(std::cos(A[0]), 1e-3f)); break; case 0x23: all(nz.abs(std::sin(A[0]), 1e-3f)); break;
            case 0x24: packed = true; bits[L] = to_half(A[0]) | (u32)to_half(A[1]) << 16; break; case 0x25: { u32 b = std::bit_cast<u32>(A[0]); for (int c = 0; c < 4; c++) R[c] = from_half((u16)(c & 1 ? b >> 16 : b)); break; }
            case 0x27: packed = true; for (int c = 0; c < 4; c++) bits[L] |= (u32)std::nearbyintf(sat(A[c]) * 255) << (8 * c); break; case 0x28: { u32 b = std::bit_cast<u32>(A[0]); for (int c = 0; c < 4; c++) R[c] = (b >> (8 * c) & 255) / 255.f; break; }
            case 0x26: all(nz.rel(std::pow(A[0], B[0]), 16)); break; case 0x2E: all(A[0] * B[0] + A[1] * B[1] + C[0]); break;
            case 0x39: { float l = nz.rel(1 / std::sqrt(A[0] * A[0] + A[1] * A[1] + A[2] * A[2]), 4); for (int c = 0; c < 3; c++) R[c] = A[c] * l; R[3] = 0; break; } case 0x36: { float nd = A[0] * B[0] + A[1] * B[1] + A[2] * B[2], nn = A[0] * A[0] + A[1] * A[1] + A[2] * A[2]; for (int c = 0; c < 3; c++) R[c] = nz.rel(2 * nd / nn * A[c] - B[c], 4); R[3] = 0; break; }
            case 0x3A: for (int c = 0; c < 4; c++) R[c] = nz.rel(A[c] / B[0], 3); break; case 0x3B: { float d = nz.rel(1 / std::sqrt(std::fabs(B[0])), 3); for (int c = 0; c < 4; c++) R[c] = A[c] == 0 ? 0 : nz.rel(A[c] * d, 1); break; }
            case 0x3C: R[0] = 1; R[1] = std::fmax(A[1], 0.f); R[2] = A[1] > 0 ? std::exp2(A[3]) : 0; R[3] = 1; break;
            default: bad("opcode", op);
            }
        }
        // the unpack instructions read bits, which passing through a float register keeps on x86
        if (op == 0x12) { for (int L = 0; L < 4; L++) for (int c = 0; c < 4; c++) if (test(cond, g[L].cc[cr][swc >> (2 * c) & 3])) dead[L] = true; }
        else if (op && op != 0x3D && op != 0x3E) {
            static const float sc[8] = { 1, 2, 4, 8, 1, .5f, .25f, .125f }; bool dh = w[0] >> 7 & 1, no = w[0] >> 30 & 1; u32 dst = w[0] >> 1 & 63, pr = w[0] >> 22 & 3; if (!no && (w[0] >> 9 & 15)) (dh ? wrote_h : wrote_r)[dst] = 1;
            for (int L = 0; L < 4; L++) { bool on[4]; for (int c = 0; c < 4; c++) on[c] = (w[0] >> (9 + c) & 1) && test(cond, g[L].cc[cr][swc >> (2 * c) & 3]);
                for (int c = 0; c < 4; c++) if (on[c]) { float v = res[L][c];
                    if (packed) { if (!no) g[L].r[dst][c] = bits[L]; if (w[0] >> 8 & 1) g[L].cc[w[1] >> 30 & 1][c] = std::bit_cast<float>(bits[L]); continue; }
                    if (w[0] >> 21 & 1) v = v * 2 - 1; v *= sc[w[2] >> 28 & 7]; if (w[0] >> 31) v = sat(v); else if (pr == 2) v = lim(std::nearbyintf(v * 1024) / 1024, -2, 2047 / 1024.f); else if (pr == 3) v = lim(std::nearbyintf(v * 256) / 256, -1, 1);
                    if (pr == 1 || (dh && pr == 0)) v = half_round(v);
                    if (!no) { if (dh) g[L].set_half(dst, c, v); else g[L].r[dst][c] = v != v ? 0x7FFF7FFF : std::bit_cast<u32>(v); } if (w[0] >> 8 & 1) g[L].cc[w[1] >> 30 & 1][c] = v; } }
        }
        bool end = w[0] & 1; if (have_const) q++; if (end) break;
    }
    static const u32 rw[4] = { 0, 2, 3, 4 }, rh[4] = { 0, 4, 6, 8 }; bool wide = control & 0x40;
    for (int L = 0; L < 4; L++) { out[L].written = 0; for (int t = 0; t < 4; t++) { if (wide ? wrote_r[rw[t]] || wrote_h[rw[t] * 2] || wrote_h[rw[t] * 2 + 1] : wrote_h[rh[t]] || wrote_r[rh[t] / 2]) out[L].written |= 1u << t; for (int c = 0; c < 4; c++) out[L].color[t][c] = wide ? g[L].full(rw[t], c) : g[L].half(rh[t], c); } out[L].depth = g[L].full(1, 2); out[L].killed = dead[L]; }
}

void vertex(const u8* code, u32 count, const float in[16][4], const float konst[512][4], Vertex& o, Noise& nz) {
    float t[64][4]{}, cc[2][4]{}; int addr[2][4]{}; for (auto& r : o.out) { r[0] = r[1] = r[2] = 0; r[3] = 1; } o.written = 0;
    auto mul = [&](float a, float b) { return a == 0 || b == 0 ? 0.f : a * b; };
    for (u32 n = 0; n < count; n++) {
        u32 w[4]; for (int i = 0; i < 4; i++) w[i] = (u32)code[n * 16 + i * 4] << 24 | code[n * 16 + i * 4 + 1] << 16 | code[n * 16 + i * 4 + 2] << 8 | code[n * 16 + i * 4 + 3];
        u32 s[3] = { (w[1] & 255) << 9 | w[2] >> 23, w[2] >> 6 & 0x1FFFF, (w[2] & 63) << 11 | w[3] >> 21 }; float a[3][4]; u32 vop = w[1] >> 22 & 31, sop = w[1] >> 27;
        for (int k = 0; k < 3; k++) for (int c = 0; c < 4; c++) { u32 z = s[k] >> (14 - 2 * c) & 3, ty = s[k] & 3; float v = 0; if (ty == 1) v = t[s[k] >> 2 & 63][z]; else if (ty == 2) v = in[w[1] >> 8 & 15][z]; else if (ty == 3) { int i = w[1] >> 12 & 1023; if (w[3] & 2) i += addr[w[0] >> 24 & 1][w[0] & 3]; v = konst[i & 511][z]; } if (w[0] >> (21 + k) & 1) v = std::fabs(v); a[k][c] = s[k] >> 16 & 1 ? -v : v; }
        float* A = a[0], * B = a[1], * C = a[2], V[4]{}, S[4]{}; auto all = [](float* R, float v) { for (int c = 0; c < 4; c++) R[c] = v; };
        switch (vop) {
        case 0: break; case 1: memcpy(V, A, 16); break; case 2: for (int c = 0; c < 4; c++) V[c] = nz.rel(mul(A[c], B[c]), 1); break; case 3: for (int c = 0; c < 4; c++) V[c] = nz.rel(A[c] + C[c], 1); break; case 4: for (int c = 0; c < 4; c++) V[c] = nz.rel(mul(A[c], B[c]) + C[c], 1); break;
        case 5: all(V, nz.rel(mul(A[0], B[0]) + mul(A[1], B[1]) + mul(A[2], B[2]), 1)); break; case 6: all(V, mul(A[0], B[0]) + mul(A[1], B[1]) + mul(A[2], B[2]) + B[3]); break; case 7: all(V, nz.rel(mul(A[0], B[0]) + mul(A[1], B[1]) + mul(A[2], B[2]) + mul(A[3], B[3]), 1)); break;
        case 8: V[0] = 1; V[1] = mul(A[1], B[1]); V[2] = A[2]; V[3] = B[3]; break; case 9: for (int c = 0; c < 4; c++) V[c] = std::fmin(A[c], B[c]); break; case 10: for (int c = 0; c < 4; c++) V[c] = std::fmax(A[c], B[c]); break;
        case 11: for (int c = 0; c < 4; c++) V[c] = A[c] < B[c]; break; case 12: for (int c = 0; c < 4; c++) V[c] = A[c] >= B[c]; break; case 13: case 23: for (int c = 0; c < 4; c++) if (w[3] >> (16 - c) & 1) addr[w[0] >> 15 & 1][c] = (int)(vop == 13 ? std::floor(A[c]) : std::nearbyintf(A[c])); break;
        case 14: for (int c = 0; c < 4; c++) V[c] = A[c] - std::floor(A[c]); break; case 15: for (int c = 0; c < 4; c++) V[c] = std::floor(A[c]); break; case 16: for (int c = 0; c < 4; c++) V[c] = A[c] == B[c]; break; case 17: break; case 18: for (int c = 0; c < 4; c++) V[c] = A[c] > B[c]; break; case 19: for (int c = 0; c < 4; c++) V[c] = A[c] <= B[c]; break; case 20: for (int c = 0; c < 4; c++) V[c] = A[c] != B[c]; break; case 21: all(V, 1); break; case 22: for (int c = 0; c < 4; c++) V[c] = (float)((A[c] > 0) - (A[c] < 0)); break;
        default: bad("vertex opcode", vop);
        }
        float x = C[0];
        switch (sop) { case 0: break; case 1: memcpy(S, C, 16); break; case 2: all(S, nz.rel(1 / x, 3)); break; case 4: all(S, nz.rel(1 / std::sqrt(std::fabs(x)), 3)); break; case 13: all(S, nz.abs(nz.rel(std::log2(std::fabs(x)), 4), 5e-7f)); break; case 14: all(S, nz.rel(std::exp2(x), 4 + 2 * std::fabs(x))); break; case 15: all(S, nz.abs(std::sin(x), 1e-3f)); break; case 16: all(S, nz.abs(std::cos(x), 1e-3f)); break; default: bad("scalar opcode", sop); }
        if (w[0] >> 26 & 1) for (int c = 0; c < 4; c++) { V[c] = sat(V[c]); S[c] = sat(S[c]); }
        u32 cr = w[0] >> 25 & 1, cond = w[0] >> 13 & 1 ? w[0] >> 10 & 7 : 7, dst = w[3] >> 2 & 31, vt = w[0] >> 15 & 63, st = w[3] >> 7 & 63; bool vo = w[0] >> 30 & 1, set = w[0] >> 14 & 1 || w[0] >> 29 & 1, vl = vop && vop != 13 && vop != 23; bool on[4]; for (int c = 0; c < 4; c++) on[c] = test(cond, cc[cr][w[0] >> (8 - 2 * c) & 3]);
        for (int c = 0; c < 4; c++) if (on[c] && vl && w[3] >> (16 - c) & 1) { if (vo && dst < 16) o.out[dst][c] = V[c]; if (vt != 63) t[vt][c] = V[c]; if (set) cc[cr][c] = V[c]; }
        for (int c = 0; c < 4; c++) if (on[c] && sop && w[3] >> (20 - c) & 1) { if (!vo && dst < 16) o.out[dst][c] = S[c]; if (st != 63) t[st][c] = S[c]; if (set && !vl) cc[cr][c] = S[c]; }
        if (dst < 16 && ((vo && vop) || (!vo && sop))) o.written |= 1u << dst;
        if (w[3] & 1) break;
    }
}
}
