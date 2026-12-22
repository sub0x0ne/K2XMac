#include <kz/spu_ops.h>
#include <bit>

int main() {
    using namespace kz::spu;
    kz::SpuContext c{};
    c.dp_csr = kz::kSpuDpMxcsr | 0x4000; // round up
    const auto old = _mm_getcsr();
    _mm_setcsr(kz::kSpuMxcsr);
    V one = _mm_castpd_si128(_mm_set1_pd(1.0));
    hide(one);
    const V half = _mm_castpd_si128(_mm_set1_pd(0.5));
    const V eps = _mm_castpd_si128(_mm_set1_pd(0x1p-53));
    auto low = [](V v) { return uint64_t(_mm_cvtsi128_si64(v)); };
    if (low(dfa(c, one, eps)) != 0x3ff0000000000001ULL) return 7;
    if (low(dfs(c, one, half)) != low(half)) return 8;
    if (low(dfma(c, one, one, eps)) != 0x3ff0000000000001ULL) return 9;
    if (low(dfms(c, one, one, half)) != low(half)) return 10;
    if (low(fesd(c, frds(c, half))) != low(half)) return 11;
    V min_normal = _mm_set1_epi64x(0x0010000000000000LL);
    if (low(dfm(c, min_normal, half)) != 0x0008000000000000LL) return 12;
    if (low(dfa(c, _mm_set1_epi64x(1), _mm_setzero_si128())) != 0) return 13;
    if (_mm_getcsr() != kz::kSpuMxcsr) return 14;
    _mm_setcsr(old);
    constexpr uint32_t x = 0x81234567u;
    constexpr uint16_t h = x >> 16;
    const V v = K(x, 0, 0, 0);
    for (int n = 0; n < 64; ++n) {
        if (kz::spu_word0(roti(v, n)) != std::rotl(x, n)) return 1;
        if (kz::spu_word0(shli(v, n)) != (n < 32 ? x << n : 0)) return 2;
        if (kz::spu_word0(rotmi(v, -n)) != (n < 32 ? x >> n : 0)) return 3;
        if (kz::spu_word0(rothi(v, n)) >> 16 != std::rotl(h, n)) return 4;
        const int m = n & 31;
        if (kz::spu_word0(shlhi(v, n)) >> 16 != (m < 16 ? uint16_t(h << m) : 0)) return 5;
        if (kz::spu_word0(rothmi(v, -n)) >> 16 != (m < 16 ? h >> m : 0)) return 6;
    }
}
