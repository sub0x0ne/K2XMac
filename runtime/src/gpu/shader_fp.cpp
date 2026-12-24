// Fragment microcode to SPIR-V.
//
// The register file is modelled bit-exactly: Rn is four 32-bit components, and H(2n), H(2n+1) are the fp16 halves of the
// same storage. Each component remembers which views of its bits are already available, so a value is re-packed only when the
// program really reads it through the other view.
#include <set>
#include "shader.h"
#include "spirv.h"
#include <algorithm>
#include <cstdio>
using spvb::Id; using spvb::Words;

namespace rsx {
namespace {
enum Op : u32 { NOP = 0, MOV, MUL, ADD, MAD, DP3, DP4, DST, MIN, MAX, SLT, SGE, SLE, SGT, SNE, SEQ, FRC, FLR, KIL, PK4, UP4, DDX, DDY, TEX, TXP, TXD, RCP, RSQ, EX2, LG2, LIT, LRP,
    STR = 0x20, SFL, COS, SIN, PK2, UP2, POW, PKB, UPB, PK16, UP16, BEM, PKG, UPG, DP2A, TXL, TXB = 0x31, TEXBEM = 0x33, TXPBEM, BEMLUM, REFL, TIMESWTEX, DP2, NRM, DIV, DIVSQ, LIF, FENCT, FENCB,
    BRK = 0x40, CAL, IFE, LOOP, REP, RET };
int sources(u32 op) {
    switch (op) {
    case NOP: case KIL: case STR: case SFL: case FENCT: case FENCB: return 0;
    case MOV: case FRC: case FLR: case PK4: case UP4: case DDX: case DDY: case TEX: case TXP: case RCP: case RSQ: case EX2: case LG2: case LIT: case COS: case SIN:
    case PK2: case UP2: case PKB: case UPB: case PK16: case UP16: case PKG: case UPG: case NRM: case LIF: return 1;
    case MAD: case LRP: case DP2A: case TXD: case BEM: case TEXBEM: case TXPBEM: case BEMLUM: return 3;
    default: return op >= 0x40 ? 0 : 2;
    }
}
u32 bits(u32 v, u32 lo, u32 n) { return v >> lo & ((1u << n) - 1); }
struct Src { u32 type, reg, half, swz[4], neg, abs; };
struct Inst {
    u32 w[4], op; bool end, has_const; int nsrc; Src s[3];
    explicit Inst(const u8* p) {
        for (int i = 0; i < 4; i++) w[i] = fp_word(p + i * 4);
        op = bits(w[0], 24, 6) | (w[2] >> 31) << 6; end = w[0] & 1; nsrc = sources(op); has_const = false;
        for (int k = 0; k < 3; k++) {
            u32 v = w[k + 1]; s[k] = { bits(v, 0, 2), bits(v, 2, 6), bits(v, 8, 1), { bits(v, 9, 2), bits(v, 11, 2), bits(v, 13, 2), bits(v, 15, 2) }, bits(v, 17, 1), k ? bits(v, 18, 1) : bits(v, 29, 1) };
            if (k < nsrc && s[k].type == 2) has_const = true;
        }
    }
    u32 dst() const { return bits(w[0], 1, 6); }
    bool half() const { return bits(w[0], 7, 1); }
    bool cc_set() const { return bits(w[0], 8, 1); }
    bool mask(int c) const { return bits(w[0], 9 + c, 1); }
    u32 input() const { return bits(w[0], 13, 4); }
    u32 tex() const { return bits(w[0], 17, 4); }
    bool bx2() const { return bits(w[0], 21, 1); }
    u32 prec() const { return bits(w[0], 22, 2); }
    bool no_dst() const { return bits(w[0], 30, 1); }
    bool sat() const { return w[0] >> 31; }
    u32 cc() const { return bits(w[1], 18, 3); }
    u32 cc_swz(int c) const { return bits(w[1], 21 + 2 * c, 2); }
    u32 cc_dst() const { return bits(w[1], 30, 1); }
    u32 cc_src() const { return w[1] >> 31; }
    u32 src_prec(int k) const { return bits(w[2], 19 + 3 * k, 3); } // the limit on operand k: 0 none, 1 half, 2 -2..2, 3 -1..1, 4 0..1, 5 (only on MAX x, 0) no limit
    u32 scale() const { return bits(w[2], 28, 3); }
    bool indexed() const { return bits(w[3], 30, 1); }
    bool uncorrected() const { return w[3] >> 31; }
};
bool is_tex(u32 op) { return op == TEX || op == TXP || op == TXL || op == TXB || op == TXD; }
bool idle(u32 op) { return op == NOP || op == FENCT || op == FENCB; }
[[noreturn]] void fail(const char* what, u32 v, u32 quad) { char b[128]; snprintf(b, sizeof b, "fragment program: %s %X at quad %u", what, v, quad); throw Unhandled(b); }

// One 32-bit component of Rn. A view is 0 while it has not been computed.
struct Comp {
    Id f = 0, b = 0;                                                     // whole component: as float, as bits
    Id h[2]{};                                                           // halves, as floats
    bool split = false;                                                  // the halves are newer than f and b; a missing half still comes from f or b
    Id var = 0;                                                          // storage across control flow
    bool touched = false;
};

struct Fp : spvb::Builder {
    const u8* code; const FpInfo& info; const std::vector<u16>& buf; const FpOptions& opt;
    Comp r[64][4]; Id cc[2][4]{}, cc_var[2][4]{}; bool flow = false;
    Id zero, one, ubo = 0, killed_var = 0; std::vector<Id> kills;
    Id in_var[16]{}, frag_coord = 0, face = 0, point_coord = 0, in_val[16][4]{};
    Id tex_var[16]{}, tex_type[16]{};
    std::vector<u32> unnorm;

    Fp(const u8* c, const FpInfo& i, const std::vector<u16>& b, const FpOptions& o) : code(c), info(i), buf(b), opt(o) { zero = f(0); one = f(1); }

