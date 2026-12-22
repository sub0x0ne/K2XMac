// SPU instruction semantics as host vector operations. Written from the SPU ISA v1.2.
// Operand convention: SpuVec holds the register byte-reversed, so SPU word n is host lane 3-n and the
// whole register is the same 128-bit integer on both sides. Shifts and rotates are therefore numeric.
#pragma once
#include "spu_context.h"
#include "spu_estimate_tables.h"

// 0: exact extended-range single precision (default). 1: skip the exponent-255 check.
#ifndef KZ_SPU_FAST_FLOAT
#define KZ_SPU_FAST_FLOAT 0
#endif

#define SPUOP static __forceinline
#if defined(__aarch64__)
#define KZ_VECTORCALL
#else
#define KZ_VECTORCALL __vectorcall
#endif

namespace kz::spu {
using V = SpuVec;

SPUOP V K(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    return _mm_set_epi32((int)w0, (int)w1, (int)w2, (int)w3);
}
SPUOP V s32(int32_t v) { return _mm_set1_epi32(v); }
SPUOP V s16(int32_t v) { return _mm_set1_epi16((short)v); }
SPUOP V s8(int32_t v) { return _mm_set1_epi8((char)v); }
SPUOP V vnot(V a) { return _mm_xor_si128(a, s32(-1)); }
SPUOP __m128 f(V a) { return _mm_castsi128_ps(a); }
SPUOP V i(__m128 a) { return _mm_castps_si128(a); }
SPUOP uint32_t w0(V a) { return spu_word0(a); }
SPUOP uint32_t h1(V a) { return (uint32_t)_mm_extract_epi16(a, 6); }  // low halfword of word 0
SPUOP V pref(uint32_t v) { return spu_pref(v); }

// ---- memory
SPUOP V rev(V a) { return _mm_shuffle_epi8(a, _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15)); }
SPUOP V ld(const uint8_t* ls, uint32_t a) { return rev(_mm_load_si128((const V*)(ls + (a & 0x3fff0)))); }
SPUOP void st(uint8_t* ls, uint32_t a, V v) { _mm_store_si128((V*)(ls + (a & 0x3fff0)), rev(v)); }
// Stops the compiler from caching local store in polling loops.
SPUOP void poll() { __atomic_signal_fence(__ATOMIC_SEQ_CST); }   // (an asm statement here makes clang add x87 wait instructions)
SPUOP void hide(V& a) { __asm__("" : "+x"(a)); }  // keeps the compiler from treating a as a constant
SPUOP void fence() { _mm_mfence(); }
SPUOP void order() { __asm__ volatile("" ::: "memory"); }

// ---- constants
SPUOP V il(int32_t v) { return s32(v); }
SPUOP V ilh(int32_t v) { return s16(v); }
SPUOP V ilhu(uint32_t v) { return s32((int)(v << 16)); }
SPUOP V iohl(V t, uint32_t v) { return _mm_or_si128(t, s32((int)v)); }
SPUOP V ila(uint32_t v) { return s32((int)v); }
SPUOP V mask8(uint32_t v) {
    V b = _mm_shuffle_epi8(_mm_cvtsi32_si128((int)v), _mm_set_epi8(1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0));
    V m = _mm_set1_epi64x((long long)0x8040201008040201ull);
    return _mm_cmpeq_epi8(_mm_and_si128(b, m), m);
}
SPUOP V fsmbi(uint32_t v) { return mask8(v); }

