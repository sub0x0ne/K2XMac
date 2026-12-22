#include "runtime.h"
#include <cstdlib>
#include <thread>
#include <vector>

static unsigned discards;
void rsx_discard(u32, u32) { ++discards; }
[[noreturn]] void kz_fatal(PPUContext*, const char*, ...) { std::abort(); }

int main() {
    mem_init();
    u32 total, free;
    mem_info(total, free);
    if (!total || total != free) return 1;
    u32 a = mem_alloc(1, 0x10000);
    if (!a || !mem_readable(a) || ld64(g_mem + a)) return 2;
    PPUContext first{}, second{};
    lwarx(first, g_mem, a);
    for (u32 n : {1u, 0u}) {
        lwarx(second, g_mem, a);
        stwcx(second, g_mem, a, n);
        if (!second.cr[2]) return 3;
    }
    stwcx(first, g_mem, a, 42);
    if (first.cr[2]) return 4; // stale even after A -> B -> A
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) threads.emplace_back([a] {
        PPUContext c{};
        for (int j = 0; j < 5000; ++j) {
            do { auto n = ldarx(c, g_mem, a); stdcx(c, g_mem, a, n + 1); } while (!c.cr[2]);
        }
    });
    for (auto& thread : threads) thread.join();
    if (ld64(g_mem + a) != 20000) return 5;
    if (!mem_free(a) || mem_readable(a) || mem_free(a) || mem_alloc(1, 0) != a || ld64(g_mem + a)) return 6;
    constexpr u32 x = 0x30000000, y = x + 0x10000, size = 0x10000;
    void* section = section_create(size);
    if (!section || !section_map(section, x, size, false) || !section_map(section, y, size, true)) return 7;
    if (section_map(section, x, size, false) || section_map(section, 0, size, false) ||
        section_map(section, y + size, 2 * size, false)) return 8;
    section_close(section);
    st32(g_mem + x, 0x12345678);
    if (ld32(g_mem + y) != 0x12345678) return 9;
    section_unmap(x, size);
    if (ld32(g_mem + y) != 0x12345678) return 10;
    section_unmap(y, size);
    if (!mem_free(a) || discards != 4) return 11;
    mem_info(total, free);
    if (total != free) return 12;
}
