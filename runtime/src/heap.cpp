#include "gcm.h"
#include <map>
#include <mutex>

// User memory: 256 MB, up to the mapped region at MAP_LO. The console has 213 MB; the engine takes what is free minus 106 MB as its heap
// (sub_00060C40), and update 1.29's menus with the port's additions (a 14 KB longer main menu) no longer fit the 107 MB the console's
// budget gives it ("Out of memory!"). With 256 MB it gets 150 MB; nothing else changes.
static constexpr u32 HEAP_LO = 0x20000000, HEAP_HI = 0x30000000;
static std::mutex mem_lock;
static std::map<u32, u32> mem_blocks;
static u32 mem_used;

u32 mem_alloc(u32 n, u32 align) {
    std::lock_guard g(mem_lock);
    n = (n + 0xFFFF) & ~0xFFFFu; if (align < 0x10000) align = 0x10000;
    if (!n) return 0;
    u64 at = HEAP_LO;
    for (auto& [a, s] : mem_blocks) { at = (at + align - 1) & ~(u64)(align - 1); if (at + n <= a) break; at = (u64)a + s; }
    at = (at + align - 1) & ~(u64)(align - 1);
    if (at + n > HEAP_HI) return 0;
    mem_blocks[(u32)at] = n; mem_used += n; mem_commit((u32)at, n);
    return (u32)at;
}
bool mem_free(u32 a) {
    std::lock_guard g(mem_lock);
    auto it = mem_blocks.find(a); if (it == mem_blocks.end()) return false;
    mem_decommit(a, it->second); rsx_discard(a, it->second);
    mem_used -= it->second; mem_blocks.erase(it); return true;
}
void mem_info(u32& total, u32& avail) { std::lock_guard g(mem_lock); total = HEAP_HI - HEAP_LO; avail = total - mem_used; }

bool mem_charge(s64 n) {
    std::lock_guard g(mem_lock); s64 u = (s64)mem_used + n;
    if (u < 0 || u > HEAP_HI - HEAP_LO) return false; mem_used = (u32)u; return true;
}