// ---- integer arithmetic
SPUOP V a(V a, V b) { return _mm_add_epi32(a, b); }
SPUOP V ai(V a, int32_t n) { return _mm_add_epi32(a, s32(n)); }
SPUOP V ah(V a, V b) { return _mm_add_epi16(a, b); }
SPUOP V ahi(V a, int32_t n) { return _mm_add_epi16(a, s16(n)); }
SPUOP V sf(V a, V b) { return _mm_sub_epi32(b, a); }
SPUOP V sfi(V a, int32_t n) { return _mm_sub_epi32(s32(n), a); }
SPUOP V sfh(V a, V b) { return _mm_sub_epi16(b, a); }
SPUOP V sfhi(V a, int32_t n) { return _mm_sub_epi16(s16(n), a); }
SPUOP V one(V m) { return _mm_srli_epi32(m, 31); }
SPUOP V gtu32(V a, V b) { V s = s32(INT32_MIN); return _mm_cmpgt_epi32(_mm_xor_si128(a, s), _mm_xor_si128(b, s)); }
SPUOP V cg(V a, V b) { return one(gtu32(a, _mm_add_epi32(a, b))); }
SPUOP V bg(V a, V b) { return _mm_add_epi32(gtu32(a, b), s32(1)); }
SPUOP V addx(V a, V b, V t) { return _mm_add_epi32(_mm_add_epi32(a, b), _mm_and_si128(t, s32(1))); }
SPUOP V sfx(V a, V b, V t) { return _mm_add_epi32(_mm_sub_epi32(b, a), _mm_sub_epi32(_mm_and_si128(t, s32(1)), s32(1))); }
SPUOP V cgx(V a, V b, V t) {
    V s = _mm_add_epi32(a, b), r = _mm_add_epi32(s, _mm_and_si128(t, s32(1)));
    return one(_mm_or_si128(gtu32(a, s), gtu32(s, r)));
}
SPUOP V bgx(V a, V b, V t) {  // 1 = no borrow from b - a - !t
    V in = _mm_cmpeq_epi32(_mm_and_si128(t, s32(1)), s32(1));
    return one(_mm_or_si128(gtu32(b, a), _mm_and_si128(in, _mm_cmpeq_epi32(a, b))));
}
SPUOP V mpy(V a, V b) { return _mm_madd_epi16(_mm_and_si128(a, s32(0xffff)), b); }
SPUOP V mpyu(V a, V b) {
    return _mm_blend_epi16(_mm_mullo_epi16(a, b), _mm_slli_epi32(_mm_mulhi_epu16(a, b), 16), 0xaa);
}
SPUOP V mpyi(V a, int32_t n) { return mpy(a, s16(n)); }
SPUOP V mpyui(V a, int32_t n) { return mpyu(a, s16(n)); }
SPUOP V mpya(V a, V b, V c) { return _mm_add_epi32(mpy(a, b), c); }
SPUOP V mpyh(V a, V b) { return _mm_slli_epi32(_mm_mullo_epi16(_mm_srli_epi32(a, 16), b), 16); }
SPUOP V mpys(V a, V b) { return _mm_srai_epi32(mpy(a, b), 16); }
SPUOP V mpyhh(V a, V b) { return _mm_madd_epi16(_mm_srli_epi32(a, 16), _mm_srli_epi32(b, 16)); }
SPUOP V mpyhha(V a, V b, V t) { return _mm_add_epi32(mpyhh(a, b), t); }
SPUOP V mpyhhu(V a, V b) {
    return _mm_blend_epi16(_mm_srli_epi32(_mm_mullo_epi16(a, b), 16), _mm_mulhi_epu16(a, b), 0xaa);
}
SPUOP V mpyhhau(V a, V b, V t) { return _mm_add_epi32(mpyhhu(a, b), t); }
SPUOP V clz(V a) {
    // The exponent of the truncated conversion gives the position of the top set bit (MXCSR truncates).
    V e = _mm_srli_epi32(_mm_castps_si128(_mm_cvtepi32_ps(a)), 23);
    return _mm_max_epi32(_mm_min_epi32(_mm_sub_epi32(s32(158), e), s32(32)), _mm_setzero_si128());
}
SPUOP V cntb(V a) {
    const V t = _mm_set_epi8(4, 3, 3, 2, 3, 2, 2, 1, 3, 2, 2, 1, 2, 1, 1, 0), m = s8(15);
    return _mm_add_epi8(_mm_shuffle_epi8(t, _mm_and_si128(a, m)),
                        _mm_shuffle_epi8(t, _mm_and_si128(_mm_srli_epi16(a, 4), m)));
}
SPUOP V avgb(V a, V b) { return _mm_avg_epu8(a, b); }
SPUOP V absdb(V a, V b) { return _mm_or_si128(_mm_subs_epu8(a, b), _mm_subs_epu8(b, a)); }
SPUOP V sumb(V a, V b) {
    V o = s8(1), h = s16(1);
    V sa = _mm_madd_epi16(_mm_maddubs_epi16(a, o), h), sb = _mm_madd_epi16(_mm_maddubs_epi16(b, o), h);
    return _mm_or_si128(_mm_slli_epi32(sb, 16), sa);
}
SPUOP V xsbh(V a) { return _mm_srai_epi16(_mm_slli_epi16(a, 8), 8); }
SPUOP V xshw(V a) { return _mm_srai_epi32(_mm_slli_epi32(a, 16), 16); }
SPUOP V xswd(V a) {
    return _mm_blend_epi32(a, _mm_shuffle_epi32(_mm_srai_epi32(a, 31), _MM_SHUFFLE(2, 2, 0, 0)), 0b1010);
}

// ---- logic
SPUOP V and_(V a, V b) { return _mm_and_si128(a, b); }
SPUOP V andc(V a, V b) { return _mm_andnot_si128(b, a); }
SPUOP V or_(V a, V b) { return _mm_or_si128(a, b); }
SPUOP V orc(V a, V b) { return _mm_or_si128(a, vnot(b)); }
SPUOP V xor_(V a, V b) { return _mm_xor_si128(a, b); }
SPUOP V nand(V a, V b) { return vnot(_mm_and_si128(a, b)); }
SPUOP V nor(V a, V b) { return vnot(_mm_or_si128(a, b)); }
SPUOP V eqv(V a, V b) { return vnot(_mm_xor_si128(a, b)); }
SPUOP V andi(V a, int32_t n) { return _mm_and_si128(a, s32(n)); }
SPUOP V andhi(V a, int32_t n) { return _mm_and_si128(a, s16(n)); }
SPUOP V andbi(V a, int32_t n) { return _mm_and_si128(a, s8(n)); }
SPUOP V ori(V a, int32_t n) { return _mm_or_si128(a, s32(n)); }
SPUOP V orhi(V a, int32_t n) { return _mm_or_si128(a, s16(n)); }
SPUOP V orbi(V a, int32_t n) { return _mm_or_si128(a, s8(n)); }
SPUOP V xori(V a, int32_t n) { return _mm_xor_si128(a, s32(n)); }
SPUOP V xorhi(V a, int32_t n) { return _mm_xor_si128(a, s16(n)); }
SPUOP V xorbi(V a, int32_t n) { return _mm_xor_si128(a, s8(n)); }
SPUOP V orx(V a) {
    V t = _mm_or_si128(a, _mm_shuffle_epi32(a, _MM_SHUFFLE(1, 0, 3, 2)));
    t = _mm_or_si128(t, _mm_shuffle_epi32(t, _MM_SHUFFLE(2, 3, 0, 1)));
    return _mm_blend_epi32(_mm_setzero_si128(), t, 0b1000);
}
SPUOP V selb(V a, V b, V c) { return _mm_or_si128(_mm_and_si128(c, b), _mm_andnot_si128(c, a)); }