    // ---- constants are worked out here, not by the driver. A driver's compiler (AMD 26.12.1 on an RX 6700 XT) evaluated packHalf2x16 of two constants with the first
    // one lost: a material's constant colour (0.366, 0.345, 0.304) came out as (0, 0.345, 0), green. What is not constant it packs correctly, like every other driver.
    static bool folds() { static const bool on = [] { const char* e = getenv("KZ_FP_FOLD"); return !e || *e != '0'; }(); return on; } // KZ_FP_FOLD=0: constants are left to the driver, as before
    bool kf(Id x, float& v) const { if (!folds()) return false; auto it = known.find(x); if (it == known.end() || it->second.first != t_f32) return false; v = std::bit_cast<float>(it->second.second); return true; }
    bool ku(Id x, u32& v) const { if (!folds()) return false; auto it = known.find(x); if (it == known.end() || it->second.first != t_u32) return false; v = it->second.second; return true; }
    static u16 to_half(float x) { // to the nearest, ties to even
        const u32 w = std::bit_cast<u32>(x), sign = w >> 16 & 0x8000, m = w & 0x7FFFFF; const int e = (int)(w >> 23 & 255) - 127;
        if (e == 128) return (u16)(sign | 0x7C00 | (m ? 0x200 | m >> 13 : 0));
        if (e > 15) return (u16)(sign | 0x7C00);
        if (e >= -14) { u32 h = (u32)(e + 15) << 10 | m >> 13; const u32 rest = m & 0x1FFF; if (rest > 0x1000 || (rest == 0x1000 && (h & 1))) h++; return (u16)(sign | h); } // a carry goes on into the exponent, up to infinity
        if (e < -25) return (u16)sign;
        const u32 full = m | 0x800000, shift = (u32)(-1 - e), half = 1u << (shift - 1); u32 h = full >> shift; const u32 rest = full & ((1u << shift) - 1); if (rest > half || (rest == half && (h & 1))) h++; return (u16)(sign | h);
    }
    static float from_half(u16 h) {
        const u32 sign = (u32)(h & 0x8000) << 16, e = h >> 10 & 31; u32 m = h & 0x3FF;
        if (e == 31) return std::bit_cast<float>(sign | 0x7F800000 | m << 13);
        if (e) return std::bit_cast<float>(sign | (e + 112) << 23 | m << 13);
        if (!m) return std::bit_cast<float>(sign);
        u32 k = 113; while (!(m & 0x400)) { m <<= 1; k--; } return std::bit_cast<float>(sign | k << 23 | (m & 0x3FF) << 13);
    }
    // What is worked out from constants alone a driver may evaluate too. Such a value, and a single constant next to something that is not one, is packed
    // behind a uniform that is always 0, bit for bit the same: then the pack is done when the program runs. A constant 0 is left alone (the case above lost nothing of it).
    std::set<Id> made_of_constants;
    Id op(spv::Op o, Id type, std::initializer_list<u32> a, const Words& tail = {}) {
        const Id r = Builder::op(o, type, a, tail); bool c = tail.empty() && a.size();
        switch (o) {
        case spv::OpFAdd: case spv::OpFSub: case spv::OpFMul: case spv::OpFDiv: case spv::OpFNegate: case spv::OpFMod: case spv::OpFRem: case spv::OpSelect: case spv::OpCompositeConstruct: case spv::OpBitcast:
        case spv::OpFOrdEqual: case spv::OpFUnordEqual: case spv::OpFOrdNotEqual: case spv::OpFUnordNotEqual: case spv::OpFOrdLessThan: case spv::OpFUnordLessThan: case spv::OpFOrdGreaterThan: case spv::OpFUnordGreaterThan:
        case spv::OpFOrdLessThanEqual: case spv::OpFUnordLessThanEqual: case spv::OpFOrdGreaterThanEqual: case spv::OpFUnordGreaterThanEqual: case spv::OpLogicalAnd: case spv::OpLogicalOr: case spv::OpLogicalNot:
        case spv::OpLogicalEqual: case spv::OpLogicalNotEqual: case spv::OpConvertFToS: case spv::OpConvertFToU: case spv::OpConvertSToF: case spv::OpConvertUToF: case spv::OpBitwiseXor: case spv::OpBitwiseAnd: case spv::OpBitwiseOr:
        case spv::OpShiftLeftLogical: case spv::OpShiftRightLogical: case spv::OpShiftRightArithmetic: case spv::OpIAdd: case spv::OpISub: case spv::OpIMul: case spv::OpIEqual: case spv::OpINotEqual:
            for (u32 x : a) c = c && constant(x); break;
        case spv::OpCompositeExtract: c = a.size() == 2 && constant(*a.begin()); break;
        default: c = false; }
        if (c) made_of_constants.insert(r); return r;
    }
    Id ext(GLSLstd450 e, Id type, std::initializer_list<u32> a) { const Id r = Builder::ext(e, type, a); bool c = a.size(); for (u32 x : a) c = c && constant(x); if (c) made_of_constants.insert(r); return r; }
    Id extract(Id type, Id v, u32 n) { return op(spv::OpCompositeExtract, type, { v, n }); }
    bool constant(Id x) const { return known.count(x) || made_of_constants.count(x); }
    Id guard(Id x) { // for a pack
        if (!folds() || !constant(x)) return x; float k; if (kf(x, k) && std::bit_cast<u32>(k) == 0) return x;
        return Builder::op(spv::OpBitcast, t_f32, { Builder::op(spv::OpBitwiseXor, t_u32, { Builder::op(spv::OpBitcast, t_u32, { x }), Builder::op(spv::OpBitcast, t_u32, { uni(1, 2) }) }) });
    }
    Id pack_half(Id lo, Id hi) { float a, b; if (kf(lo, a) && kf(hi, b)) return u((u32)to_half(a) | (u32)to_half(b) << 16); return ext(GLSLstd450PackHalf2x16, t_u32, { vec({ guard(lo), guard(hi) }) }); }
    void unpack_half(Id bits, Id out[2]) { u32 w; if (ku(bits, w)) { out[0] = f(from_half((u16)w)); out[1] = f(from_half((u16)(w >> 16))); return; } Id p = ext(GLSLstd450UnpackHalf2x16, v_f[2], { bits }); out[0] = extract(t_f32, p, 0); out[1] = extract(t_f32, p, 1); }

    // ---- register file
    void fetch_bits(Comp& c) { // b from whatever older whole-component view exists
        if (c.b) return;
        if (c.f) c.b = op(spv::OpBitcast, t_u32, { c.f });
        else { if (!c.var && flow) c.var = local_var(t_u32, u(0)); c.b = c.var ? load(t_u32, c.var) : u(0); }
    }
    Id comp_half(Comp& c, int k) {
        if (c.h[k]) return c.h[k];
        fetch_bits(c); Id p[2]; unpack_half(c.b, p);
        for (int j = 0; j < 2; j++) if (!c.h[j]) c.h[j] = p[j];
        return c.h[k];
    }
    Id comp_bits(Comp& c) {
        if (c.split) { Id lo = comp_half(c, 0), hi = comp_half(c, 1); c.b = pack_half(lo, hi); c.f = 0; c.split = false; }
        else fetch_bits(c);
        return c.b;
    }
    Id comp_float(Comp& c) { if (c.split || !c.f) { Id v = comp_bits(c); c.f = op(spv::OpBitcast, t_f32, { v }); } return c.f; }
    Comp& half_comp(u32 reg, int c, int& k) { k = c & 1; return r[reg >> 1][(reg & 1) * 2 + (c >> 1)]; }
    Id reg_read(bool half, u32 reg, int c) { if (!half) return comp_float(r[reg][c]); int k; Comp& q = half_comp(reg, c, k); return comp_half(q, k); }
    void set_full(u32 reg, int c, Id fv, Id bv) { Comp& q = r[reg][c]; q.f = fv; q.b = bv; q.h[0] = q.h[1] = 0; q.split = false; q.touched = true; }
    void set_half(u32 reg, int c, Id v) { int k; Comp& q = half_comp(reg, c, k); q.h[k] = v; q.split = true; q.touched = true; }
    // both halves of one component written together, with their exact packed bits
    void set_pair(u32 reg, int c, Id lo, Id hi, Id packed) { int k; Comp& q = half_comp(reg, c, k); q.f = 0; q.b = packed; q.h[0] = lo; q.h[1] = hi; q.split = false; q.touched = true; }

    // ---- control flow: at block boundaries everything lives in variables
    void spill() {
        for (auto& g : r) for (Comp& c : g) {
            if (c.touched) { if (!c.var) c.var = local_var(t_u32, u(0)); store(c.var, comp_bits(c)); }
            Id v = c.var; bool t = c.touched; c = {}; c.var = v; c.touched = t;
        }
        for (int a = 0; a < 2; a++) for (int k = 0; k < 4; k++) if (cc[a][k]) { store(cc_storage(a, k), cc[a][k]); cc[a][k] = 0; }
        memset(in_val, 0, sizeof in_val); // cached values may not dominate what follows
    }
    Id cc_storage(u32 a, u32 k) { if (!cc_var[a][k]) cc_var[a][k] = local_var(t_f32, zero); return cc_var[a][k]; }
    Id cc_read(u32 a, u32 k) { if (!cc[a][k]) cc[a][k] = flow ? load(t_f32, cc_storage(a, k)) : zero; return cc[a][k]; }
    Id cc_test(const Inst& i, int c) {
        Id v = cc_read(i.cc_src(), i.cc_swz(c));
        static const spv::Op ops[] = { spv::OpNop, spv::OpFOrdLessThan, spv::OpFOrdEqual, spv::OpFOrdLessThanEqual, spv::OpFOrdGreaterThan, spv::OpFUnordNotEqual, spv::OpFOrdGreaterThanEqual };
        return op(ops[i.cc()], t_bool, { v, zero });
    }

