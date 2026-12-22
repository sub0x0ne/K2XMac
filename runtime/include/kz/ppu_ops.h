// Instruction semantics used by recompiled PPU code, following the PowerPC and AltiVec ISA definitions.
#pragma once
#include "ppu_context.h"
#include "reservation.h"

#define KZ_INL static __forceinline

// ---- memory. Scalar accesses are volatile so guest spin-waits are never hoisted out of loops.
#define EA(x) (base + (u32)(x))
KZ_INL u16 bs(u16 v) { return __builtin_bswap16(v); }
KZ_INL u32 bs(u32 v) { return __builtin_bswap32(v); }
KZ_INL u64 bs(u64 v) { return __builtin_bswap64(v); }
KZ_INL u8 ld8(u8* p) { return *(volatile u8*)p; }
KZ_INL u16 ld16(u8* p) { return bs((u16)*(volatile u16*)p); }
KZ_INL u32 ld32(u8* p) { return bs((u32)*(volatile u32*)p); }
KZ_INL u64 ld64(u8* p) { return bs((u64)*(volatile u64*)p); }
KZ_INL void st8(u8* p, u8 v) { *(volatile u8*)p = v; }
KZ_INL void st16(u8* p, u16 v) { *(volatile u16*)p = bs(v); }
KZ_INL void st32(u8* p, u32 v) { *(volatile u32*)p = bs(v); }
KZ_INL void st64(u8* p, u64 v) { *(volatile u64*)p = bs(v); }
// Single precision loads and stores rearrange bits. They never round, and signalling NaNs (or integers that look like
// one) pass through unchanged, which an x86 conversion would not do.
KZ_INL double ldf32(u8* p) {
    u32 w = ld32(p); float f = __builtin_bit_cast(float, w);
    if (f != f) [[unlikely]] return __builtin_bit_cast(double, (u64)(w >> 31) << 63 | 0x7FF0000000000000ull | (u64)(w & 0x7FFFFF) << 29);
    return (double)f;
}
// true for nonzero doubles below the normal single precision range
KZ_INL bool below_single(u64 u) { return (u << 1) - 1 < (897ull << 53) - 1; }
KZ_INL double ldf64(u8* p) { return __builtin_bit_cast(double, ld64(p)); }
KZ_INL void stf32(u8* p, double v) {
    u64 u = __builtin_bit_cast(u64, v);
    u32 w = (u32)(u >> 32) & 0xC0000000 | (u32)(u >> 29) & 0x3FFFFFFF;
    if (below_single(u)) [[unlikely]] { // denormalize by truncation; results below that range are undefined, use zero
        u32 e = u >> 52 & 2047;
        w = (u32)(u >> 63) << 31 | (e >= 874 ? (u32)(((u & ((1ull << 52) - 1)) | 1ull << 52) >> (926 - e)) : 0);
    }
    st32(p, w);
}
KZ_INL void stf64(u8* p, double v) { st64(p, __builtin_bit_cast(u64, v)); }