// ---- shifts and rotates (element)
SPUOP V shl(V a, V b) { return _mm_sllv_epi32(a, _mm_and_si128(b, s32(63))); }
SPUOP V rotm(V a, V b) { return _mm_srlv_epi32(a, _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), b), s32(63))); }
SPUOP V rotma(V a, V b) { return _mm_srav_epi32(a, _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), b), s32(63))); }
SPUOP V rot(V a, V b) {
    V n = _mm_and_si128(b, s32(31));
    return _mm_or_si128(_mm_sllv_epi32(a, n), _mm_srlv_epi32(a, _mm_sub_epi32(s32(32), n)));
}
SPUOP V shli(V a, int32_t n) { n &= 63; return n > 31 ? _mm_setzero_si128() : _mm_sll_epi32(a, _mm_cvtsi32_si128(n)); }
SPUOP V rotmi(V a, int32_t n) { n = -n & 63; return n > 31 ? _mm_setzero_si128() : _mm_srl_epi32(a, _mm_cvtsi32_si128(n)); }
SPUOP V rotmai(V a, int32_t n) { n = -n & 63; return _mm_srai_epi32(a, n > 31 ? 31 : n); }
SPUOP V roti(V a, int32_t n) { n &= 31; return n ? _mm_or_si128(_mm_sll_epi32(a, _mm_cvtsi32_si128(n)), _mm_srl_epi32(a, _mm_cvtsi32_si128(32 - n))) : a; }
SPUOP V hi16() { return s32((int)0xffff0000); }
SPUOP V nlo(V n, int m) { return _mm_and_si128(n, s32(m)); }
SPUOP V nhi(V n, int m) { return _mm_and_si128(_mm_srli_epi32(n, 16), s32(m)); }
SPUOP V shlh(V a, V b) {
    return _mm_blend_epi16(_mm_sllv_epi32(a, nlo(b, 31)), _mm_sllv_epi32(_mm_and_si128(a, hi16()), nhi(b, 31)), 0xaa);
}
SPUOP V rothm(V a, V b) {
    V n = _mm_sub_epi16(_mm_setzero_si128(), b);
    return _mm_blend_epi16(_mm_srlv_epi32(_mm_and_si128(a, s32(0xffff)), nlo(n, 31)), _mm_srlv_epi32(a, nhi(n, 31)), 0xaa);
}
SPUOP V rotmah(V a, V b) {
    V n = _mm_sub_epi16(_mm_setzero_si128(), b);
    return _mm_blend_epi16(_mm_srav_epi32(xshw(a), nlo(n, 31)), _mm_srav_epi32(a, nhi(n, 31)), 0xaa);
}
SPUOP V roth(V a, V b) {
    V l = _mm_shufflehi_epi16(_mm_shufflelo_epi16(a, _MM_SHUFFLE(2, 2, 0, 0)), _MM_SHUFFLE(2, 2, 0, 0));
    V h = _mm_shufflehi_epi16(_mm_shufflelo_epi16(a, _MM_SHUFFLE(3, 3, 1, 1)), _MM_SHUFFLE(3, 3, 1, 1));
    return _mm_blend_epi16(_mm_srli_epi32(_mm_sllv_epi32(l, nlo(b, 15)), 16), _mm_sllv_epi32(h, nhi(b, 15)), 0xaa);
}
SPUOP V shlhi(V a, int32_t n) { n &= 31; return n > 15 ? _mm_setzero_si128() : _mm_sll_epi16(a, _mm_cvtsi32_si128(n)); }
SPUOP V rothmi(V a, int32_t n) { n = -n & 31; return n > 15 ? _mm_setzero_si128() : _mm_srl_epi16(a, _mm_cvtsi32_si128(n)); }
SPUOP V rotmahi(V a, int32_t n) { n = -n & 31; return _mm_srai_epi16(a, n > 15 ? 15 : n); }
SPUOP V rothi(V a, int32_t n) { n &= 15; return n ? _mm_or_si128(_mm_sll_epi16(a, _mm_cvtsi32_si128(n)), _mm_srl_epi16(a, _mm_cvtsi32_si128(16 - n))) : a; }

