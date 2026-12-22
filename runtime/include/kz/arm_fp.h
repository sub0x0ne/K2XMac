// MXCSR control bits used by the translated code, not x86 exception flags.
#pragma once
#include <stdint.h>
// SIMDe 0.8.2 lowers fmsub to two operations on NEON. Negate the
// addend before the fused operation so the product is never rounded alone.
#undef _mm_fmsub_ps
#define _mm_fmsub_ps(a, b, c) vfmaq_f32(vnegq_f32(c), (a), (b))
namespace kz::arm {
constexpr uint64_t rounding = 3ull << 22, flush = 1ull << 24;
inline uint64_t fpcr() {
    uint64_t v;
    asm volatile("mrs %0, fpcr" : "=r"(v));
    return v;
}
// x86 orders directed modes down/up, AArch64 orders them up/down.
constexpr uint32_t swap_modes(uint32_t x) { return ((x & 1) << 1) | ((x & 2) >> 1); }
inline uint64_t control(uint64_t old, uint32_t csr) {
    return (old & ~(rounding | flush)) | (uint64_t(swap_modes(csr >> 13)) << 22)
        | ((csr & 0x8000) ? flush : 0);
}
inline uint32_t get() {
    const auto v = fpcr();
    return 0x1f80 | (swap_modes(v >> 22) << 13) | ((v & flush) ? 0x8040 : 0);
}
inline void set(uint32_t csr) {
    asm volatile("msr fpcr, %0" :: "r"(control(fpcr(), csr)) : "memory");
}
} // namespace kz::arm

#undef _mm_getcsr
#undef _mm_setcsr
#undef _MM_GET_ROUNDING_MODE
#undef _MM_SET_ROUNDING_MODE
#define _mm_getcsr() ::kz::arm::get()
#define _mm_setcsr(v) ::kz::arm::set(v)
#define _MM_GET_ROUNDING_MODE() (_mm_getcsr() & 0x6000u)
#define _MM_SET_ROUNDING_MODE(v) _mm_setcsr((_mm_getcsr() & ~0x6000u) | (v))
