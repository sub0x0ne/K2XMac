#include "runtime.h"
#include <cstdlib>
#include <thread>

void rsx_discard(u32, u32) {}
[[noreturn]] void kz_fatal(PPUContext*, const char*, ...) { std::abort(); }
[[noreturn]] void kz_bad_call(PPUContext&, u32, u32) { std::abort(); }
static thread_local int phase;
constexpr u32 main_id = 0x10000, worker_id = 0x10200;
static PPU_FUNC(restore) { ctx.lr = 0x20000; }
static PPU_FUNC(worker) {
    if (ctx.r[3] != worker_id) std::abort();
    if (phase == 2) {
        phase = 3;
        kz_context_switch(ctx, base, main_id, restore);
        std::abort();
    }
    volatile int local = 42;
    _MM_SET_ROUNDING_MODE(_MM_ROUND_DOWN);
    kz_context_saved(ctx, worker_id);
    phase = 1;
    if (kz_context_switch(ctx, base, main_id, restore) != worker_id || local != 42 ||
        _MM_GET_ROUNDING_MODE() != _MM_ROUND_DOWN) std::abort();
    phase = 2;
    kz_context_switch(ctx, base, main_id, restore);
    std::abort();
}
static void exercise() {
    PPUContext ctx{};
    _MM_SET_ROUNDING_MODE(_MM_ROUND_UP);
    for (int step = 1; step <= 3; ++step) {
        kz_context_saved(ctx, main_id);
        if (kz_context_switch(ctx, g_mem, worker_id, restore) != main_id || phase != step ||
            _MM_GET_ROUNDING_MODE() != _MM_ROUND_UP) std::abort();
    }
}
int main() {
    mem_init();
    mem_commit(main_id, 0x10000);
    kz_game.text_begin = 0x20000;
    kz_game.text_end = 0x20004;
    PPUFunc* table[] = {worker};
    kz_func_table = table;
    std::thread a(exercise), b(exercise);
    a.join(); b.join();
}
