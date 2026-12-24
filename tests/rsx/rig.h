// Helpers shared by the renderer tests: a tiny assembler, command emission and pixel checks.
#pragma once
#include "host.h"
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
using namespace rsx;

extern u32 checks, failures; extern std::string scene;
inline void check(bool ok, const char* fmt, auto... a) { checks++; if (ok) return; if (++failures <= 60) { printf("FAIL %s: ", scene.c_str()); printf(fmt, a...); printf("\n"); } }
inline void M(u32 m, u32 v) { backend_method(m, v); }
inline void MF(u32 m, float v) { backend_method(m, std::bit_cast<u32>(v)); }
constexpr u32 L = LOCAL_EA, IO = 0x20000000;

// ---- fragment programs
struct FSrc { u32 type = 0, reg = 0, half = 0, swz = 0xE4, neg = 0, abs = 0; };
inline FSrc fr(u32 r, u32 swz = 0xE4) { return { 0, r, 0, swz }; } inline FSrc fh(u32 r, u32 swz = 0xE4) { return { 0, r, 1, swz }; } inline FSrc fin(u32 swz = 0xE4) { return { 1, 0, 0, swz }; } inline FSrc fk(u32 swz = 0xE4) { return { 2, 0, 0, swz }; }
struct FOp { u32 op, dst = 0, half = 0, mask = 15; FSrc a{}, b{}, c{}; u32 input = 0, tex = 0, prec = 0, sat = 0, cc_set = 0, cc = 7, no_dst = 0; float k[4]{}; u32 limit[3]{}; };
struct FProgram { // writes big-endian half-swapped microcode
    std::vector<u8> code; std::vector<u32> consts;
    void word(u32 v) { u32 s = v << 16 | v >> 16; for (int i = 3; i >= 0; i--) code.push_back((u8)(s >> (8 * i))); }
    FProgram& op(const FOp& o) {
        auto s = [](const FSrc& x, bool first) { return x.type | x.reg << 2 | x.half << 8 | x.swz << 9 | x.neg << 17 | (first ? 0 : x.abs << 18); };
        word(o.dst << 1 | o.half << 7 | o.cc_set << 8 | o.mask << 9 | o.input << 13 | o.tex << 17 | o.prec << 22 | (o.op & 63) << 24 | o.no_dst << 30 | o.sat << 31); word(s(o.a, true) | o.cc << 18 | 0xE4u << 21 | o.a.abs << 29); word(s(o.b, false) | (o.limit[0] | o.limit[1] << 3 | o.limit[2] << 6) << 19); word(s(o.c, false));
        if (o.a.type == 2 || o.b.type == 2 || o.c.type == 2) { consts.push_back((u32)code.size() / 16); for (float f : o.k) word(std::bit_cast<u32>(f)); } return *this;
    }
    void end() { size_t at = consts.empty() || consts.back() * 16 + 16 != code.size() ? code.size() - 16 : code.size() - 32; code[at + 1] |= 1; } // bit 0 of the first word sits in the second byte
    void put(u32 ea) { guest_write(ea, (u32)code.size()); memcpy(g_mem + ea, code.data(), code.size()); }
};
inline void put_f32(u32 ea, float v) { st32(g_mem + ea, std::bit_cast<u32>(v)); }
inline void use_fp(u32 ea, u32 control = 0x440) { M(SHADER_PROGRAM, (ea - L) | 1); M(SHADER_CONTROL, control); }

// ---- vertex programs: o[to] = v[from] for each pair
inline void use_pass_vp(std::initializer_list<std::pair<u32, u32>> moves) {
    M(VP_LOAD, 0); u32 n = 0; for (auto [to, from] : moves) { M(VP_UPLOAD, 0x401F9C6C); M(VP_UPLOAD, 0x0040000D | from << 8); M(VP_UPLOAD, 0x8106C083); M(VP_UPLOAD, 0x6041FF80 | to << 2 | (++n == moves.size())); } M(VP_START, 0);
}

