// Included inside kz::spu. AArch64 FZ flushes both inputs and outputs.
// SPU doubles require only input flush, so clear subnormal mantissas by hand.
SPUOP V dp_input(V v) {
    V exponent = _mm_and_si128(v, _mm_set1_epi64x(0x7ff0000000000000LL));
    V tiny = _mm_cmpeq_epi64(exponent, _mm_setzero_si128());
    return _mm_andnot_si128(_mm_and_si128(tiny, _mm_set1_epi64x(INT64_MAX)), v);
}
// Keep both FPCR writes and the arithmetic indivisible to the compiler.
#define KZ_ARM_DP(op, ...) do { \
    const auto saved = arm::fpcr(); \
    const auto mode = arm::control(saved, c.dp_csr); \
    asm volatile("msr fpcr, %[mode]\n\t" op "\n\tmsr fpcr, %[saved]" \
        : [out] "+w"(out) : [mode] "r"(mode), [saved] "r"(saved), __VA_ARGS__); \
} while (false)
#define KZ_ARM_BINARY(name, op) \
SPUOP V name(const SpuContext& c, V a, V b) { \
    V out = dp_input(a); \
    KZ_ARM_DP(op " %[out].2d, %[out].2d, %[b].2d", [b] "w"(dp_input(b))); \
    return dp_nan(_mm_castsi128_pd(out), qnan64()); \
}
KZ_ARM_BINARY(dfa, "fadd")
KZ_ARM_BINARY(dfs, "fsub")
KZ_ARM_BINARY(dfm, "fmul")
#undef KZ_ARM_BINARY
SPUOP __m128d dp_fma(const SpuContext& c, V a, V b, V t) {
    V out = dp_input(t);
    KZ_ARM_DP("fmla %[out].2d, %[a].2d, %[b].2d", [a] "w"(dp_input(a)), [b] "w"(dp_input(b)));
    return _mm_castsi128_pd(out);
}
SPUOP __m128d dp_fms(const SpuContext& c, V a, V b, V t) {
    return dp_fma(c, a, b, _mm_xor_si128(t, _mm_set1_epi64x(INT64_MIN)));
}
SPUOP V fesd(const SpuContext& c, V a) {
    V x = _mm_shuffle_epi32(a, _MM_SHUFFLE(0, 0, 3, 1));
    V tiny = _mm_cmpeq_epi32(_mm_and_si128(x, s32(0x7f800000)), _mm_setzero_si128());
    x = _mm_andnot_si128(_mm_and_si128(tiny, s32(INT32_MAX)), x);
    V out = _mm_setzero_si128();
    KZ_ARM_DP("fcvtl %[out].2d, %[x].2s", [x] "w"(x));
    return dp_nan(_mm_castsi128_pd(out), qnan64());
}
SPUOP V frds(const SpuContext& c, V a) {
    V out = _mm_setzero_si128();
    KZ_ARM_DP("fcvtn %[out].2s, %[x].2d", [x] "w"(dp_input(a)));
    __m128 r = f(out);
    r = _mm_blendv_ps(r, f(s32(0x7fc00000)), _mm_cmpunord_ps(r, r));
    return _mm_slli_epi64(_mm_cvtepu32_epi64(i(r)), 32);
}
#undef KZ_ARM_DP