    // ---- inputs
    Id builtin(Id& v, Id type, spv::BuiltIn b) { if (!v) { v = global_var(spv::StorageClassInput, type); dec(v, spv::DecorationBuiltIn, { (u32)b }); } return v; }
    // MSAA above the engine's two samples. Its light programs read both samples of a pixel and write one result for the pixel. Here such a program runs once for every two samples of the target
    // and takes those two for the engine's: every sample gets the light of what it shows. Everything else, the place and the interpolated values, stays what it is in the middle of the pixel,
    // because the programs work out from them which sample they want.
    bool pair() const { if ((opt.samples & SAMPLES_COUNT) <= 2) return false; for (u32 t = 0; t < 16; t++) if (info.tex_mask >> t & 1 && opt.tex[t] & (TK_MS | TK_MSD)) return true; return false; }
    Id mask_var = 0, mask = 0;
    Id pair_sample(Id odd) { // of the two samples this run is for, the second for an odd texel
        if (!mask_var) { mask_var = global_var(spv::StorageClassInput, uniq(spv::OpTypeArray, { t_i32, u(1) })); dec(mask_var, spv::DecorationBuiltIn, { (u32)spv::BuiltInSampleMask }); dec(mask_var, spv::DecorationFlat); }
        Id m = load(t_i32, chain(spv::StorageClassInput, t_i32, mask_var, { u(0) })), lo = ext(GLSLstd450FindILsb, t_i32, { m }), hi = ext(GLSLstd450FindUMsb, t_i32, { m });
        return op(spv::OpSelect, t_i32, { op(spv::OpINotEqual, t_bool, { odd, i_(0) }), hi, lo });
    }
    Id coord(int c) { Id v = load(t_f32, chain(spv::StorageClassInput, t_f32, builtin(frag_coord, v_f[4], spv::BuiltInFragCoord), { u(c) })); return c < 2 && pair() ? add(ext(GLSLstd450Floor, t_f32, { v }), f(.5f)) : v; }
    Id uni(u32 member, u32 c) { return load(t_f32, chain(spv::StorageClassUniform, t_f32, ubo, { u(member), u(c) })); }
    Id uni_const(u32 slot, u32 c) { return load(t_f32, chain(spv::StorageClassUniform, t_f32, ubo, { u(2), u(slot), u(c) })); }
    Id input(u32 n, int c, bool uncorrected, u32 quad) {
        if (n >= 15) fail("input", n, quad);
        if (n == 3) fail("fog input (no shipped program reads it)", n, quad);
        if (uncorrected && (n == 0 || n == 14)) fail("uncorrected input", n, quad);
        if (!in_val[n][c]) {
            Id v;
            if (n == 0) v = c < 2 ? add(mul(coord(c), uni(0, c)), uni(0, c + 2)) : coord(c);
            else if (n == 14) v = op(spv::OpSelect, t_f32, { load(t_bool, builtin(face, t_bool, spv::BuiltInFrontFacing)), one, f(-1) });
            else if (n >= 4 && opt.point_sprite >> (n - 4) & 1)
                v = c < 2 ? load(t_f32, chain(spv::StorageClassInput, t_f32, builtin(point_coord, v_f[2], spv::BuiltInPointCoord), { u(c) })) : c == 2 ? zero : one;
            else {
                if (!in_var[n]) { in_var[n] = global_var(spv::StorageClassInput, v_f[4]); dec(in_var[n], spv::DecorationLocation, { n }); if (n >= 4 && opt.centroid >> (n - 4) & 1) dec(in_var[n], spv::DecorationCentroid); }
                if (pair()) { cap(spv::CapabilityInterpolationFunction); v = extract(t_f32, ext(GLSLstd450InterpolateAtOffset, v_f[4], { in_var[n], vec({ zero, zero }) }), c); } else
                v = load(t_f32, chain(spv::StorageClassInput, t_f32, in_var[n], { u(c) }));
            }
            in_val[n][c] = v;
        }
        // Without the perspective division the interpolator delivers attribute / w.
        return uncorrected ? mul(in_val[n][c], coord(3)) : in_val[n][c];
    }

    // ---- arithmetic
    Id mul(Id a, Id b) { return op(spv::OpFMul, t_f32, { a, b }); }
    Id add(Id a, Id b) { return op(spv::OpFAdd, t_f32, { a, b }); }
    Id clampf(Id v, float lo, float hi) { return ext(GLSLstd450NClamp, t_f32, { v, f(lo), f(hi) }); }
    Id fixed(Id v, u32 prec) { // 2: signed 2.10, 3: signed 1.8
        float s = prec == 2 ? 1024.f : 256.f;
        return clampf(mul(ext(GLSLstd450RoundEven, t_f32, { mul(v, f(s)) }), f(1 / s)), prec == 2 ? -2.f : -1.f, prec == 2 ? 2047.f / 1024 : 1.f);
    }
    Id recip(Id v) { return op(spv::OpFDiv, t_f32, { one, v }); }
    Id rsqrt(Id v) { return ext(GLSLstd450InverseSqrt, t_f32, { ext(GLSLstd450FAbs, t_f32, { v }) }); }
    Id vec(std::initializer_list<u32> v) { return op(spv::OpCompositeConstruct, v_f[v.size()], v); }
    Id i_(int32_t v) { return i(v); }