// ---- reservations, shared with SPU GETLLAR/PUTLLC (reservation.h)
KZ_INL u32 lwarx(PPUContext& c, u8* base, u32 ea) {
    c.res_ver = kz::res_version(kz::res_word(ea)); // before the value, so that a store in between is noticed
    u32 raw = __atomic_load_n((u32*)(base + ea), __ATOMIC_ACQUIRE);
    c.res_addr = ea; c.res_val = raw; return bs(raw);
}
KZ_INL u64 ldarx(PPUContext& c, u8* base, u32 ea) {
    c.res_ver = kz::res_version(kz::res_word(ea));
    u64 raw = __atomic_load_n((u64*)(base + ea), __ATOMIC_ACQUIRE);
    c.res_addr = ea; c.res_val = raw; return bs(raw);
}
KZ_INL void cr0_cond(PPUContext& c, bool ok) { c.cr[0] = 0; c.cr[1] = 0; c.cr[2] = ok; c.cr[3] = c.xer_so; }
template <class T> KZ_INL bool store_cond(PPUContext& c, u8* base, u32 ea, T raw) {
    bool ok = c.res_addr == ea && ea; c.res_addr = 0;
    if (!ok) return false;
    auto& w = kz::res_word(ea); u32 v = c.res_ver;
    if (!kz::res_lock_if(w, v)) return false;
    T expect = (T)c.res_val; // a plain store from another thread can still come in here, hence the second atomic operation
    ok = __atomic_compare_exchange_n((T*)(base + ea), &expect, raw, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    kz::res_unlock(w, v, ok); return ok;
}
KZ_INL void stwcx(PPUContext& c, u8* base, u32 ea, u32 v) { cr0_cond(c, store_cond<u32>(c, base, ea, bs(v))); }
KZ_INL void stdcx(PPUContext& c, u8* base, u32 ea, u64 v) { cr0_cond(c, store_cond<u64>(c, base, ea, bs(v))); }
// l: the variables of a function that keeps its registers in them (tools/ppurecomp/regs.cpp); the reservation stays in the context
KZ_INL void stwcx_l(PPUContext& c, PPUContext& l, u8* base, u32 ea, u32 v) { cr0_cond(l, store_cond<u32>(c, base, ea, bs(v))); }
KZ_INL void stdcx_l(PPUContext& c, PPUContext& l, u8* base, u32 ea, u64 v) { cr0_cond(l, store_cond<u64>(c, base, ea, bs(v))); }

// ---- integer
template <class T> KZ_INL void cmp(PPUContext& c, int f, T a, T b) {
    c.cr[f * 4] = a < b; c.cr[f * 4 + 1] = a > b; c.cr[f * 4 + 2] = a == b; c.cr[f * 4 + 3] = c.xer_so;
}
KZ_INL void rc0(PPUContext& c, u64 v) { cmp<s64>(c, 0, (s64)v, 0); }
KZ_INL u64 addc(PPUContext& c, u64 a, u64 b) { u64 r = a + b; c.xer_ca = r < a; return r; }
KZ_INL u64 adde(PPUContext& c, u64 a, u64 b) {
    u64 t = a + b, r = t + c.xer_ca; c.xer_ca = (t < a) | (r < t); return r;
}
KZ_INL u64 slw(u64 a, u64 n) { n &= 63; return n > 31 ? 0 : (u32)((u32)a << n); }
KZ_INL u64 srw(u64 a, u64 n) { n &= 63; return n > 31 ? 0 : (u32)a >> n; }
KZ_INL u64 sld(u64 a, u64 n) { n &= 127; return n > 63 ? 0 : a << n; }
KZ_INL u64 srd(u64 a, u64 n) { n &= 127; return n > 63 ? 0 : a >> n; }
KZ_INL u64 sraw(PPUContext& c, u64 a, u64 n) {
    s32 s = (s32)a; n &= 63;
    if (n > 31) { c.xer_ca = s < 0; return (s64)(s >> 31); }
    c.xer_ca = s < 0 && ((u32)s & ((1u << n) - 1)); return (s64)(s >> n);
}
KZ_INL u64 srad(PPUContext& c, u64 a, u64 n) {
    s64 s = (s64)a; n &= 127;
    if (n > 63) { c.xer_ca = s < 0; return s >> 63; }
    c.xer_ca = s < 0 && ((u64)s & ((1ull << n) - 1)); return s >> n;
}
KZ_INL u64 rotl32x2(u64 a, u32 n) { return __builtin_rotateleft64((u64)(u32)a << 32 | (u32)a, n & 31); }
KZ_INL u64 divw(u64 a, u64 b) {
    s32 x = (s32)a, y = (s32)b; if (!y || (x == INT32_MIN && y == -1)) return 0; return (s64)(x / y);
}
KZ_INL u64 divwu(u64 a, u64 b) { return (u32)b ? (u32)a / (u32)b : 0; }
KZ_INL u64 divd(u64 a, u64 b) {
    s64 x = (s64)a, y = (s64)b; if (!y || (x == INT64_MIN && y == -1)) return 0; return x / y;
}
KZ_INL u64 divdu(u64 a, u64 b) { return b ? a / b : 0; }
KZ_INL u64 mulhd(u64 a, u64 b) { return (u64)(((__int128)(s64)a * (s64)b) >> 64); }
KZ_INL u64 mulhdu(u64 a, u64 b) { return (u64)(((unsigned __int128)a * b) >> 64); }
KZ_INL u32 cr_get(const PPUContext& c) { u32 v = 0; for (int i = 0; i < 32; i++) v = v << 1 | c.cr[i]; return v; }
KZ_INL void cr_set(PPUContext& c, u32 v, u32 fxm) {
    for (int f = 0; f < 8; f++) if (fxm >> (7 - f) & 1) for (int b = 0; b < 4; b++) c.cr[f * 4 + b] = v >> (31 - f * 4 - b) & 1;
}
KZ_INL u64 xer_get(const PPUContext& c) { return (u32)c.xer_so << 31 | c.xer_ov << 30 | c.xer_ca << 29; }
KZ_INL void xer_set(PPUContext& c, u64 v) { c.xer_so = v >> 31 & 1; c.xer_ov = v >> 30 & 1; c.xer_ca = v >> 29 & 1; }
KZ_INL void lswi(PPUContext& c, u8* base, u32 rd, u32 ea, u32 n) {
    for (u32 i = 0; i < n; i++) {
        u64& r = c.r[(rd + i / 4) & 31]; if (!(i & 3)) r = 0;
        r |= (u64)ld8(EA(ea + i)) << (24 - 8 * (i & 3));
    }
}
KZ_INL void stswi(PPUContext& c, u8* base, u32 rs, u32 ea, u32 n) {
    for (u32 i = 0; i < n; i++) st8(EA(ea + i), (u8)(c.r[(rs + i / 4) & 31] >> (24 - 8 * (i & 3))));
}

// ---- scalar float
KZ_INL void fcmp(PPUContext& c, int f, double a, double b) {
    c.cr[f * 4] = a < b; c.cr[f * 4 + 1] = a > b; c.cr[f * 4 + 2] = a == b; c.cr[f * 4 + 3] = a != a || b != b;
}
KZ_INL double to_s(double v) { return (double)(float)v; }
KZ_INL double fma_(double a, double c, double b) {
#if defined(__APPLE__) && defined(__aarch64__)
    return __builtin_fma(a, c, b); // SIMDe scalar fallback rounds twice
#else
    return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(c), _mm_set_sd(b)));