// ---- shifts and rotates (quadword)
alignas(64) inline constexpr uint8_t kRotTab[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                                                    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
#define Z8 128, 128, 128, 128, 128, 128, 128, 128
alignas(64) inline constexpr uint8_t kShlTab[48] = {Z8, Z8, Z8, Z8, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
alignas(64) inline constexpr uint8_t kShrTab[48] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, Z8, Z8, Z8, Z8};
#undef Z8
SPUOP V lu(const uint8_t* p) { return _mm_loadu_si128((const V*)p); }
SPUOP V rolq(V a, uint32_t n) { return _mm_shuffle_epi8(a, lu(kRotTab + (-n & 15))); }
SPUOP V shlq(V a, uint32_t n) { return _mm_shuffle_epi8(a, lu(kShlTab + 32 - (n & 31))); }
SPUOP V shrq(V a, uint32_t n) { return _mm_shuffle_epi8(a, lu(kShrTab + (n & 31))); }
SPUOP V shlb(V a, uint32_t n) {
    n &= 7;
    return _mm_or_si128(_mm_sll_epi64(a, _mm_cvtsi32_si128((int)n)),
                        _mm_srl_epi64(_mm_slli_si128(a, 8), _mm_cvtsi32_si128((int)(64 - n))));
}
SPUOP V rolb(V a, uint32_t n) {
    n &= 7;
    return _mm_or_si128(_mm_sll_epi64(a, _mm_cvtsi32_si128((int)n)),
                        _mm_srl_epi64(_mm_shuffle_epi32(a, _MM_SHUFFLE(1, 0, 3, 2)), _mm_cvtsi32_si128((int)(64 - n))));
}
SPUOP V shrb(V a, uint32_t n) {
    n &= 7;
    return _mm_or_si128(_mm_srl_epi64(a, _mm_cvtsi32_si128((int)n)),
                        _mm_sll_epi64(_mm_srli_si128(a, 8), _mm_cvtsi32_si128((int)(64 - n))));
}
SPUOP V rotqby(V a, V b) { return rolq(a, w0(b)); }
SPUOP V rotqbyi(V a, int32_t n) { return rolq(a, (uint32_t)n); }
SPUOP V rotqbybi(V a, V b) { return rolq(a, w0(b) >> 3); }
SPUOP V rotqmby(V a, V b) { return shrq(a, 0u - w0(b)); }
SPUOP V rotqmbyi(V a, int32_t n) { return shrq(a, 0u - (uint32_t)n); }
SPUOP V rotqmbybi(V a, V b) { return shrq(a, 0u - (w0(b) >> 3)); }
SPUOP V shlqby(V a, V b) { return shlq(a, w0(b)); }
SPUOP V shlqbyi(V a, int32_t n) { return shlq(a, (uint32_t)n); }
SPUOP V shlqbybi(V a, V b) { return shlq(a, w0(b) >> 3); }
SPUOP V rotqbi(V a, V b) { return rolb(a, w0(b)); }
SPUOP V rotqbii(V a, int32_t n) { return rolb(a, (uint32_t)n); }
SPUOP V rotqmbi(V a, V b) { return shrb(a, 0u - w0(b)); }
SPUOP V rotqmbii(V a, int32_t n) { return shrb(a, 0u - (uint32_t)n); }
SPUOP V shlqbi(V a, V b) { return shlb(a, w0(b)); }
SPUOP V shlqbii(V a, int32_t n) { return shlb(a, (uint32_t)n); }

// ---- shuffles and masks
// Masks for insertion: SPU bytes 10..1f with the source element's bytes at the target position.
struct InsertTables { alignas(64) uint8_t b[16][16], h[8][16], w[4][16], d[2][16]; };
constexpr InsertTables make_insert_tables() {
    InsertTables t{};
    auto fill = [](uint8_t* m, int pos, int n, int first) {
        for (int k = 0; k < 16; k++) m[15 - k] = (uint8_t)(0x10 + k);
        for (int k = 0; k < n; k++) m[15 - (pos + k)] = (uint8_t)(first + k);
    };
    for (int k = 0; k < 16; k++) fill(t.b[k], k, 1, 3);
    for (int k = 0; k < 8; k++) fill(t.h[k], k * 2, 2, 2);
    for (int k = 0; k < 4; k++) fill(t.w[k], k * 4, 4, 0);
    for (int k = 0; k < 2; k++) fill(t.d[k], k * 8, 8, 0);
    return t;
}
inline constexpr InsertTables kIns = make_insert_tables();
SPUOP V ins_b(uint32_t a) { return _mm_load_si128((const V*)kIns.b[a & 15]); }
SPUOP V ins_h(uint32_t a) { return _mm_load_si128((const V*)kIns.h[a >> 1 & 7]); }
SPUOP V ins_w(uint32_t a) { return _mm_load_si128((const V*)kIns.w[a >> 2 & 3]); }
SPUOP V ins_d(uint32_t a) { return _mm_load_si128((const V*)kIns.d[a >> 3 & 1]); }
SPUOP V cbd(V a, int32_t n) { return ins_b(w0(a) + n); }
SPUOP V chd(V a, int32_t n) { return ins_h(w0(a) + n); }
SPUOP V cwd(V a, int32_t n) { return ins_w(w0(a) + n); }
SPUOP V cdd(V a, int32_t n) { return ins_d(w0(a) + n); }
SPUOP V cbx(V a, V b) { return ins_b(w0(a) + w0(b)); }
SPUOP V chx(V a, V b) { return ins_h(w0(a) + w0(b)); }
SPUOP V cwx(V a, V b) { return ins_w(w0(a) + w0(b)); }
SPUOP V cdx(V a, V b) { return ins_d(w0(a) + w0(b)); }
// Control bytes known to have bit 7 clear.
SPUOP V shufb_plain(V a, V b, V c) {
    V x = _mm_xor_si128(c, s8(15));
    V pa = _mm_shuffle_epi8(a, _mm_and_si128(x, s8(15))), pb = _mm_shuffle_epi8(b, _mm_and_si128(x, s8(15)));
    return _mm_blendv_epi8(pa, pb, _mm_slli_epi16(c, 3));
}
SPUOP V shufb(V a, V b, V c) {
    V x = _mm_and_si128(_mm_xor_si128(c, s8(15)), s8((char)0x8f));  // bit 7 makes pshufb write zero
    V r = _mm_blendv_epi8(_mm_shuffle_epi8(a, x), _mm_shuffle_epi8(b, x), _mm_slli_epi16(c, 3));
    // 110xxxxx -> ff, 111xxxxx -> 80
    V k = _mm_set_epi8((char)0x80, (char)0xff, 0, 0, 0, 0, 0, 0, (char)0x80, (char)0xff, 0, 0, 0, 0, 0, 0);
    return _mm_or_si128(r, _mm_shuffle_epi8(k, _mm_and_si128(_mm_srli_epi16(c, 5), s8(7))));
}
SPUOP V gb(V a) { return pref((uint32_t)_mm_movemask_ps(f(_mm_slli_epi32(a, 31)))); }
SPUOP V gbh(V a) { return pref((uint32_t)_mm_movemask_epi8(_mm_packs_epi16(_mm_slli_epi16(a, 15), _mm_setzero_si128()))); }
SPUOP V gbb(V a) { return pref((uint32_t)_mm_movemask_epi8(_mm_slli_epi16(a, 7))); }
SPUOP V fsm(V a) { V m = _mm_set_epi32(8, 4, 2, 1); return _mm_cmpeq_epi32(_mm_and_si128(_mm_shuffle_epi32(a, 0xff), m), m); }
SPUOP V fsmh(V a) {
    V m = _mm_set_epi16(128, 64, 32, 16, 8, 4, 2, 1);
    return _mm_cmpeq_epi16(_mm_and_si128(_mm_shuffle_epi8(a, s16(0x0d0c)), m), m);
}
SPUOP V fsmb(V a) { return mask8(w0(a)); }

// ---- integer compares
SPUOP V ceq(V a, V b) { return _mm_cmpeq_epi32(a, b); }
SPUOP V ceqh(V a, V b) { return _mm_cmpeq_epi16(a, b); }
SPUOP V ceqb(V a, V b) { return _mm_cmpeq_epi8(a, b); }
SPUOP V cgt(V a, V b) { return _mm_cmpgt_epi32(a, b); }
SPUOP V cgth(V a, V b) { return _mm_cmpgt_epi16(a, b); }
SPUOP V cgtb(V a, V b) { return _mm_cmpgt_epi8(a, b); }
SPUOP V clgt(V a, V b) { return gtu32(a, b); }
SPUOP V clgth(V a, V b) { V s = s16(0x8000); return _mm_cmpgt_epi16(_mm_xor_si128(a, s), _mm_xor_si128(b, s)); }
SPUOP V clgtb(V a, V b) { V s = s8(0x80); return _mm_cmpgt_epi8(_mm_xor_si128(a, s), _mm_xor_si128(b, s)); }
SPUOP V ceqi(V a, int32_t n) { return ceq(a, s32(n)); }
SPUOP V ceqhi(V a, int32_t n) { return ceqh(a, s16(n)); }
SPUOP V ceqbi(V a, int32_t n) { return ceqb(a, s8(n)); }
SPUOP V cgti(V a, int32_t n) { return cgt(a, s32(n)); }
SPUOP V cgthi(V a, int32_t n) { return cgth(a, s16(n)); }
SPUOP V cgtbi(V a, int32_t n) { return cgtb(a, s8(n)); }
SPUOP V clgti(V a, int32_t n) { return clgt(a, s32(n)); }
SPUOP V clgthi(V a, int32_t n) { return clgth(a, s16(n)); }
SPUOP V clgtbi(V a, int32_t n) { return clgtb(a, s8(n)); }
SPUOP bool heq(V a, V b) { return w0(a) == w0(b); }
SPUOP bool heqi(V a, int32_t n) { return (int32_t)w0(a) == n; }
SPUOP bool hgt(V a, V b) { return (int32_t)w0(a) > (int32_t)w0(b); }
SPUOP bool hgti(V a, int32_t n) { return (int32_t)w0(a) > n; }
SPUOP bool hlgt(V a, V b) { return w0(a) > w0(b); }
SPUOP bool hlgti(V a, int32_t n) { return w0(a) > (uint32_t)n; }

// ---- single precision: extended range, truncation, denormals are zero, zero results are +0.
// The host runs with MXCSR = truncate|FTZ|DAZ, which is exact while every value has exponent < 255.
// Any operand or result outside that range shows up as a host result with magnitude >= FLT_MAX;
// those cases are recomputed in double precision, where the extended range fits.
SPUOP bool ext(V r) {
#if KZ_SPU_FAST_FLOAT
    (void)r; return false;
#else
    return _mm_movemask_ps(f(_mm_add_epi32(_mm_and_si128(r, s32(0x7fffffff)), s32(0x00800001)))) != 0;
#endif
}
SPUOP V pz(V r) { return _mm_and_si128(r, _mm_cmpgt_epi32(r, s32(INT32_MIN))); }  // -0 -> +0
__forceinline inline double ext_to_double(uint32_t x) {
    uint64_t e = x >> 23 & 255, s = (uint64_t)(x >> 31) << 63;
    uint64_t d = e ? s | (e + 896) << 52 | (uint64_t)(x & 0x7fffff) << 29 : s;
    return _mm_cvtsd_f64(_mm_castsi128_pd(_mm_cvtsi64_si128((long long)d)));
}
__forceinline inline uint32_t double_to_ext(double v) {
    uint64_t d = (uint64_t)_mm_cvtsi128_si64(_mm_castpd_si128(_mm_set_sd(v)));
    int64_t e = (int64_t)(d >> 52 & 2047) - 896;
    uint32_t s = (uint32_t)(d >> 63) << 31;
    if (e <= 0) return 0;
    if (e > 255) return s | 0x7fffffff;
    return s | (uint32_t)e << 23 | (uint32_t)(d >> 29 & 0x7fffff);
}
// a * b + c; products of 24-bit significands are exact in double, and truncating to 53 bits and then to 24
// equals truncating once.
__forceinline inline __m256d ext_to_double4(V x) {
    const __m256i e0 = _mm256_cvtepi32_epi64(_mm_cmpeq_epi32(_mm_and_si128(x, s32(0x7f800000)), _mm_setzero_si128())), w = _mm256_cvtepu32_epi64(x);
    const __m256i mag = _mm256_add_epi64(_mm256_slli_epi64(_mm256_and_si256(w, _mm256_set1_epi64x(0x7fffffff)), 29), _mm256_set1_epi64x(896ll << 52));
    return _mm256_castsi256_pd(_mm256_or_si256(_mm256_andnot_si256(e0, mag), _mm256_slli_epi64(_mm256_srli_epi64(w, 31), 63)));
}
__declspec(noinline) inline V KZ_VECTORCALL ext_fma(V a, V b, V c) {
    // A factor that is zero, or denormal and so zero to the SPU, makes the product +0 whatever the other factor is; such lanes are common, an SPU number beyond the
    // host's range times zero (depth of field). With the other factor cleared as well the host computes them exactly, and the full form below is left for the rest.
    const V z = _mm_or_si128(_mm_cmpeq_epi32(_mm_and_si128(a, s32(0x7f800000)), _mm_setzero_si128()), _mm_cmpeq_epi32(_mm_and_si128(b, s32(0x7f800000)), _mm_setzero_si128()));
    if (_mm_movemask_epi8(z)) { const V r = i(_mm_fmadd_ps(f(_mm_andnot_si128(z, a)), f(_mm_andnot_si128(z, b)), f(c))); if (!ext(r)) return pz(r); }
    const __m256i d = _mm256_castpd_si256(_mm256_add_pd(_mm256_mul_pd(ext_to_double4(a), ext_to_double4(b)), ext_to_double4(c)));
    const __m256i m = _mm256_and_si256(d, _mm256_set1_epi64x(INT64_MAX)), s = _mm256_slli_epi64(_mm256_srli_epi64(d, 63), 31);
    __m256i r = _mm256_srli_epi64(_mm256_sub_epi64(m, _mm256_set1_epi64x(896ll << 52)), 29);
    r = _mm256_blendv_epi8(r, _mm256_set1_epi64x(0x7fffffff), _mm256_cmpgt_epi64(m, _mm256_set1_epi64x((1152ll << 52) - 1)));              // above the range: the largest value
    r = _mm256_and_si256(_mm256_or_si256(r, s), _mm256_cmpgt_epi64(m, _mm256_set1_epi64x((897ll << 52) - 1)));                          // below it: +0
    return _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(r, _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7)));
}
SPUOP V fneg(V a) { return _mm_xor_si128(a, s32(INT32_MIN)); }
SPUOP V fone() { return s32(0x3f800000); }
SPUOP V fa(V a, V b) {
    V r = i(_mm_add_ps(f(a), f(b)));
    if (ext(r)) [[unlikely]] return ext_fma(a, fone(), b);
    return pz(r);
}
SPUOP V fs(V a, V b) {
    V r = i(_mm_sub_ps(f(a), f(b)));
    if (ext(r)) [[unlikely]] return ext_fma(a, fone(), fneg(b));
    return pz(r);
}
SPUOP V fm(V a, V b) {
    V r = i(_mm_mul_ps(f(a), f(b)));
    if (ext(r)) [[unlikely]] return ext_fma(a, b, _mm_setzero_si128());
    return pz(r);
}
SPUOP V fma(V a, V b, V c) {
    V r = i(_mm_fmadd_ps(f(a), f(b), f(c)));
    if (ext(r)) [[unlikely]] return ext_fma(a, b, c);
    return pz(r);
}
SPUOP V fms(V a, V b, V c) {  // a*b - c
    V r = i(_mm_fmsub_ps(f(a), f(b), f(c)));
    if (ext(r)) [[unlikely]] return ext_fma(a, b, fneg(c));
    return pz(r);
}
SPUOP V fnms(V a, V b, V c) {  // c - a*b
    V r = i(_mm_fnmadd_ps(f(a), f(b), f(c)));
    if (ext(r)) [[unlikely]] return ext_fma(fneg(a), b, c);
    return pz(r);
}
// The same without the checks, for runs of instructions that are checked together (spurecomp.py, "float runs"; floatrun.py says which numbers need a look).
// look() adds the square of a number to a sum, one host instruction. The sum only grows (the host truncates), and Inf and NaN stay in it, so once one of the numbers has had a magnitude of
// 2^K or more the sum is at least 2^2K, or not a number: beyond<K>(). The results of these forms may be -0; nz() makes that +0 (for numbers in the host's range: -0 + 0 = +0 when truncating).
SPUOP V fa_x(V a, V b) { return i(_mm_add_ps(f(a), f(b))); }
SPUOP V fs_x(V a, V b) { return i(_mm_sub_ps(f(a), f(b))); }
SPUOP V fm_x(V a, V b) { return i(_mm_mul_ps(f(a), f(b))); }
SPUOP V fma_x(V a, V b, V c) { return i(_mm_fmadd_ps(f(a), f(b), f(c))); }
SPUOP V fms_x(V a, V b, V c) { return i(_mm_fmsub_ps(f(a), f(b), f(c))); }
SPUOP V fnms_x(V a, V b, V c) { return i(_mm_fnmadd_ps(f(a), f(b), f(c))); }
SPUOP __m128 none() { return _mm_setzero_ps(); }
SPUOP __m128 look(__m128 over, V x) { return _mm_fmadd_ps(f(x), f(x), over); }
SPUOP __m128 both(__m128 a, __m128 b) { return _mm_add_ps(a, b); }
template <int K> SPUOP bool beyond(__m128 over) { static_assert(K > 0 && K < 63); return _mm_movemask_ps(_mm_cmp_ps(over, f(s32((2 * K + 127) << 23)), _CMP_NLT_UQ)) != 0; }
SPUOP V nz(V r) { return i(_mm_add_ps(f(r), _mm_setzero_ps())); }
#ifdef KZ_SPU_COUNT
SPUOP void again(const char* program, uint32_t pc) { spu_run_again(program, pc); }
#endif
// Only used by code generated with --poison.
SPUOP V poison() { V v = _mm_set1_epi32((int)0xDEADBEE5); hide(v); return v; }
SPUOP void same(const SpuContext& c, V a, V b, uint32_t pc, const char* what) { if (_mm_movemask_epi8(_mm_cmpeq_epi32(a, b)) != 0xffff) [[unlikely]] spu_fatal(c, pc, what); }
#ifdef KZ_SPU_VERIFY
SPUOP void verify(V fast, V exact, uint32_t pc) { if (_mm_movemask_epi8(_mm_cmpeq_epi32(fast, exact)) != 0xffff) [[unlikely]] spu_verify_failed(fast, exact, pc); }
#endif
SPUOP V mag(V a) { return _mm_and_si128(a, s32(0x7fffffff)); }
SPUOP V order(V a) {  // monotonic integer image of an extended-range float, denormals and zeros -> 0
    V m = mag(a);
    return _mm_sign_epi32(_mm_and_si128(m, _mm_cmpgt_epi32(m, s32(0x7fffff))), a);
}
SPUOP V fcgt(V a, V b) { return _mm_cmpgt_epi32(order(a), order(b)); }
SPUOP V fcmgt(V a, V b) { return _mm_cmpgt_epi32(mag(a), _mm_max_epi32(mag(b), s32(0x7fffff))); }
// Equal as host floats (handles zeros and denormals) or bit-identical (handles exponent 255).
SPUOP V fceq(V a, V b) { return _mm_or_si128(i(_mm_cmpeq_ps(f(a), f(b))), _mm_cmpeq_epi32(a, b)); }
SPUOP V fcmeq(V a, V b) { return fceq(mag(a), mag(b)); }
// For numbers known to be in the host's range. The host takes denormals as zero here too.
SPUOP V fcgt_x(V a, V b) { return i(_mm_cmp_ps(f(a), f(b), _CMP_GT_OQ)); }
SPUOP V fcmgt_x(V a, V b) { return i(_mm_cmp_ps(f(mag(a)), f(mag(b)), _CMP_GT_OQ)); }
SPUOP V fceq_x(V a, V b) { return i(_mm_cmp_ps(f(a), f(b), _CMP_EQ_OQ)); }
SPUOP V fcmeq_x(V a, V b) { return fceq_x(mag(a), mag(b)); }