    Id sampler(u32 t) {
        if (!tex_var[t]) {
            u32 k = opt.tex[t] & 7; spv::Dim d = k == TK_3D ? spv::Dim3D : k == TK_CUBE ? spv::DimCube : k == TK_1D ? spv::Dim1D : spv::Dim2D;
            if (k == TK_1D) cap(spv::CapabilitySampled1D);
            Id img = uniq(spv::OpTypeImage, { t_f32, (u32)d, k == TK_SHADOW ? 1u : 0u, 0, opt.tex[t] & (TK_MS | TK_MSD) ? 1u : 0u, 1, spv::ImageFormatUnknown });
            tex_type[t] = uniq(spv::OpTypeSampledImage, { img });
            tex_var[t] = global_var(spv::StorageClassUniformConstant, tex_type[t]); dec(tex_var[t], spv::DecorationDescriptorSet, { SET_TEX }); dec(tex_var[t], spv::DecorationBinding, { t });
        }
        return load(tex_type[t], tex_var[t]);
    }
    void quincunx(u32 t, Id p0, Id p1, Id out[4]) {
        // A two-sample surface is stored as a texture twice as wide: texels 2x and 2x + 1 are the samples of pixel x. The filter
        // weighs the centre sample 1/2 and the four surrounding corner samples 1/8. INFERRED, see docs/RENDERER.md.
        cap(spv::CapabilityImageQuery); Id iv2 = uniq(spv::OpTypeVector, { t_i32, 2 }), img_t = uniq(spv::OpTypeImage, { t_f32, (u32)spv::Dim2D, 0, 0, 0, 1, spv::ImageFormatUnknown });
        Id im = op(spv::OpImage, img_t, { sampler(t) }), size = op(spv::OpImageQuerySizeLod, iv2, { im, i_(0) });
        Id h = extract(t_i32, size, 1), w = op(spv::OpSDiv, t_i32, { extract(t_i32, size, 0), i_(2) }), acc[4]{};
        auto cell = [&](Id c, Id m) { return op(spv::OpConvertFToS, t_i32, { ext(GLSLstd450Floor, t_f32, { mul(c, op(spv::OpConvertSToF, t_f32, { m })) }) }); };
        auto at = [&](Id v, int d, Id m) { return ext(GLSLstd450SClamp, t_i32, { op(spv::OpIAdd, t_i32, { v, i_(d) }), i_(0), op(spv::OpISub, t_i32, { m, i_(1) }) }); };
        Id x = cell(p0, w), y = cell(p1, h);
        if (opt.tex[t] & TK_BOX) { // MSAA chosen by the player: no filter beyond the pixel
            const int taps = opt.tex[t] & TK_SAMPLES ? 1 : 2; for (int k = 0; k < taps; k++) { Id tx = op(spv::OpIAdd, t_i32, { op(spv::OpIMul, t_i32, { at(x, 0, w), i_(2) }), i_(k) }), v = op(spv::OpImageFetch, v_f[4], { im, op(spv::OpCompositeConstruct, iv2, { tx, at(y, 0, h) }), spv::ImageOperandsLodMask, i_(0) }); for (int c = 0; c < 4; c++) { Id e = extract(t_f32, v, c); out[c] = k ? mul(add(out[c], e), f(.5f)) : e; } }
            return; }
        for (int tap = 0; tap < 5; tap++) {
            int dx = tap == 2 || tap == 4 ? -1 : 0, dy = tap >= 3 ? -1 : 0;
            Id tx = op(spv::OpIAdd, t_i32, { op(spv::OpIMul, t_i32, { at(x, dx, w), i_(2) }), i_(tap ? 1 : 0) });
            Id v = op(spv::OpImageFetch, v_f[4], { im, op(spv::OpCompositeConstruct, iv2, { tx, at(y, dy, h) }), spv::ImageOperandsLodMask, i_(0) });
            for (int c = 0; c < 4; c++) { Id e = mul(extract(t_f32, v, c), f(tap ? .125f : .5f)); acc[c] = tap ? add(acc[c], e) : e; }
        }
        for (int c = 0; c < 4; c++) out[c] = acc[c];
    }
    // Samples as texels at a raised resolution. The program picks one sample of a pixel at a fixed distance in texels from the place of the pixel it
    // shades, and what it means is that sample of the same place at the new resolution. Distances are therefore taken from the fragment's own position:
    // the target pixel i covers r texels of the original texture, and the program's choice among them is kept.
    void samples(u32 t, Id p0, Id p1, Id out[4]) {
        const bool ms = opt.tex[t] & (TK_MS | TK_MSD); cap(spv::CapabilityImageQuery); Id iv2 = uniq(spv::OpTypeVector, { t_i32, 2 }), img_t = uniq(spv::OpTypeImage, { t_f32, (u32)spv::Dim2D, 0, 0, ms ? 1u : 0u, 1, spv::ImageFormatUnknown });
        u32 at = 0; while (unnorm[at] != t) at++; u32 slot = (u32)buf.size() + at; Id im = op(spv::OpImage, img_t, { sampler(t) }), size = ms ? op(spv::OpImageQuerySize, iv2, { im }) : op(spv::OpImageQuerySizeLod, iv2, { im, i_(0) }), xy[2];
        for (int c = 0; c < 2; c++) {
            Id have = extract(t_i32, size, c); if (ms && !c) have = op(spv::OpIMul, t_i32, { have, i_(2) }); Id per = op(spv::OpConvertSToF, t_f32, { have }); per = mul(per, uni_const(slot, 2 + c));      // image texels for each target pixel
            per = ext(GLSLstd450Floor, t_f32, { add(per, f(.5f)) }); Id r = op(spv::OpConvertFToS, t_i32, { per }), frag = coord(c), rel = op(spv::OpFSub, t_f32, { c ? p1 : p0, mul(frag, uni_const(slot, 2 + c)) });
            Id k = op(spv::OpConvertFToS, t_i32, { ext(GLSLstd450Floor, t_f32, { add(mul(per, f(.5f)), op(spv::OpFDiv, t_f32, { rel, uni_const(slot, c) })) }) });                                // which texel, counted from the first one of the pixel
            Id first = op(spv::OpIMul, t_i32, { op(spv::OpConvertFToS, t_i32, { frag }), r });
            xy[c] = ext(GLSLstd450SClamp, t_i32, { op(spv::OpIAdd, t_i32, { first, k }), i_(0), op(spv::OpISub, t_i32, { have, i_(1) }) });
        }
        if (!ms) { Id v = op(spv::OpImageFetch, v_f[4], { im, op(spv::OpCompositeConstruct, iv2, { xy[0], xy[1] }), spv::ImageOperandsLodMask, i_(0) }); for (int c = 0; c < 4; c++) out[c] = extract(t_f32, v, c); return; }
        // Texels 2x and 2x + 1 are the samples of pixel x; Vulkan numbers the two the other way round (glsl/common.glsl).
        Id odd = op(spv::OpBitwiseAnd, t_i32, { xy[0], i_(1) }), px = op(spv::OpShiftRightArithmetic, t_i32, { xy[0], i_(1) }), which;
        if (pair()) which = pair_sample(odd);
        else if (opt.samples & SAMPLES_MORE) { // one of four or eight for each of the engine's two: those nearest to where its own are (rep() in glsl/common.glsl)
            Id four = op(spv::OpIEqual, t_bool, { op(spv::OpImageQuerySamples, t_i32, { im }), i_(4) }), second = op(spv::OpINotEqual, t_bool, { odd, i_(0) });
            which = op(spv::OpSelect, t_i32, { second, op(spv::OpSelect, t_i32, { four, i_(3), i_(2) }), op(spv::OpSelect, t_i32, { four, i_(0), i_(3) }) });
        } else which = op(spv::OpISub, t_i32, { i_(1), odd });
        Id v = op(spv::OpImageFetch, v_f[4], { im, op(spv::OpCompositeConstruct, iv2, { px, xy[1] }), spv::ImageOperandsSampleMask, which });
        if (!(opt.tex[t] & TK_MSD)) { for (int c = 0; c < 4; c++) out[c] = extract(t_f32, v, c); return; }
        // 24-bit depth, as depth24() in common.glsl: v / (2^24 - 1) rounds to a float just above v / 2^24 in the upper half
        Id d = extract(t_f32, v, 0), n = op(spv::OpConvertFToU, t_u32, { mul(d, f(16777216.f)) }), up = op(spv::OpFOrdGreaterThanEqual, t_bool, { d, f(.5f) }); n = op(spv::OpSelect, t_u32, { up, op(spv::OpISub, t_u32, { n, this->u(1) }), n });
        auto byte = [&](u32 shift) { Id b = op(spv::OpConvertUToF, t_f32, { op(spv::OpBitwiseAnd, t_u32, { op(spv::OpShiftRightLogical, t_u32, { n, this->u(shift) }), this->u(255) }) }); return ext(GLSLstd450Fma, t_f32, { b, f(1.f / 255.f), mul(b, f((float)(1 / 255. - 1.f / 255.f))) }); }; // b / 255 as a texture unit rounds it
        out[0] = byte(16); out[1] = byte(8); out[2] = byte(0); out[3] = f(0); // the fourth is the stencil: programs that use it get the converted image
    }
    template <class S> void sample(const Inst& i, u32 quad, S& src, Id out[4]) { // src(k, c): component c of operand k
        u32 t = i.tex(), kind = opt.tex[t] & 7, n = kind == TK_1D ? 1 : kind == TK_3D || kind == TK_CUBE ? 3 : 2; Id p[3]{};
        Id w = i.op == TXP ? recip(src(0, 3)) : 0;
        for (u32 c = 0; c < n; c++) { p[c] = src(0, c); if (w) p[c] = mul(p[c], w); }
        if (opt.tex[t] & TK_UNNORM) {
            if (n == 3) fail("texel coordinates on a cube or volume texture, unit", t, quad);
            u32 at = 0; while (unnorm[at] != t) at++;
            for (u32 c = 0; c < n; c++) p[c] = mul(p[c], uni_const((u32)buf.size() + at, c));
        }
        if (opt.tex[t] & TK_SAMPLES && kind != TK_QUINCUNX) return samples(t, p[0], p[1], out);
        if (kind == TK_QUINCUNX) return quincunx(t, p[0], p[1], out);
        Id co = n == 1 ? p[0] : n == 2 ? vec({ p[0], p[1] }) : vec({ p[0], p[1], p[2] }), v;
        if (kind == TK_SHADOW) {
            Id ref = src(0, 2); if (w) ref = mul(ref, w);
            ref = clampf(ref, 0, 1);
            if (i.op == TEX || i.op == TXP) v = op(spv::OpImageSampleDrefImplicitLod, t_f32, { sampler(t), co, ref });
            else if (i.op == TXL) { Id lod = src(1, 0); v = op(spv::OpImageSampleDrefExplicitLod, t_f32, { sampler(t), co, ref, spv::ImageOperandsLodMask, lod }); }
            else fail("depth comparison with opcode", i.op, quad);
            for (int c = 0; c < 4; c++) out[c] = v;
            return;
        }
        if (i.op == TXL) { Id lod = src(1, 0); v = op(spv::OpImageSampleExplicitLod, v_f[4], { sampler(t), co, spv::ImageOperandsLodMask, lod }); }
        else if (i.op == TXB) { Id b = src(1, 0); v = op(spv::OpImageSampleImplicitLod, v_f[4], { sampler(t), co, spv::ImageOperandsBiasMask, b }); }
        else if (i.op == TXD) {
            Id g[2]; for (int k = 0; k < 2; k++) { Id q[3]{}; for (u32 c = 0; c < n; c++) q[c] = src(k + 1, c); g[k] = n == 1 ? q[0] : n == 2 ? vec({ q[0], q[1] }) : vec({ q[0], q[1], q[2] }); }
            v = op(spv::OpImageSampleExplicitLod, v_f[4], { sampler(t), co, spv::ImageOperandsGradMask, g[0], g[1] });
        } else v = op(spv::OpImageSampleImplicitLod, v_f[4], { sampler(t), co });
        for (int c = 0; c < 4; c++) out[c] = extract(t_f32, v, c);
    }