// ---- state
inline void reset_state() { // a predictable starting point for each scene
    static const u32 r[][2] = { { ALPHA_TEST, 0 }, { BLEND_ENABLE, 0 }, { BLEND_ENABLE_MRT, 0 }, { COLOR_MASK, 0x01010101 }, { COLOR_MASK_MRT, 0xFFF0 }, { STENCIL_TEST, 0 }, { STENCIL_BACK, 0 }, { STENCIL_MASK, 255 }, { STENCIL_FUNC_MASK, 255 }, { DEPTH_TEST, 0 }, { DEPTH_WRITE, 0 }, { CULL_ENABLE, 0 }, { FRONT_FACE, 0x901 }, { CULL_FACE, 0x405 }, { POLY_OFFSET_FILL, 0 }, { LOGIC_OP_ENABLE, 0 }, { BOUNDS_TEST, 0 },
        { SHADER_PACKER, 0 }, { AA_CONTROL, 0xFFFF0000 }, { SHADER_WINDOW, 0 }, { RESTART_ENABLE, 0 }, { VB_BASE_INDEX, 0 }, { VB_BASE_OFFSET, 0 }, { FREQ_OPERATION, 0 }, { COUNT_ENABLE, 0 }, { DMA_COLOR_A, 0xFEED0000 }, { DMA_COLOR_B, 0xFEED0000 }, { DMA_COLOR_C, 0xFEED0000 }, { DMA_COLOR_D, 0xFEED0000 }, { DMA_ZETA, 0xFEED0000 }, { DMA_REPORT, 0x66626660 }, { RENDER_ENABLE, 0x01000000 } };
    for (auto& x : r) M(x[0], x[1]); for (u32 n = 0; n < 16; n++) { M(VTXFMT + n * 4, 2); M(TEX + n * 0x20 + 12, 0); }
}
struct Rt { u32 fmt = 8, w = 64, h = 64, aa = 0, zfmt = 2, pitch = 0, zpitch = 0, n = 1, type = 1; u32 ea[4] = { L + 0x1000000, L + 0x1400000, L + 0x1800000, L + 0x1C00000 }, zeta = L + 0x2000000; };
inline u32 fmt_bytes(u32 f) { return f == 12 ? 16 : f == 11 ? 8 : f == 3 ? 2 : 4; }
inline void use_rt(const Rt& r) {
    u32 sx = r.aa ? 2 : 1, p = r.pitch ? r.pitch : r.w * sx * fmt_bytes(r.fmt), z = r.zpitch ? r.zpitch : r.w * sx * (r.zfmt == 1 ? 2 : 4); static const u32 en[] = { 0, 1, 0x13, 0x17, 0x1F };
    M(RT_FORMAT, r.fmt | r.zfmt << 5 | r.type << 8 | r.aa << 12 | (r.type == 2 ? (u32)std::countr_zero(r.w) << 16 | (u32)std::countr_zero(r.h) << 24 : 0)); M(RT_HORIZ, r.w << 16); M(RT_VERT, r.h << 16); M(PITCH_A, p); M(PITCH_B, p); M(PITCH_C, p); M(PITCH_D, p); M(PITCH_ZETA, z); M(OFFSET_A, r.ea[0] - L); M(OFFSET_B, r.ea[1] - L); M(OFFSET_C, r.ea[2] - L); M(OFFSET_D, r.ea[3] - L); M(OFFSET_ZETA, r.zeta - L); M(RT_ENABLE, en[r.n]);
    M(SCISSOR_H, r.w << 16); M(SCISSOR_V, r.h << 16); M(VIEWPORT_H, r.w << 16); M(VIEWPORT_V, r.h << 16); MF(VIEWPORT_OFFSET, r.w / 2.f); MF(VIEWPORT_OFFSET + 4, r.h / 2.f); MF(VIEWPORT_OFFSET + 8, .5f); MF(VIEWPORT_SCALE, r.w / 2.f); MF(VIEWPORT_SCALE + 4, -(r.h / 2.f)); MF(VIEWPORT_SCALE + 8, .5f);
}
inline void clear_all(u32 color = 0, u32 depth = 0xFFFFFF00) { M(CLEAR_COLOR, color); M(CLEAR_DEPTH, depth); M(CLEAR_BUFFERS, 0xF3); }
inline void attr(u32 n, float x, float y = 0, float z = 0, float w = 1) { float v[4] = { x, y, z, w }; for (u32 i = 0; i < 4; i++) MF(0x1C00 + n * 16 + i * 4, v[i]); }
// A rectangle in pixels of the current target (top left origin) at window depth z, drawn with immediate vertices; other attributes keep their value.
inline void rect(float tw, float th, float x0, float y0, float x1, float y1, float z = .5f, float w = 1) {
    auto v = [&](float x, float y) { attr(0, (x / tw * 2 - 1) * w, (1 - y / th * 2) * w, (z * 2 - 1) * w, w); }; M(BEGIN_END, 8); v(x0, y0); v(x1, y0); v(x1, y1); v(x0, y1); M(BEGIN_END, 0);
}
inline u32 px(u32 ea, u32 pitch, u32 x, u32 y) { u32 a = ea + y * pitch + x * 4; guest_read(a, 4); return ld32(g_mem + a); }
inline float pf(u32 ea, u32 pitch, u32 x, u32 y, u32 c) { u32 a = ea + y * pitch + x * 16 + c * 4; guest_read(a, 4); return std::bit_cast<float>(ld32(g_mem + a)); }
inline bool near8(u32 a, u32 b, int tol) { for (int i = 0; i < 32; i += 8) if (std::abs((int)(a >> i & 255) - (int)(b >> i & 255)) > tol) return false; return true; }
struct Tex { u32 ea, fmt, w, h, pitch = 0, levels = 1, remap = 0xAAE4, wrap = 0x00030303, filter = 0x01012000, depth = 1, dim = 2, cube = 0, control = 0x80078000; }; // nearest filtering
inline void use_tex(u32 n, const Tex& t) {
    u32 b = TEX + n * 0x20; M(b, t.ea >= L ? t.ea - L : t.ea - IO); M(b + 4, (t.ea >= L ? 1 : 2) | t.cube << 2 | 8 | t.dim << 4 | t.fmt << 8 | t.levels << 16); M(b + 8, t.wrap); M(b + 12, t.control); M(b + 16, t.remap); M(b + 20, t.filter); M(b + 24, t.w << 16 | t.h); M(b + 28, 0); M(TEX_CONTROL3 + n * 4, t.pitch | t.depth << 20);
}
int program_tests(const char* pack, u32 limit);