#endif
}
// Single precision multiply-add. Rounding to double first and to single afterwards is wrong when the double result sits
// exactly between two singles, so decide those cases from the part that the first rounding dropped.
inline __declspec(noinline) double fmas_tie(double a, double c, double b, double r) {
    u64 u = __builtin_bit_cast(u64, r);
    if (!__builtin_isfinite(r) || _MM_GET_ROUNDING_MODE() != _MM_ROUND_NEAREST) return to_s(r);
    double p = a * c, t = p + b, q = t - p;
    double rest = (t - r) + ((p - (t - q)) + (b - q)) + fma_(a, c, -p);
    if (rest != 0 && !(u & 1)) u += (rest > 0) == (r > 0) ? 1 : -1; // round to odd
    return to_s(__builtin_bit_cast(double, u));
}
KZ_INL double fmas_(double a, double c, double b) {
    double r = fma_(a, c, b); u64 u = __builtin_bit_cast(u64, r);
    if ((u & 0x1FFFFFFF) == 0x10000000 || below_single(u)) [[unlikely]] return fmas_tie(a, c, b, r);
    return to_s(r);
}
KZ_INL u64 fctiwz(double v) {
    s32 r = v != v ? INT32_MIN : v >= 2147483647.0 ? INT32_MAX : v <= -2147483648.0 ? INT32_MIN : (s32)v;
    return 0xFFF8000000000000ull | (u32)r;
}
KZ_INL u64 fctidz(double v) {
    return (u64)(v != v ? INT64_MIN : v >= 9223372036854775808.0 ? INT64_MAX : v < -9223372036854775808.0 ? INT64_MIN : (s64)v);
}
KZ_INL u64 fctiw(double v) { return fctiwz(__builtin_nearbyint(v)); }
KZ_INL u64 fctid(double v) { return fctidz(__builtin_nearbyint(v)); }
KZ_INL void fpscr_set(PPUContext& c, u32 v, u32 mask) {
    c.fpscr = (c.fpscr & ~mask) | (v & mask);
    static const u32 rn[4] = { _MM_ROUND_NEAREST, _MM_ROUND_TOWARD_ZERO, _MM_ROUND_UP, _MM_ROUND_DOWN };
    _MM_SET_ROUNDING_MODE(rn[c.fpscr & 3]);
}