    void exec(const Inst& i, u32 quad);
    Words run();
};

void Fp::exec(const Inst& i, u32 quad) {
    if (i.indexed()) fail("indexed input, word", i.w[3], quad);
    u32 o = i.op; bool always = i.cc() == 7; Id cache[3][4]{};
    auto src = [&](int k, int c) -> Id { // component c of operand k, after its swizzle and modifiers
        if (cache[k][c]) return cache[k][c];
        const Src& s = i.s[k]; int z = s.swz[c]; Id v;
        if (s.type == 0) v = reg_read(s.half, s.reg, z);
        else if (s.type == 1) v = input(i.input(), z, i.uncorrected(), quad);
        else if (s.type == 2) {
            u16 q = (u16)(quad + 1); auto it = std::lower_bound(buf.begin(), buf.end(), q);
            v = it != buf.end() && *it == q ? uni_const((u32)(it - buf.begin()), z) : konst(t_f32, fp_word(code + q * 16 + z * 4));
        } else fail("source type", s.type, quad);
        float kv; // a constant stays one
        if (s.abs) v = kf(v, kv) ? f(std::bit_cast<float>(std::bit_cast<u32>(kv) & 0x7FFFFFFFu)) : ext(GLSLstd450FAbs, t_f32, { v });
        if (u32 p = i.src_prec(k); p == 2 || p == 3) v = fixed(v, p); else if (p == 4) v = clampf(v, 0, 1); else if (p > 5) fail("operand limit", p, quad);
        if (s.neg) v = kf(v, kv) ? f(-kv) : op(spv::OpFNegate, t_f32, { v });
        return cache[k][c] = v;
    };
    const Src& s0 = i.s[0];
    bool bit_source = s0.type == 0 && !s0.half && !s0.abs && !s0.neg && (i.src_prec(0) < 2 || i.src_prec(0) == 5);
    // A plain copy between full registers moves the bits: packed integers may look like NaNs or denormals.
    if (o == MOV && bit_source && !i.half() && !i.no_dst() && !i.cc_set() && always && !i.sat() && !i.scale() && !i.prec()) {
        Comp t[4]; for (int c = 0; c < 4; c++) if (i.mask(c)) { comp_bits(r[s0.reg][s0.swz[c]]); t[c] = r[s0.reg][s0.swz[c]]; }
        for (int c = 0; c < 4; c++) if (i.mask(c)) { set_full(i.dst(), c, t[c].f, t[c].b); r[i.dst()][c].h[0] = t[c].h[0]; r[i.dst()][c].h[1] = t[c].h[1]; }
        return;
    }
    Id v[4]{}, packed = 0, all = 0; // all: one scalar for every component
    auto each = [&](auto fn) { for (int c = 0; c < 4; c++) if (i.mask(c)) v[c] = fn(c); };
    auto dot3 = [&](int a, int b, int n) { Id s = mul(src(a, 0), src(b, 0)); for (int c = 1; c < n; c++) s = add(s, mul(src(a, c), src(b, c))); return s; };
    auto cmp = [&](spv::Op q) { each([&](int c) { Id a = src(0, c), b = src(1, c); return op(spv::OpSelect, t_f32, { op(q, t_bool, { a, b }), one, zero }); }); };
    auto unary = [&](GLSLstd450 e, int c) { return ext(e, t_f32, { src(0, c) }); };
    auto src_bits = [&]() -> Id { return bit_source ? comp_bits(r[s0.reg][s0.swz[0]]) : op(spv::OpBitcast, t_u32, { src(0, 0) }); }; // exact bits for the unpack instructions
    switch (o) {
    case MOV: each([&](int c) { return src(0, c); }); break;
    case MUL: each([&](int c) { Id a = src(0, c); return mul(a, src(1, c)); }); break;
    case ADD: each([&](int c) { Id a = src(0, c); return add(a, src(1, c)); }); break;
    case MAD: each([&](int c) { Id a = src(0, c), b = src(1, c); return add(mul(a, b), src(2, c)); }); break;
    case DP3: all = dot3(0, 1, 3); break;
    case DP4: all = dot3(0, 1, 4); break;
    case DP2: all = dot3(0, 1, 2); break;
    case DP2A: all = add(dot3(0, 1, 2), src(2, 0)); break;
    case DST: each([&](int c) { return c == 0 ? one : c == 1 ? mul(src(0, 1), src(1, 1)) : c == 2 ? src(0, 2) : src(1, 3); }); break;
    case MIN: each([&](int c) { Id a = src(0, c); return ext(GLSLstd450NMin, t_f32, { a, src(1, c) }); }); break;
    case MAX: each([&](int c) { Id a = src(0, c); return ext(GLSLstd450NMax, t_f32, { a, src(1, c) }); }); break;
    case SLT: cmp(spv::OpFOrdLessThan); break;
    case SGE: cmp(spv::OpFOrdGreaterThanEqual); break;
    case SLE: cmp(spv::OpFOrdLessThanEqual); break;
    case SGT: cmp(spv::OpFOrdGreaterThan); break;
    case SNE: cmp(spv::OpFUnordNotEqual); break;
    case SEQ: cmp(spv::OpFOrdEqual); break;
    case FRC: each([&](int c) { return unary(GLSLstd450Fract, c); }); break;
    case FLR: each([&](int c) { return unary(GLSLstd450Floor, c); }); break;
    case DDX: each([&](int c) { return op(spv::OpDPdx, t_f32, { src(0, c) }); }); break;
    case DDY: each([&](int c) { return mul(op(spv::OpDPdy, t_f32, { src(0, c) }), uni(1, 0)); }); break;
    case RCP: all = recip(src(0, 0)); break;
    case RSQ: all = rsqrt(src(0, 0)); break;
    case EX2: all = unary(GLSLstd450Exp2, 0); break;
    case LG2: all = ext(GLSLstd450Log2, t_f32, { unary(GLSLstd450FAbs, 0) }); break;
    case COS: all = unary(GLSLstd450Cos, 0); break;
    case SIN: all = unary(GLSLstd450Sin, 0); break;
    case STR: all = one; break;
    case SFL: all = zero; break;
    case POW: { Id a = src(0, 0); all = ext(GLSLstd450Pow, t_f32, { a, src(1, 0) }); break; }
    case LRP: each([&](int c) { Id a = src(0, c); return add(mul(a, src(1, c)), mul(op(spv::OpFSub, t_f32, { one, a }), src(2, c))); }); break;
    case DIV: { Id d = src(1, 0); each([&](int c) { return op(spv::OpFDiv, t_f32, { src(0, c), d }); }); break; }
    case DIVSQ: { // 0 divided by the root of 0 is 0. The shipped programs write every square root as x / sqrt(x): 4,946 times, above all for normals seen edge-on.
        Id d = rsqrt(src(1, 0)); each([&](int c) { Id a = src(0, c); return op(spv::OpSelect, t_f32, { op(spv::OpFOrdEqual, t_bool, { a, zero }), zero, mul(a, d) }); }); break; }
    case NRM: { Id d = ext(GLSLstd450InverseSqrt, t_f32, { dot3(0, 0, 3) }); each([&](int c) { return c == 3 ? zero : mul(src(0, c), d); }); break; }
    case REFL: { Id q = op(spv::OpFDiv, t_f32, { mul(f(2), dot3(0, 1, 3)), dot3(0, 0, 3) }); each([&](int c) { return c == 3 ? zero : op(spv::OpFSub, t_f32, { mul(q, src(0, c)), src(1, c) }); }); break; }
    case LIT: case LIF: {
        int dy = o == LIT ? 0 : 1; Id diffuse = src(0, dy), e = src(0, 3), on = op(spv::OpFOrdGreaterThan, t_bool, { diffuse, zero });
        Id p = o == LIT ? ext(GLSLstd450Pow, t_f32, { ext(GLSLstd450NMax, t_f32, { src(0, 1), zero }), e }) : ext(GLSLstd450Exp2, t_f32, { e });
        each([&](int c) { return c == 0 || c == 3 ? one : c == 1 ? ext(GLSLstd450NMax, t_f32, { diffuse, zero }) : op(spv::OpSelect, t_f32, { on, p, zero }); }); break; }
    case PK2: case PK16: { Id a = src(0, 0), b = src(0, 1); packed = o == PK2 ? pack_half(a, b) : ext(GLSLstd450PackSnorm2x16, t_u32, { vec({ a, b }) }); break; }
    case PKB: case PK4: { Id a = src(0, 0), b = src(0, 1), c = src(0, 2), d = src(0, 3); packed = ext(o == PKB ? GLSLstd450PackUnorm4x8 : GLSLstd450PackSnorm4x8, t_u32, { vec({ a, b, c, d }) }); break; }
    case UP2: case UP16: { Id p = ext(o == UP2 ? GLSLstd450UnpackHalf2x16 : GLSLstd450UnpackSnorm2x16, v_f[2], { src_bits() }); each([&](int c) { return extract(t_f32, p, c & 1); }); break; }
    case UPB: case UP4: { Id p = ext(o == UPB ? GLSLstd450UnpackUnorm4x8 : GLSLstd450UnpackSnorm4x8, v_f[4], { src_bits() }); each([&](int c) { return extract(t_f32, p, c); }); break; }
    case TEX: case TXP: case TXL: case TXB: case TXD: sample(i, quad, src, v); break;
    default: fail("opcode", o, quad);
    }
    if (all) for (Id& x : v) x = all;
    if (packed) {
        if (i.bx2() || i.scale() || i.sat() || i.half()) fail("modifier on a pack instruction, word", i.w[0], quad);
        Id fl = op(spv::OpBitcast, t_f32, { packed }); for (Id& x : v) x = fl;
    } else {
        if (i.bx2() && !is_tex(o)) fail("_bx2 on opcode", o, quad);
        if (i.scale() == 4) fail("scale", 4, quad);
        static const float scales[8] = { 1, 2, 4, 8, 0, .5f, .25f, .125f };
        Id raw[4] = { v[0], v[1], v[2], v[3] };
        for (int c = 0; c < 4; c++) if (i.mask(c)) {
            int d = 0; while (d < c && !(i.mask(d) && raw[d] == raw[c])) d++;
            if (d < c) { v[c] = v[d]; continue; } // the same scalar needs the modifiers only once
            Id x = v[c]; float kx;
            if (kf(x, kx) && !(!i.sat() && i.prec() >= 2)) { // a constant: the same steps here
                if (i.bx2()) kx = kx * 2 + -1; if (i.scale()) kx = kx * scales[i.scale()]; if (i.sat()) kx = kx != kx ? 0.f : std::min(std::max(kx, 0.f), 1.f);
                v[c] = f(kx); continue; }
            if (i.bx2()) x = add(mul(x, f(2)), f(-1));
            if (i.scale()) x = mul(x, f(scales[i.scale()]));
            if (i.sat()) x = clampf(x, 0, 1); else if (i.prec() >= 2) x = fixed(x, i.prec());
            v[c] = x;
        }
        if (opt.exact_half && (i.prec() == 1 || (i.half() && i.prec() == 0))) { // fp16 rounding, two components at a time
            Id pk[2]{};
            for (int p = 0; p < 2; p++) {
                int a = p * 2, b = a + 1; if (!i.mask(a) && !i.mask(b)) continue;
                { float ca, cb; if (kf(i.mask(a) ? v[a] : zero, ca) && kf(i.mask(b) ? v[b] : zero, cb)) { // two constants: rounded here (see pack_half)
                    const u16 ha = to_half(ca), hb = to_half(cb); if (i.mask(a)) v[a] = f(from_half(ha)); if (i.mask(b)) v[b] = f(from_half(hb)); if (i.mask(a) && i.mask(b)) pk[p] = u((u32)ha | (u32)hb << 16); continue; } }
                Id x = vec({ guard(i.mask(a) ? v[a] : zero), guard(i.mask(b) ? v[b] : zero) }), q, n;
                q = op(spv::OpBitwiseXor, t_u32, { ext(GLSLstd450PackHalf2x16, t_u32, { x }), op(spv::OpBitcast, t_u32, { uni(1, 2) }) }); n = ext(GLSLstd450UnpackHalf2x16, v_f[2], { q });
                if (i.mask(a)) v[a] = extract(t_f32, n, 0);
                if (i.mask(b)) v[b] = extract(t_f32, n, 1);
                if (i.mask(a) && i.mask(b)) pk[p] = q;
            }
            if (i.half() && always && !i.no_dst()) {
                for (int p = 0; p < 2; p++)
                    if (pk[p]) set_pair(i.dst(), p * 2, v[p * 2], v[p * 2 + 1], pk[p]);
                    else for (int c = p * 2; c < p * 2 + 2; c++) if (i.mask(c)) set_half(i.dst(), c, v[c]);
                if (i.cc_set()) for (int c = 0; c < 4; c++) if (i.mask(c)) cc[i.cc_dst()][c] = v[c];
                return;
            }
        }
    }
    if (!always && !i.cc()) return;      // condition FL: never written
    Id on[4]{}; if (!always) for (int c = 0; c < 4; c++) if (i.mask(c)) on[c] = cc_test(i, c); // all tests before anything is overwritten
    for (int c = 0; c < 4; c++) if (i.mask(c)) {
        if (!i.no_dst()) {
            if (packed) { Id b = packed; if (!always) b = op(spv::OpSelect, t_u32, { on[c], packed, comp_bits(r[i.dst()][c]) }); set_full(i.dst(), c, 0, b); }
            else {
                Id x = v[c]; if (!always) x = op(spv::OpSelect, t_f32, { on[c], x, reg_read(i.half(), i.dst(), c) });
                if (i.half()) set_half(i.dst(), c, x); else set_full(i.dst(), c, x, 0);
            }
        }
        if (i.cc_set()) cc[i.cc_dst()][c] = always ? v[c] : op(spv::OpSelect, t_f32, { on[c], v[c], cc_read(i.cc_dst(), c) });
    }
}

static constexpr u32 COLOR_R[] = { 0, 2, 3, 4 }, COLOR_H[] = { 0, 4, 6, 8 }; // registers exported to the four targets, 32-bit and half

Words Fp::run() {
    for (u32 t = 0; t < 16; t++) if (info.tex_mask >> t & 1 && opt.tex[t] & TK_SCALE) unnorm.push_back(t);
    u32 nc = (u32)(buf.size() + unnorm.size()), pattern = 0; Words members{ v_f[4], v_f[4] }, offs{ 0, 16 };
    if (nc) { members.push_back(array(v_f[4], nc, 16)); offs.push_back(32); }
    if (opt.stipple) { pattern = (u32)members.size(); members.push_back(array(v_u[4], 8, 16)); offs.push_back(32 + nc * 16); }
    ubo = block(spv::StorageClassUniform, members, offs, SET_STATE, B_FS);
    for (u32 q = 0; q * 16 < info.size; q++) { Inst i(code + q * 16); flow |= i.op >= 0x40; q += i.has_const; }
    if (flow && info.kill) killed_var = local_var(t_bool, boolean(false));

    struct Block { u32 end, els; bool loop; Id merge, other, cont, counter; int step; }; std::vector<Block> st;
    auto branch = [&](Id t) { spill(); stmt(spv::OpBranch, { t }); };
    auto cond = [&](const Inst& i) { return i.cc() == 7 ? boolean(true) : i.cc() ? cc_test(i, 0) : boolean(false); };
    auto close = [&](u32 q) { // blocks that end before quad q
        while (!st.empty() && st.back().end <= q) {
            Block b = st.back(); st.pop_back();
            if (b.loop) { branch(b.cont); label(b.cont); store(b.counter, op(spv::OpIAdd, t_i32, { load(t_i32, b.counter), i_(b.step) })); stmt(spv::OpBranch, { b.other }); }
            else { branch(b.merge); if (b.other) { label(b.other); stmt(spv::OpBranch, { b.merge }); } }
            label(b.merge);
        }
        if (!st.empty() && !st.back().loop && st.back().other && st.back().els == q) { branch(st.back().merge); label(st.back().other); st.back().other = 0; }
    };
    for (u32 q = 0; q * 16 < info.size; q++) {
        u32 quad = q; Inst i(code + q * 16); q += i.has_const;
        close(quad);
        if (idle(i.op)) {}
        else if (i.op == KIL) {
            Id k = 0;
            if (i.cc() == 7) k = boolean(true);
            else if (i.cc()) for (int c = 0; c < 4; c++) {
                bool dup = false; for (int d = 0; d < c; d++) dup |= i.cc_swz(d) == i.cc_swz(c);
                if (!dup) { Id t = cc_test(i, c); k = k ? op(spv::OpLogicalOr, t_bool, { k, t }) : t; }
            }
            // The pixel is dropped at the end, so that its neighbours still get correct derivatives.
            if (k) { if (killed_var) store(killed_var, op(spv::OpLogicalOr, t_bool, { load(t_bool, killed_var), k })); else kills.push_back(k); }
        } else if (i.op == IFE) {
            u32 els = (i.w[2] & 0x7FFFFFFF) / 4, end = (i.w[3] & 0x7FFFFFFF) / 4; Id c = cond(i); spill();
            Block b{ end, els, false, id(), els == end ? 0u : id(), 0, 0, 0 }; Id then = id();
            stmt(spv::OpSelectionMerge, { b.merge, 0 }); stmt(spv::OpBranchConditional, { c, then, b.other ? b.other : b.merge }); label(then); st.push_back(b);
        } else if (i.op == LOOP || i.op == REP) {
            u32 endc = bits(i.w[2], 2, 8), init = bits(i.w[2], 10, 8), inc = bits(i.w[2], 19, 8), end = (i.w[3] & 0x7FFFFFFF) / 4;
            if (i.op == LOOP && !inc && endc) fail("LOOP without increment", 0, quad);
            Id c = cond(i); Block b{ end, 0, true, id(), id(), id(), local_var(t_i32, i_(0)), (int)std::max(inc, 1u) }; Id test = id(), go = id();
            spill(); store(b.counter, op(spv::OpSelect, t_i32, { c, i_(init), i_(0x7FFFFFF) })); stmt(spv::OpBranch, { b.other });
            label(b.other); stmt(spv::OpLoopMerge, { b.merge, b.cont, 0 }); stmt(spv::OpBranch, { test });
            label(test); Id more = op(spv::OpSLessThan, t_bool, { load(t_i32, b.counter), i_(endc) }); stmt(spv::OpBranchConditional, { more, go, b.merge }); label(go); st.push_back(b);
        } else if (i.op == BRK) {
            size_t n = st.size(); while (n && !st[n - 1].loop) n--;
            if (!n) fail("BRK outside a loop", 0, quad);
            Id c = cond(i), go = id(), leave = id(); spill(); stmt(spv::OpSelectionMerge, { go, 0 }); stmt(spv::OpBranchConditional, { c, leave, go });
            label(leave); stmt(spv::OpBranch, { st[n - 1].merge }); label(go);
        } else if (i.op >= 0x40) fail("opcode", i.op, quad);
        else exec(i, quad);
    }
    close(~0u);

    bool wide = opt.control & 0x40;
    if (opt.alpha_func && opt.alpha_func != 8) {
        static const spv::Op pass[] = { spv::OpNop, spv::OpFOrdLessThan, spv::OpFOrdEqual, spv::OpFOrdLessThanEqual, spv::OpFOrdGreaterThan, spv::OpFUnordNotEqual, spv::OpFOrdGreaterThanEqual };
        kills.push_back(opt.alpha_func == 1 ? boolean(true) : op(spv::OpLogicalNot, t_bool, { op(pass[opt.alpha_func - 1], t_bool, { reg_read(!wide, 0, 3), uni(1, 1) }) }));
    }
    if (opt.stipple) { // row = y mod 32, the highest bit of a row is its leftmost pixel; counted in unscaled pixels from the top left
        Id p[2]; for (int c = 0; c < 2; c++) { Id v = mul(coord(c), ext(GLSLstd450FAbs, t_f32, { uni(0, c) })); p[c] = op(spv::OpBitwiseAnd, t_u32, { op(spv::OpConvertFToU, t_u32, { v }), u(31) }); }
        // Whole numbers at fixed places, chosen by selects: avoids computed uniform-block float indexing issues during LOD transitions.
        Id rows[32], on[5]; for (u32 q = 0; q < 8; q++) { Id v = load(v_u[4], chain(spv::StorageClassUniform, v_u[4], ubo, { u(pattern), u(q) })); for (u32 c = 0; c < 4; c++) rows[q * 4 + c] = extract(t_u32, v, c); }
        for (u32 b = 0; b < 5; b++) { on[b] = op(spv::OpINotEqual, t_bool, { op(spv::OpBitwiseAnd, t_u32, { p[1], u(1u << b) }), u(0) }); for (u32 r = 0; r < 16u >> b; r++) rows[r] = op(spv::OpSelect, t_u32, { on[b], rows[r * 2 + 1], rows[r * 2] }); }
        const Id row = rows[0];
        Id bit = op(spv::OpBitwiseAnd, t_u32, { op(spv::OpShiftRightLogical, t_u32, { row, op(spv::OpISub, t_u32, { u(31), p[0] }) }), u(1) }); kills.push_back(op(spv::OpIEqual, t_bool, { bit, u(0) }));
    }
    Id k = killed_var ? load(t_bool, killed_var) : 0; for (Id x : kills) k = k ? op(spv::OpLogicalOr, t_bool, { k, x }) : x;
    if (k) { Id dead = id(), live = id(); stmt(spv::OpSelectionMerge, { live, 0 }); stmt(spv::OpBranchConditional, { k, dead, live }); label(dead); stmt(spv::OpKill, {}); label(live); }
    for (u32 t = 0; t < 4; t++) if (opt.outputs & 1u << t) { // a register the program never writes reads 0
        Id var = global_var(spv::StorageClassOutput, v_f[4]), c[4]; dec(var, spv::DecorationLocation, { t });
        for (int n = 0; n < 4; n++) c[n] = reg_read(!wide, wide ? COLOR_R[t] : COLOR_H[t], n);
        if (opt.srgb) for (int n = 0; n < 3; n++) { // the shader packer encodes before blending
            Id x = clampf(c[n], 0, 1), hi = op(spv::OpFSub, t_f32, { mul(ext(GLSLstd450Pow, t_f32, { x, f(1 / 2.4f) }), f(1.055f)), f(0.055f) });
            c[n] = op(spv::OpSelect, t_f32, { op(spv::OpFOrdLessThanEqual, t_bool, { x, f(0.0031308f) }), mul(x, f(12.92f)), hi });
        }
        store(var, vec({ c[0], c[1], c[2], c[3] }));
    }
    put(exec_modes, spv::OpExecutionMode, { main_fn, spv::ExecutionModeOriginUpperLeft });
    if (opt.control & 0xE) {
        Id var = global_var(spv::StorageClassOutput, t_f32); dec(var, spv::DecorationBuiltIn, { spv::BuiltInFragDepth }); store(var, reg_read(false, 1, 2));
        put(exec_modes, spv::OpExecutionMode, { main_fn, spv::ExecutionModeDepthReplacing });
    }
    return finish(spv::ExecutionModelFragment);
}
} // namespace

FpInfo fp_scan(const u8* code, u32 max_bytes, u32 control) {
    FpInfo r; u64 rw = 0, hw = 0; // registers written
    for (u32 at = 0;; at += 16) {
        if (at + 16 > max_bytes) throw Unhandled("fragment program without an end");
        Inst i(code + at); u32 quad = at / 16; bool plain = i.op < 0x40 && i.op != KIL && !idle(i.op);
        if (is_tex(i.op)) r.tex_mask |= 1u << i.tex();
        if (i.op == KIL) r.kill = true;
        if (plain) for (int k = 0; k < i.nsrc; k++) if (i.s[k].type == 1) r.in_mask |= 1u << i.input();
        if (plain && !i.no_dst() && (i.w[0] >> 9 & 15)) (i.half() ? hw : rw) |= 1ull << i.dst();
        if (i.has_const) { r.consts.push_back((u16)(quad + 1)); at += 16; if (at + 16 > max_bytes) throw Unhandled("fragment program without an end"); }
        r.size = at + 16; if (i.end) break;
    }
    // Which components of each texture matter: backwards from the outputs through straight code. Where a half register shares bits with a full one, all of it counts.
    std::vector<Inst> l; bool straight = true; for (u32 at = 0; at < r.size;) { l.emplace_back(code + at); straight &= l.back().op < 0x40; at += l.back().has_const ? 32 : 16; }
    u8 F[64] = {}, H[128] = {}; auto all_of = [&](u32 n, bool half) { if (half) H[n] = F[n / 2] = 15; else { F[n] = 15; H[2 * n] = H[2 * n + 1] = 15; } };
    for (int k = 0; k < 4; k++) if (control & 0x40) all_of(COLOR_R[k], false); else all_of(COLOR_H[k], true);
    if (control & 0xE) all_of(1, false);
    for (size_t n = l.size(); n--;) {
        const Inst& i = l[n]; if (!straight) { if (is_tex(i.op)) r.tex_used[i.tex()] = 15; continue; } if (i.op == KIL || idle(i.op)) continue;
        u32 m = i.w[0] >> 9 & 15, d = i.dst(), need; if (i.no_dst()) need = i.cc_set() ? m : 0; else if (i.cc_set()) need = m; else need = m & (i.half() ? H[d] | (F[d / 2] ? 15 : 0) : F[d] | (H[2 * d] || H[2 * d + 1] ? 15 : 0));
        if (!i.no_dst() && i.cc() == 7) (i.half() ? H[d] : F[d]) &= ~m;
        if (is_tex(i.op)) r.tex_used[i.tex()] |= need; if (!need) continue;
        for (int k = 0; k < i.nsrc; k++) if (i.s[k].type == 0) {
            u32 c; switch (i.op) {
            case MOV: case MUL: case ADD: case MAD: case MIN: case MAX: case SLT: case SGE: case SLE: case SGT: case SNE: case SEQ: case FRC: case FLR: case DDX: case DDY: case LRP: c = need; break;
            case DP3: case NRM: case REFL: c = 7; break; case DP2: c = 3; break; case DP2A: c = k == 2 ? 1 : 3; break;
            case RCP: case RSQ: case EX2: case LG2: case COS: case SIN: case POW: case UP2: case UP4: case UPB: case UP16: c = 1; break;
            case DIV: case DIVSQ: c = k ? 1 : need; break; default: c = 15; }
            if (i.op == NRM || i.op == REFL) c |= need;
            u8 from = 0; for (int q = 0; q < 4; q++) if (c >> q & 1) from |= 1 << i.s[k].swz[q];
            const u32 g = i.s[k].reg; if (i.s[k].half) { H[g] |= from; F[g / 2] = 15; } else { F[g] |= from; H[2 * g] = H[2 * g + 1] = 15; } // whoever wrote the other view of these bits
        }
    }
    for (int k = 0; k < 4; k++) {
        u32 full = control & 0x40 ? COLOR_R[k] : COLOR_H[k] / 2;
        if (rw >> full & 1 || (control & 0x40 ? hw >> (full * 2) & 3 : hw >> COLOR_H[k] & 1)) r.out_mask |= 1u << k;
    }
    return r;
}
std::vector<u32> fp_translate(const u8* code, const FpInfo& info, const std::vector<u16>& buffered, const FpOptions& opt) { return Fp(code, info, buffered, opt).run(); }
}