template <int n> SPUOP __m128 pow2() { static_assert(n >= -126 && n <= 127); return f(s32((n + 127) << 23)); }
// The float is multiplied by 2^S before conversion.
template <int S> SPUOP V cflts(V a) {
    __m128 y = S ? _mm_mul_ps(f(a), pow2<S>()) : f(a);
    return _mm_xor_si128(_mm_cvttps_epi32(y), _mm_cmpgt_epi32(i(y), s32(0x4effffff)));  // >= 2^31, also exponent 255
}
template <int S> SPUOP V cfltu(V a) {
    V y = S ? i(_mm_mul_ps(f(a), pow2<S>())) : a;
    y = _mm_andnot_si128(_mm_srai_epi32(y, 31), y);                 // negative -> 0
    V big = _mm_cmpgt_epi32(y, s32(0x4effffff)), huge = _mm_cmpgt_epi32(y, s32(0x4f7fffff));
    V r = _mm_cvttps_epi32(_mm_sub_ps(f(y), f(_mm_and_si128(big, s32(0x4f000000)))));
    return _mm_or_si128(_mm_xor_si128(r, _mm_slli_epi32(big, 31)), huge);
}
// The integer is divided by 2^S after conversion.
template <int S> SPUOP V scale_down(__m128 x) {
    if constexpr (S == 0) return i(x);
    else if constexpr (S <= 64) return i(_mm_mul_ps(x, pow2<-S>()));
    else return pz(i(_mm_mul_ps(_mm_mul_ps(x, pow2<-64>()), pow2<64 - S>())));
}
template <int S> SPUOP V csflt(V a) { return scale_down<S>(_mm_cvtepi32_ps(a)); }
template <int S> SPUOP V cuflt(V a) {
    __m128 h = _mm_cvtepi32_ps(_mm_srli_epi32(a, 16)), l = _mm_cvtepi32_ps(_mm_and_si128(a, s32(0xffff)));
    return scale_down<S>(_mm_fmadd_ps(h, _mm_set1_ps(65536.0f), l));
}

