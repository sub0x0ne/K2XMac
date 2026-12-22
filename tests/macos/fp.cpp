#include <kz/ppu_ops.h>
#include <kz/spu_context.h>
#include <cfenv>
#include <thread>

int main() {
    // The exact product is 1 - 2^-54; rounding before subtraction loses the residual.
    volatile double delta = 0x1p-27;
    if (fma_(1.0 + delta, 1.0 - delta, -1.0) != -0x1p-54) return 7;
    PPUContext ctx{};
    constexpr int modes[] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
    constexpr int results[] = {2, 1, 2, 1};
    constexpr unsigned rounding[] = {_MM_ROUND_NEAREST, _MM_ROUND_TOWARD_ZERO, _MM_ROUND_UP, _MM_ROUND_DOWN};
    volatile double input = 1.75;
    for (unsigned i = 0; i < 4; ++i) {
        fpscr_set(ctx, i, 3);
        if (fegetround() != modes[i] || fctid(input) != results[i]) return 1;
        if (_MM_GET_ROUNDING_MODE() != rounding[i]) return 2;
    }
    const auto saved = _mm_getcsr();
    _mm_setcsr(kz::kSpuMxcsr);
    if (fegetround() != FE_TOWARDZERO) return 3;
    volatile float tiny = 0x1p-126f;
    if (tiny * 0.5f != 0) return 4;
    std::thread worker([] { _mm_setcsr(0x1f80); });
    worker.join();
    if (fegetround() != FE_TOWARDZERO) return 5;
    _mm_setcsr(saved);
    if (fegetround() != FE_DOWNWARD || tiny * 0.5f == 0) return 6;
}
