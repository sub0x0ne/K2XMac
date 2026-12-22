#include "gcm.h"
#include "address_wait.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <unistd.h>
#include <cstdlib>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>

u8* g_mem;
namespace {
constexpr u64 limit = 1ull << 32;
constexpr u32 lo = 0x30000000, hi = 0xc0000000;
struct Section { int fd; u32 size; };
std::mutex lock;
std::map<u32, u32> views;

void reset(u32 a, u32 n) {
    if (mmap(g_mem + a, n, PROT_NONE, MAP_FIXED | MAP_ANON | MAP_PRIVATE, -1, 0) == MAP_FAILED)
        kz_fatal(nullptr, "cannot restore guest guard at %08X", a);
}
bool ordinary(u32 a, u32 n) {
    const u64 end = u64(a) + n;
    return n && end <= limit && (end <= lo || a >= hi);
}
}

void mem_init() {
    if (g_mem) return;
    auto p = mmap(nullptr, limit + 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) kz_fatal(nullptr, "cannot reserve guest address space");
    g_mem = static_cast<u8*>(p);
    kz::res_yield = [] { std::this_thread::yield(); };
    kz::res_wake = [](kz::ResWord& w) { kz::darwin::wake(&w); };
}
bool mem_readable(u32 addr) {
    const auto target = reinterpret_cast<mach_vm_address_t>(g_mem + addr);
    mach_vm_address_t start = target;
    mach_vm_size_t size;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    const auto result = mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64,
        reinterpret_cast<vm_region_info_t>(&info), &count, &object);
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    return result == KERN_SUCCESS && start <= target && (info.protection & VM_PROT_READ);
}
void mem_commit(u32 a, u32 n) {
    const auto start = a & ~(u32(getpagesize()) - 1);
    if (!ordinary(a, n) || mprotect(g_mem + start, u64(a) + n - start, PROT_READ | PROT_WRITE))
        kz_fatal(nullptr, "cannot commit guest memory at %08X", a);
}
void mem_decommit(u32 a, u32 n) {
    if (!ordinary(a, n) || ((a | n) & (getpagesize() - 1)))
        kz_fatal(nullptr, "invalid guest decommit at %08X", a);
    reset(a, n);
}
void* section_create(u32 n) {
    if (!n) return nullptr;
    char name[32];
    snprintf(name, sizeof name, "/kz-%08x%08x", arc4random(), arc4random());
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return nullptr;
    if (shm_unlink(name) || ftruncate(fd, n)) { close(fd); return nullptr; }
    return new Section{fd, n};
}
void section_close(void* handle) {
    auto* s = static_cast<Section*>(handle);
    if (s) { close(s->fd); delete s; }
}
bool section_map(void* handle, u32 a, u32 n, bool readonly) {
    auto* s = static_cast<Section*>(handle);
    if (!s || !n || n > s->size || ((a | n) & 0xffff) || a < lo || u64(a) + n > hi) return false;
    std::lock_guard guard(lock);
    auto next = views.lower_bound(a);
    if (next != views.end() && a + n > next->first) return false;
    if (next != views.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second > a) return false;
    }
    int prot = readonly ? PROT_READ : PROT_READ | PROT_WRITE;
    if (mmap(g_mem + a, n, prot, MAP_SHARED | MAP_FIXED, s->fd, 0) == MAP_FAILED) return false;
    views.emplace(a, n);
    return true;
}
void section_unmap(u32 a, u32 n) {
    std::lock_guard guard(lock);
    auto it = views.find(a);
    if (it == views.end() || it->second != n) kz_fatal(nullptr, "invalid view at %08X", a);
    reset(a, n);
    views.erase(it);
    rsx_discard(a, n);
}