// Reciprocal estimates: base and step of a piecewise linear fit, in the ISA's encoding for fi.
// The table contents are ours (the ISA leaves them implementation defined), accurate to 2^-12.
SPUOP V est_lookup(const uint32_t* t, V idx) { // four loads: the gather instruction is slower on everything, and much slower on Intel's 6th to 11th generation since 2023 (microcode against Downfall)
    const uint64_t lo = (uint64_t)_mm_cvtsi128_si64(idx), hi = (uint64_t)_mm_extract_epi64(idx, 1);
    return _mm_insert_epi32(_mm_insert_epi32(_mm_insert_epi32(_mm_cvtsi32_si128((int)t[(uint32_t)lo]), (int)t[lo >> 32], 1), (int)t[(uint32_t)hi], 2), (int)t[hi >> 32], 3);
}
SPUOP V est_finish(V a, V e, V m) {
    V zero = _mm_cmpgt_epi32(s32(0x00800000), mag(a));
    V r = _mm_or_si128(_mm_slli_epi32(e, 23), m);
    r = _mm_and_si128(r, _mm_cmpgt_epi32(e, _mm_setzero_si128()));   // 1/x underflows to zero
    return _mm_blendv_epi8(r, s32(0x7fffffff), zero);
}
SPUOP V frest(V a) {
    V e = _mm_sub_epi32(s32(253), _mm_and_si128(_mm_srli_epi32(a, 23), s32(255)));
    V r = est_finish(a, e, est_lookup(kSpuRecip, _mm_and_si128(_mm_srli_epi32(a, 18), s32(31))));
    return _mm_or_si128(r, _mm_and_si128(a, s32(INT32_MIN)));
}
SPUOP V frsqest(V a) {
    // x = m*2^(E-127). Index is the exponent's low bit and the top 5 fraction bits.
    V e = _mm_sub_epi32(s32(190), _mm_srli_epi32(_mm_add_epi32(_mm_srli_epi32(mag(a), 23), s32(1)), 1));
    return est_finish(a, e, est_lookup(kSpuRsqrt, _mm_and_si128(_mm_srli_epi32(a, 18), s32(63))));
}
SPUOP V fi(V a, V b) {
    // (1.Base - 0.000Step * 0.Y) * 2^(E-127), evaluated with E = 127 and rescaled.
    __m128 base = f(_mm_or_si128(_mm_and_si128(b, s32(0x007ffc00)), fone()));
    __m128 step = _mm_cvtepi32_ps(_mm_and_si128(b, s32(0x3ff))), y = _mm_cvtepi32_ps(_mm_and_si128(a, s32(0x7ffff)));
    V r = i(_mm_fnmadd_ps(_mm_mul_ps(step, pow2<-32>()), y, base));  // product exact, fused
    V e = _mm_and_si128(_mm_srli_epi32(b, 23), s32(255));
    r = _mm_add_epi32(r, _mm_slli_epi32(_mm_sub_epi32(e, s32(127)), 23));
    // Result exponent 0 (or a zero input exponent) is zero.
    V bad = _mm_or_si128(_mm_cmpeq_epi32(e, _mm_setzero_si128()), _mm_cmpgt_epi32(s32(0x00800000), mag(r)));
    return _mm_andnot_si128(bad, _mm_or_si128(r, _mm_and_si128(b, s32(INT32_MIN))));
}