// ---- AltiVec
// Float operations keep denormals (VSCR[NJ] = 0) and follow the MXCSR rounding mode, which only mtfsf can change.
typedef __m128i V; typedef __m128 F;
KZ_INL F vf(V a) { return _mm_castsi128_ps(a); }
KZ_INL V vi(F a) { return _mm_castps_si128(a); }
KZ_INL V vrev(V a) { return _mm_shuffle_epi8(a, _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15)); }
KZ_INL V lvx(u8* base, u32 ea) { return vrev(_mm_load_si128((V*)(base + (ea & ~15u)))); }
KZ_INL void stvx(u8* base, u32 ea, V a) { _mm_store_si128((V*)(base + (ea & ~15u)), vrev(a)); }
KZ_INL V viota() { return _mm_set_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0); }
// whole-register byte shifts with zero fill, n in 0..16
KZ_INL V vshl_bytes(V a, u32 n) { // toward guest byte 0
    V idx = _mm_sub_epi8(viota(), _mm_set1_epi8((char)n)); return _mm_shuffle_epi8(a, idx);
}
KZ_INL V vshr_bytes(V a, u32 n) { // toward guest byte 15
    V idx = _mm_add_epi8(viota(), _mm_set1_epi8((char)n));
    return _mm_andnot_si128(_mm_cmpgt_epi8(idx, _mm_set1_epi8(15)), _mm_shuffle_epi8(a, idx));
}
KZ_INL V lvlx(u8* base, u32 ea) { return vshl_bytes(lvx(base, ea), ea & 15); }
KZ_INL V lvrx(u8* base, u32 ea) { return (ea & 15) ? vshr_bytes(lvx(base, ea), 16 - (ea & 15)) : _mm_setzero_si128(); }
KZ_INL void stvlx(u8* base, u32 ea, V a) { VReg t{a}; for (u32 i = 0, n = 16 - (ea & 15); i < n; i++) st8(EA(ea + i), t.b[15 - i]); }
KZ_INL void stvrx(u8* base, u32 ea, V a) { VReg t{a}; u32 n = ea & 15; for (u32 i = 0; i < n; i++) st8(EA(ea - n + i), t.b[n - 1 - i]); }
KZ_INL void stvebx(u8* base, u32 ea, V a) { VReg t{a}; st8(EA(ea), t.b[15 - (ea & 15)]); }
KZ_INL void stvehx(u8* base, u32 ea, V a) { VReg t{a}; st16(EA(ea & ~1u), t.h[7 - (ea >> 1 & 7)]); }
KZ_INL void stvewx(u8* base, u32 ea, V a) { VReg t{a}; st32(EA(ea & ~3u), t.w[3 - (ea >> 2 & 3)]); }
KZ_INL V lvsl(u32 ea) { return _mm_sub_epi8(_mm_set1_epi8((char)(15 + (ea & 15))), viota()); }
KZ_INL V lvsr(u32 ea) { return _mm_sub_epi8(_mm_set1_epi8((char)(31 - (ea & 15))), viota()); }
KZ_INL V vperm(V a, V b, V c) {
    V s = _mm_and_si128(_mm_xor_si128(c, _mm_set1_epi8(15)), _mm_set1_epi8(15));
    return _mm_blendv_epi8(_mm_shuffle_epi8(a, s), _mm_shuffle_epi8(b, s), _mm_slli_epi16(c, 3));
}
KZ_INL V vsel(V a, V b, V c) { return _mm_or_si128(_mm_andnot_si128(c, a), _mm_and_si128(c, b)); }
KZ_INL V vxor80(V a) { return _mm_xor_si128(a, _mm_set1_epi8((char)0x80)); }
KZ_INL V vsxh(V a) { return _mm_xor_si128(a, _mm_set1_epi16((short)0x8000)); }
KZ_INL V vsxw(V a) { return _mm_xor_si128(a, _mm_set1_epi32((int)0x80000000)); }
KZ_INL V vnot(V a) { return _mm_xor_si128(a, _mm_set1_epi32(-1)); }
// Saturating ops do not track VSCR[SAT]: v1.00 text contains no mfvscr/mtvscr, so nothing can observe it.
// The recompiler rejects those two instructions, so a build that uses them fails loudly.
#define VLOOP(N, EXPR) VReg A{a}, B{b}, R; for (int i = 0; i < N; i++) { EXPR; } return R.i
template <class T> KZ_INL T clampv(s64 v) {
    constexpr s64 lo = (T)-1 < (T)0 ? -(1ll << (sizeof(T) * 8 - 1)) : 0;
    constexpr s64 hi = (T)-1 < (T)0 ? (1ll << (sizeof(T) * 8 - 1)) - 1 : (1ll << (sizeof(T) * 8)) - 1;
    return (T)(v < lo ? lo : v > hi ? hi : v);
}
KZ_INL V vadduws(V a, V b) { V r = _mm_add_epi32(a, b); return _mm_or_si128(r, _mm_cmpgt_epi32(vsxw(a), vsxw(r))); }
KZ_INL V vsubuws(V a, V b) { return _mm_sub_epi32(_mm_max_epu32(a, b), b); }
KZ_INL V vaddsws(V a, V b) { VLOOP(4, R.sw[i] = clampv<s32>((s64)A.sw[i] + B.sw[i])); }
KZ_INL V vsubsws(V a, V b) { VLOOP(4, R.sw[i] = clampv<s32>((s64)A.sw[i] - B.sw[i])); }
KZ_INL V vaddcuw(V a, V b) { return _mm_srli_epi32(_mm_cmpgt_epi32(vsxw(a), vsxw(_mm_add_epi32(a, b))), 31); }
KZ_INL V vsubcuw(V a, V b) { return _mm_srli_epi32(_mm_cmpeq_epi32(_mm_max_epu32(a, b), a), 31); }
KZ_INL V vavgsb(V a, V b) { return vxor80(_mm_avg_epu8(vxor80(a), vxor80(b))); }
KZ_INL V vavgsh(V a, V b) { return vsxh(_mm_avg_epu16(vsxh(a), vsxh(b))); }
KZ_INL V vavguw(V a, V b) { VLOOP(4, R.w[i] = (u32)(((u64)A.w[i] + B.w[i] + 1) >> 1)); }
KZ_INL V vavgsw(V a, V b) { VLOOP(4, R.sw[i] = (s32)(((s64)A.sw[i] + B.sw[i] + 1) >> 1)); }
KZ_INL V vrlb(V a, V b) { VLOOP(16, R.b[i] = __builtin_rotateleft8(A.b[i], B.b[i] & 7)); }
KZ_INL V vrlh(V a, V b) { VLOOP(8, R.h[i] = __builtin_rotateleft16(A.h[i], B.h[i] & 15)); }
KZ_INL V vm31(V b) { return _mm_and_si128(b, _mm_set1_epi32(31)); }
KZ_INL V vrlw(V a, V b) { b = vm31(b); return _mm_or_si128(_mm_sllv_epi32(a, b), _mm_srlv_epi32(a, _mm_sub_epi32(_mm_set1_epi32(32), b))); }
KZ_INL V vslb(V a, V b) { VLOOP(16, R.b[i] = (u8)(A.b[i] << (B.b[i] & 7))); }
KZ_INL V vsrb(V a, V b) { VLOOP(16, R.b[i] = (u8)(A.b[i] >> (B.b[i] & 7))); }
KZ_INL V vsrab(V a, V b) { VLOOP(16, R.sb[i] = (s8)(A.sb[i] >> (B.b[i] & 7))); }
KZ_INL V vslh(V a, V b) { VLOOP(8, R.h[i] = (u16)(A.h[i] << (B.h[i] & 15))); }
KZ_INL V vsrh(V a, V b) { VLOOP(8, R.h[i] = (u16)(A.h[i] >> (B.h[i] & 15))); }
KZ_INL V vsrah(V a, V b) { VLOOP(8, R.sh[i] = (s16)(A.sh[i] >> (B.h[i] & 15))); }
KZ_INL V vslw(V a, V b) { return _mm_sllv_epi32(a, vm31(b)); }
KZ_INL V vsrw(V a, V b) { return _mm_srlv_epi32(a, vm31(b)); }
KZ_INL V vsraw(V a, V b) { return _mm_srav_epi32(a, vm31(b)); }
KZ_INL V vsl(V a, V b) {
    int n = _mm_cvtsi128_si32(b) & 7; V c = _mm_cvtsi32_si128(n), d = _mm_cvtsi32_si128(64 - n);
    return _mm_or_si128(_mm_sll_epi64(a, c), _mm_srl_epi64(_mm_slli_si128(a, 8), d));
}
KZ_INL V vsr(V a, V b) {
    int n = _mm_cvtsi128_si32(b) & 7; V c = _mm_cvtsi32_si128(n), d = _mm_cvtsi32_si128(64 - n);
    return _mm_or_si128(_mm_srl_epi64(a, c), _mm_sll_epi64(_mm_srli_si128(a, 8), d));
}
KZ_INL V vslo(V a, V b) { return vshl_bytes(a, _mm_cvtsi128_si32(b) >> 3 & 15); }
KZ_INL V vsro(V a, V b) { return vshr_bytes(a, _mm_cvtsi128_si32(b) >> 3 & 15); }
// guest even elements sit at odd host indices
KZ_INL V hi16s(V a) { return _mm_srai_epi32(a, 16); }
KZ_INL V lo16s(V a) { return _mm_srai_epi32(_mm_slli_epi32(a, 16), 16); }
KZ_INL V hi16u(V a) { return _mm_srli_epi32(a, 16); }
KZ_INL V lo16u(V a) { return _mm_and_si128(a, _mm_set1_epi32(0xFFFF)); }
KZ_INL V hi8s(V a) { return _mm_srai_epi16(a, 8); }
KZ_INL V lo8s(V a) { return _mm_srai_epi16(_mm_slli_epi16(a, 8), 8); }
KZ_INL V hi8u(V a) { return _mm_srli_epi16(a, 8); }
KZ_INL V lo8u(V a) { return _mm_and_si128(a, _mm_set1_epi16(0xFF)); }
KZ_INL V vmsumuhm(V a, V b, V c) {
    return _mm_add_epi32(c, _mm_add_epi32(_mm_mullo_epi32(lo16u(a), lo16u(b)), _mm_mullo_epi32(hi16u(a), hi16u(b))));
}
KZ_INL V vmsumshs(V a, V b, V c) {
    VReg C{c}; VLOOP(4, R.sw[i] = clampv<s32>((s64)A.sh[2 * i] * B.sh[2 * i] + (s64)A.sh[2 * i + 1] * B.sh[2 * i + 1] + C.sw[i]));
}
KZ_INL V vmsumuhs(V a, V b, V c) {
    VReg C{c}; VLOOP(4, R.w[i] = clampv<u32>((s64)A.h[2 * i] * B.h[2 * i] + (s64)A.h[2 * i + 1] * B.h[2 * i + 1] + C.w[i]));
}
KZ_INL V vmsumubm(V a, V b, V c) {
    V s = _mm_add_epi32(_mm_madd_epi16(lo8u(a), lo8u(b)), _mm_madd_epi16(hi8u(a), hi8u(b))); return _mm_add_epi32(c, s);
}
KZ_INL V vmsummbm(V a, V b, V c) {
    V s = _mm_add_epi32(_mm_madd_epi16(lo8s(a), lo8u(b)), _mm_madd_epi16(hi8s(a), hi8u(b))); return _mm_add_epi32(c, s);
}
KZ_INL V vmhaddshs(V a, V b, V c) { VReg C{c}; VLOOP(8, R.sh[i] = clampv<s16>(((s32)A.sh[i] * B.sh[i] >> 15) + C.sh[i])); }
KZ_INL V vmhraddshs(V a, V b, V c) { VReg C{c}; VLOOP(8, R.sh[i] = clampv<s16>((((s32)A.sh[i] * B.sh[i] + 0x4000) >> 15) + C.sh[i])); }
KZ_INL V vsum4ubs(V a, V b) { VLOOP(4, R.w[i] = clampv<u32>((s64)A.b[4 * i] + A.b[4 * i + 1] + A.b[4 * i + 2] + A.b[4 * i + 3] + B.w[i])); }
KZ_INL V vsum4sbs(V a, V b) { VLOOP(4, R.sw[i] = clampv<s32>((s64)A.sb[4 * i] + A.sb[4 * i + 1] + A.sb[4 * i + 2] + A.sb[4 * i + 3] + B.sw[i])); }
KZ_INL V vsum4shs(V a, V b) { VLOOP(4, R.sw[i] = clampv<s32>((s64)A.sh[2 * i] + A.sh[2 * i + 1] + B.sw[i])); }
KZ_INL V vsum2sws(V a, V b) { VLOOP(2, R.sw[2 * i] = clampv<s32>((s64)A.sw[2 * i] + A.sw[2 * i + 1] + B.sw[2 * i]); R.sw[2 * i + 1] = 0); }
KZ_INL V vsumsws(V a, V b) {
    VReg A{a}, B{b}, R; R.i = _mm_setzero_si128();
    R.sw[0] = clampv<s32>((s64)A.sw[0] + A.sw[1] + A.sw[2] + A.sw[3] + B.sw[0]); return R.i;
}
KZ_INL V vpkuhum(V a, V b) { return _mm_packus_epi16(lo8u(b), lo8u(a)); }
KZ_INL V vpkuwum(V a, V b) { return _mm_packus_epi32(lo16u(b), lo16u(a)); }
KZ_INL V vpkuhus(V a, V b) { V m = _mm_set1_epi16(0xFF); return _mm_packus_epi16(_mm_min_epu16(b, m), _mm_min_epu16(a, m)); }
KZ_INL V vpkuwus(V a, V b) { V m = _mm_set1_epi32(0xFFFF); return _mm_packus_epi32(_mm_min_epu32(b, m), _mm_min_epu32(a, m)); }
KZ_INL V vpkpx(V a, V b) {
    auto p = [](V x) { // 8:8:8:8 -> 1:5:5:5
        V r = _mm_and_si128(_mm_srli_epi32(x, 9), _mm_set1_epi32(0xFC00));
        V g = _mm_and_si128(_mm_srli_epi32(x, 6), _mm_set1_epi32(0x3E0));
        V l = _mm_and_si128(_mm_srli_epi32(x, 3), _mm_set1_epi32(0x1F));
        return _mm_or_si128(r, _mm_or_si128(g, l)); };
    return _mm_packus_epi32(p(b), p(a));
}
KZ_INL V vupkpx(V h) { // four 1:5:5:5 halfwords in the low lanes
    V x = _mm_cvtepi16_epi32(h);
    V r = _mm_and_si128(_mm_slli_epi32(x, 6), _mm_set1_epi32(0x1F0000));
    V g = _mm_and_si128(_mm_slli_epi32(x, 3), _mm_set1_epi32(0x1F00));
    return _mm_or_si128(_mm_or_si128(_mm_and_si128(x, _mm_set1_epi32((int)0xFF000000)), r), _mm_or_si128(g, _mm_and_si128(x, _mm_set1_epi32(0x1F))));
}
KZ_INL V vctsxs(V b, int n) {
    F x = _mm_mul_ps(vf(b), _mm_set1_ps((float)(1u << n)));
    V r = _mm_cvttps_epi32(x);                                                  // out of range gives 0x80000000
    r = _mm_blendv_epi8(r, _mm_set1_epi32(0x7FFFFFFF), vi(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.0f))));
    return _mm_and_si128(r, vi(_mm_cmpord_ps(x, x)));                            // NaN gives 0
}
KZ_INL V vctuxs(V b, int n) {
    VReg X{vi(_mm_mul_ps(vf(b), _mm_set1_ps((float)(1u << n))))}, R;
    for (int i = 0; i < 4; i++) { float f = X.fl[i]; R.w[i] = !(f > 0) ? 0 : f >= 4294967296.0f ? 0xFFFFFFFFu : (u32)f; }
    return R.i;
}
KZ_INL V vcfsx(V b, int n) { return vi(_mm_mul_ps(_mm_cvtepi32_ps(b), _mm_set1_ps(1.0f / (float)(1u << n)))); }
KZ_INL V vcfux(V b, int n) { VReg B{b}, R; for (int i = 0; i < 4; i++) R.fl[i] = (float)B.w[i] * (1.0f / (float)(1u << n)); return R.i; }
KZ_INL V vnmsubfp(V a, V b, V c) { return vi(_mm_xor_ps(_mm_fmsub_ps(vf(a), vf(c), vf(b)), _mm_set1_ps(-0.0f))); } // -(a*c - b): exact zero is -0
// x86 returns the second operand for NaNs and for zeros of either sign; AltiVec returns a NaN, and orders -0 below +0
KZ_INL V vmaxfp(V a, V b) {
    F x = vf(a), y = vf(b); return vi(_mm_or_ps(_mm_and_ps(_mm_max_ps(x, y), _mm_max_ps(y, x)), _mm_cmpunord_ps(x, y)));
}
KZ_INL V vminfp(V a, V b) {
    F x = vf(a), y = vf(b); return vi(_mm_or_ps(_mm_or_ps(_mm_min_ps(x, y), _mm_min_ps(y, x)), _mm_cmpunord_ps(x, y)));
}
KZ_INL V vrefp(V b) { return vi(_mm_div_ps(_mm_set1_ps(1.0f), vf(b))); }
KZ_INL V vrsqrtefp(V b) { return vi(_mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(vf(b)))); }
KZ_INL V vexptefp(V b) { VReg B{b}, R; for (int i = 0; i < 4; i++) R.fl[i] = __builtin_exp2f(B.fl[i]); return R.i; }
KZ_INL V vlogefp(V b) { VReg B{b}, R; for (int i = 0; i < 4; i++) R.fl[i] = __builtin_log2f(B.fl[i]); return R.i; }
KZ_INL V vcmpbfp(V a, V b) {
    F nle = _mm_cmpnle_ps(vf(a), vf(b)), nge = _mm_cmpnge_ps(vf(a), _mm_xor_ps(vf(b), _mm_set1_ps(-0.0f)));
    return _mm_or_si128(_mm_and_si128(vi(nle), _mm_set1_epi32((int)0x80000000)), _mm_and_si128(vi(nge), _mm_set1_epi32(0x40000000)));
}
KZ_INL void cr6(PPUContext& c, V m) {
    int k = _mm_movemask_epi8(m); c.cr[24] = k == 0xFFFF; c.cr[25] = 0; c.cr[26] = k == 0; c.cr[27] = 0;
}
KZ_INL void cr6_bounds(PPUContext& c, V m) { c.cr[24] = 0; c.cr[25] = 0; c.cr[26] = _mm_testz_si128(m, m); c.cr[27] = 0; }

// ---- control flow
#define KZ_CALL_INDIRECT(from, target) do { u32 t_ = (u32)(target) & ~3u; \
    PPUFunc* f_ = t_ - kz_text_begin < kz_text_end - kz_text_begin ? kz_func_table[(t_ - kz_text_begin) >> 2] : nullptr; \
    if (!f_) [[unlikely]] kz_bad_call(ctx, from, t_); f_(ctx, base); } while (0)
#define KZ_TAIL_INDIRECT(from, target) do { u32 t_ = (u32)(target) & ~3u; \
    PPUFunc* f_ = t_ - kz_text_begin < kz_text_end - kz_text_begin ? kz_func_table[(t_ - kz_text_begin) >> 2] : nullptr; \
    if (!f_) [[unlikely]] kz_bad_call(ctx, from, t_); [[clang::musttail]] return f_(ctx, base); } while (0)