// The usual pairs fi(a, frest(a)) and fi(a, frsqest(a)), which spurecomp.py recognises. The console's result is good to about 12 bits, and which 12 is
// not known; a division is faster than imitating the steps with our own table, and the same on every processor. The results for zero (and denormals) and
// for values whose result is too small are those of the two steps.
__declspec(noinline) inline V KZ_VECTORCALL rsqrt_steps(V a) { return fi(a, frsqest(a)); }
SPUOP V recip(V a) {
    V m = mag(a), zero = _mm_cmpgt_epi32(s32(0x00800000), m), huge = _mm_cmpgt_epi32(m, s32(0x7e7fffff)), sign = _mm_and_si128(a, s32(INT32_MIN));
    V r = i(_mm_div_ps(_mm_set1_ps(1.0f), f(_mm_blendv_epi8(a, fone(), zero))));
    return _mm_blendv_epi8(_mm_andnot_si128(huge, r), _mm_or_si128(sign, s32(0x7ffffc00)), zero);
}
SPUOP V rsqrt(V a) { // of the magnitude
    V m = mag(a), zero = _mm_cmpgt_epi32(s32(0x00800000), m);
    if (_mm_movemask_ps(f(_mm_cmpgt_epi32(m, s32(0x7f7fffff))))) [[unlikely]] return rsqrt_steps(a);
    V r = i(_mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(f(_mm_blendv_epi8(m, fone(), zero)))));
    return _mm_blendv_epi8(r, s32(0x7ffffc00), zero);
}

// ---- double precision: IEEE, denormal operands are zero, NaN results are the default QNaN.
// Rounding differs from single precision, so MXCSR is switched around each operation inside one asm
// statement, which keeps the compiler from moving other float code across the switch.
SPUOP V dp_nan(__m128d r, V qnan) { return _mm_castpd_si128(_mm_blendv_pd(r, _mm_castsi128_pd(qnan), _mm_cmpunord_pd(r, r))); }
SPUOP V qnan64() { return _mm_set1_epi64x(0x7ff8000000000000ll); }
#if defined(__APPLE__) && defined(__aarch64__)
#include "arm_spu_dp.h"
#else
#define KZ_DP(insn, ...) \
    const uint32_t sp = kSpuMxcsr; \
    __asm__ volatile("vldmxcsr %[dp]\n\t" insn "\n\tvldmxcsr %[sp]" __VA_ARGS__, [dp] "m"(c.dp_csr), [sp] "m"(sp))
#define KZ_DP2(name, insn) SPUOP V name(const SpuContext& c, V a, V b) { __m128d r; \
    KZ_DP(insn " %[b], %[a], %[r]", : [r] "=&x"(r) : [a] "x"(a), [b] "x"(b)); return dp_nan(r, qnan64()); }
KZ_DP2(dfa, "vaddpd")
KZ_DP2(dfs, "vsubpd")
KZ_DP2(dfm, "vmulpd")
#undef KZ_DP2
SPUOP __m128d dp_fma(const SpuContext& c, V a, V b, V t) { __m128d r = _mm_castsi128_pd(t);
    KZ_DP("vfmadd231pd %[b], %[a], %[r]", : [r] "+&x"(r) : [a] "x"(a), [b] "x"(b)); return r; }
SPUOP __m128d dp_fms(const SpuContext& c, V a, V b, V t) { __m128d r = _mm_castsi128_pd(t);
    KZ_DP("vfmsub231pd %[b], %[a], %[r]", : [r] "+&x"(r) : [a] "x"(a), [b] "x"(b)); return r; }
#endif
SPUOP V dfma(const SpuContext& c, V a, V b, V t) { return dp_nan(dp_fma(c, a, b, t), qnan64()); }
SPUOP V dfms(const SpuContext& c, V a, V b, V t) { return dp_nan(dp_fms(c, a, b, t), qnan64()); }
SPUOP __m128d dneg(__m128d r) { return _mm_xor_pd(r, _mm_castsi128_pd(_mm_set1_epi64x(INT64_MIN))); }
SPUOP V dfnma(const SpuContext& c, V a, V b, V t) { return dp_nan(dneg(dp_fma(c, a, b, t)), qnan64()); }
SPUOP V dfnms(const SpuContext& c, V a, V b, V t) { return dp_nan(dneg(dp_fms(c, a, b, t)), qnan64()); }
#if !(defined(__APPLE__) && defined(__aarch64__))
SPUOP V fesd(const SpuContext& c, V a) { __m128d r; V x = _mm_shuffle_epi32(a, _MM_SHUFFLE(0, 0, 3, 1));
    KZ_DP("vcvtps2pd %[x], %[r]", : [r] "=&x"(r) : [x] "x"(x)); return dp_nan(r, qnan64()); }
SPUOP V frds(const SpuContext& c, V a) { __m128 r;
    KZ_DP("vcvtpd2ps %[a], %[r]", : [r] "=&x"(r) : [a] "x"(a));
    r = _mm_blendv_ps(r, f(s32(0x7fc00000)), _mm_cmpunord_ps(r, r));
    return _mm_slli_epi64(_mm_cvtepu32_epi64(i(r)), 32); }
#undef KZ_DP
#endif
SPUOP V dabs(V a) { return _mm_and_si128(a, _mm_set1_epi64x(INT64_MAX)); }
SPUOP V dfcgt(V a, V b) { return _mm_castpd_si128(_mm_cmpgt_pd(_mm_castsi128_pd(a), _mm_castsi128_pd(b))); }
SPUOP V dfceq(V a, V b) { return _mm_castpd_si128(_mm_cmpeq_pd(_mm_castsi128_pd(a), _mm_castsi128_pd(b))); }
SPUOP V dfcmgt(V a, V b) { return dfcgt(dabs(a), dabs(b)); }
SPUOP V dfcmeq(V a, V b) { return dfceq(dabs(a), dabs(b)); }
// Status flags are not modelled; only the rounding control bits (word 0 bits 20..23) read back.
SPUOP V fscrrd(const SpuContext& c) { return c.fpscr; }
SPUOP void fscrwr(SpuContext& c, V a) {
    c.fpscr = _mm_and_si128(a, _mm_set_epi32(0xf00, 0, 0, 0));
    static const uint32_t rc[4] = {0, 0x6000, 0x4000, 0x2000};  // nearest, zero, +inf, -inf
    uint32_t w = w0(a);
    if ((w >> 10 & 3) != (w >> 8 & 3)) spu_fatal(c, 0, "fscrwr with different rounding modes per slice");
    c.dp_csr = kSpuDpMxcsr | rc[w >> 10 & 3];
}

// ---- channels
SPUOP V rdch(SpuContext& c, uint32_t ch) {
    if (ch == 24 && c.mem && c.tag_requested && !c.busy) { c.tag_requested = 0; return pref(c.tag_mask); } // transfers are done when the command returns
    return pref(spu_rdch(c, ch));
}
SPUOP V rchcnt(SpuContext& c, uint32_t ch) { return pref(spu_rchcnt(c, ch)); }
SPUOP void wrch(SpuContext& c, uint32_t ch, V v) {
    uint32_t x = w0(v);
    switch (ch) {
    case 16: c.mfc.lsa = x; break;
    case 17: c.mfc.eah = x; break;
    case 18: c.mfc.eal = x; break;
    case 19: c.mfc.size = x; break;
    case 20: c.mfc.tag = x; break;
    case 21: spu_transfer(c, x); break;
    case 22: if (c.mem) c.tag_mask = x; else spu_wrch(c, ch, x); break;
    case 23: if (c.mem && x <= 2) { c.tag_update = x; c.tag_requested = 1; } else spu_wrch(c, ch, x); break;
    default: spu_wrch(c, ch, x);
    }
}
}  // namespace kz::spu
#undef KZ_VECTORCALL
