#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <csignal>
#include <cstring>
#include <ctime>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/ucontext.h>
#endif
#endif
#include "watch.h"
#include "../runtime.h"
#include <algorithm>
#include <condition_variable>
#include <functional>
#include <mutex>

namespace rsx {
std::atomic<u32> watch_epoch{ 1 }, watch_waiting{ 0 }; std::atomic<u64> stat_write_faults{ 0 }, stat_read_faults{ 0 };
enum : u8 { FREE, ARMED, GPU };                                        // no protection, write-protected, no access
static constexpr u32 PAGES = 1u << (32 - WATCH_PAGE_SHIFT), HOT = 6, GROUP = 65536u >> WATCH_PAGE_SHIFT; // a write fault opens its whole 64 KB group
static std::atomic<u8> state[PAGES]; static u8 heat[PAGES]; static std::atomic<u32> gen[PAGES];
static u32 wanted[64]; static void (*flush)(u32); static bool (*holds_texel)(u32); static u32 opened[8], opened_n;
static bool shared(u32 p) { return p >= (0x30000000u >> WATCH_PAGE_SHIFT) && p < (0xC0000000u >> WATCH_PAGE_SHIFT); }
// Applies f(first, count) to each run of pages for which want(page) holds.
template <class W, class F> static void runs(u32 a, u32 e, W want, F f) { for (u32 p = a; p < e;) { if (!want(p)) { p++; continue; } u32 q = p; while (q < e && want(q)) q++; f(p, q - p); p = q; } }
static void bump(u32 p) { gen[p].fetch_add(1, std::memory_order_relaxed); watch_epoch.fetch_add(1, std::memory_order_release); }
static void span(u32 ea, u32 size, u32& a, u32& e) { a = ea >> WATCH_PAGE_SHIFT; e = (u32)(((u64)ea + size + WATCH_PAGE_MASK) >> WATCH_PAGE_SHIFT); }

#ifdef _WIN32
static SRWLOCK lock = SRWLOCK_INIT; static CONDITION_VARIABLE served = CONDITION_VARIABLE_INIT; static DWORD queue_thread;
struct Guard { Guard() { AcquireSRWLockExclusive(&lock); } ~Guard() { ReleaseSRWLockExclusive(&lock); } };
static void wake_waiters() { WakeAllConditionVariable(&served); }
static void protect(u32 p, u32 n, DWORD how) {
    DWORD old; if (VirtualProtect(g_mem + ((u64)p << WATCH_PAGE_SHIFT), (u64)n << WATCH_PAGE_SHIFT, how, &old)) return;
    for (u64 a = (u64)p << WATCH_PAGE_SHIFT, end = a + ((u64)n << WATCH_PAGE_SHIFT); a < end;) { // the range may cross views of shared memory, which are protected one by one
        MEMORY_BASIC_INFORMATION m; if (!VirtualQuery(g_mem + a, &m, sizeof m)) kz_fatal(nullptr, "gpu: cannot query %08llX", a);
        u64 e = std::min<u64>((u8*)m.BaseAddress - g_mem + m.RegionSize, end); if (m.State != MEM_COMMIT || !VirtualProtect(g_mem + a, e - a, how, &old)) kz_fatal(nullptr, "gpu: cannot change the protection of %08llX, %llX bytes (state %lX, protection %lX, error %lu)", a, e - a, m.State, m.Protect, GetLastError());
        a = e;
    }
}
static LONG CALLBACK on_fault(EXCEPTION_POINTERS* x) {
    auto& r = *x->ExceptionRecord; if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    u64 a = r.ExceptionInformation[1] - (u64)g_mem; if (a >= 1ull << 32 || r.ExceptionInformation[0] > 1) return EXCEPTION_CONTINUE_SEARCH;
    u32 p = (u32)(a >> WATCH_PAGE_SHIFT); bool write = r.ExceptionInformation[0] == 1; DWORD err = GetLastError(); Guard g;
    if (state[p].load(std::memory_order_relaxed) == GPU) {
        stat_read_faults++;
        if (GetCurrentThreadId() == queue_thread) {
            // Commands, labels and small data may share a page with a surface. The page is opened for this access and closed again soon after.
            // A texel itself must never be read here: its newest value is on the GPU.
            u64 at = (u64)r.ExceptionAddress - (u64)GetModuleHandleW(nullptr); if (holds_texel && holds_texel((u32)a)) kz_fatal(nullptr, "gpu: the renderer touched %08llX while the GPU owns it (%s at kz2+%llX)", a, write ? "write" : "read", at);
            static std::atomic<u32> n; if (++n <= 12 || n % 10000 == 0) kz_log("gpu: the queue thread %s %08llX next to a surface in the same page (kz2+%llX, time %u)", write ? "writes" : "reads", a, at, n.load());
            if (opened_n == 8) kz_fatal(nullptr, "gpu: too many open pages"); protect(p, 1, PAGE_READWRITE); opened[opened_n++] = p; if (write) bump(p); SetLastError(err); return EXCEPTION_CONTINUE_EXECUTION;
        }
        for (u32& w : wanted) if (!w) { w = p; break; }                // full: the loop below asks again
        watch_waiting++; while (state[p].load(std::memory_order_relaxed) == GPU) { bool late = !SleepConditionVariableSRW(&served, &lock, 100, 0); if (late && state[p].load(std::memory_order_relaxed) == GPU && std::find(wanted, std::end(wanted), p) == std::end(wanted)) for (u32& w : wanted) if (!w) { w = p; break; } } watch_waiting--;
        SetLastError(err); return EXCEPTION_CONTINUE_EXECUTION;        // a write faults again if the page is now write-protected
    }
    if (state[p].load(std::memory_order_relaxed) == ARMED && write) {
        stat_write_faults++; if (heat[p] < 255) heat[p]++; u32 b = p & ~(GROUP - 1);
        runs(b, b + GROUP, [](u32 q) { return state[q].load(std::memory_order_relaxed) == ARMED; }, [](u32 q, u32 n) { protect(q, n, PAGE_READWRITE); for (u32 k = q; k < q + n; k++) { state[k].store(FREE, std::memory_order_relaxed); bump(k); } });
        SetLastError(err); return EXCEPTION_CONTINUE_EXECUTION;
    }
    // Another thread may have opened the page between the fault and the lock.
    MEMORY_BASIC_INFORMATION m; if (VirtualQuery(g_mem + a, &m, sizeof m) && m.State == MEM_COMMIT && (m.Protect == PAGE_READWRITE || (!write && m.Protect == PAGE_READONLY))) { SetLastError(err); return EXCEPTION_CONTINUE_EXECUTION; }
    return EXCEPTION_CONTINUE_SEARCH;
}
void watch_init(void (*f)(u32), bool (*h)(u32)) { static bool once; flush = f; holds_texel = h; queue_thread = 0; if (!once) AddVectoredExceptionHandler(1, on_fault); once = true; }
static constexpr DWORD PROT_NONE_V = PAGE_NOACCESS, PROT_RO_V = PAGE_READONLY, PROT_RW_V = PAGE_READWRITE;
static void mark_queue_thread() { queue_thread = GetCurrentThreadId(); }
#else
static std::atomic_flag lock = ATOMIC_FLAG_INIT;
static std::atomic<pthread_t> queue_thread{};
static struct sigaction prev_bus{}, prev_segv{};
static inline void cpu_relax() {
#if defined(__aarch64__)
    asm volatile("yield");
#else
    __builtin_ia32_pause();
#endif
}
struct Guard {
    Guard() { while (lock.test_and_set(std::memory_order_acquire)) cpu_relax(); }
    ~Guard() { lock.clear(std::memory_order_release); }
};
static void wake_waiters() {}
static constexpr int PROT_NONE_V = PROT_NONE, PROT_RO_V = PROT_READ, PROT_RW_V = PROT_READ | PROT_WRITE;
static void mark_queue_thread() { queue_thread.store(pthread_self(), std::memory_order_relaxed); }
static void protect(u32 p, u32 n, int how) {
    const u64 base = (u64)p << WATCH_PAGE_SHIFT, bytes = (u64)n << WATCH_PAGE_SHIFT;
    if (!mprotect(g_mem + base, bytes, how)) return;
#ifdef __APPLE__
    for (u64 a = base, end = base + bytes; a < end;) {
        mach_vm_address_t start = reinterpret_cast<mach_vm_address_t>(g_mem + a);
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64,
            reinterpret_cast<vm_region_info_t>(&info), &count, &obj);
        if (obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
        if (kr != KERN_SUCCESS || start > reinterpret_cast<mach_vm_address_t>(g_mem + a))
            kz_fatal(nullptr, "gpu: cannot query %08llX", (unsigned long long)a);
        u64 e = std::min<u64>((u64)(start + size - reinterpret_cast<mach_vm_address_t>(g_mem)), end);
        if (mprotect(g_mem + a, e - a, how))
            kz_fatal(nullptr, "gpu: cannot change the protection of %08llX, %llX bytes (prot %d)", (unsigned long long)a, (unsigned long long)(e - a), how);
        a = e;
    }
#else
    kz_fatal(nullptr, "gpu: cannot change the protection of %08llX, %llX bytes (prot %d)", (unsigned long long)base, (unsigned long long)bytes, how);
#endif
}
static void chain_signal(int sig, siginfo_t* info, void* ctx) {
    const struct sigaction& prev = (sig == SIGBUS) ? prev_bus : prev_segv;
    if ((prev.sa_flags & SA_SIGINFO) && prev.sa_sigaction) { prev.sa_sigaction(sig, info, ctx); return; }
    if (!(prev.sa_flags & SA_SIGINFO) && prev.sa_handler && prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN) { prev.sa_handler(sig); return; }
    struct sigaction dfl{}; dfl.sa_handler = SIG_DFL; sigemptyset(&dfl.sa_mask); sigaction(sig, &dfl, nullptr);
}
static void on_fault(int sig, siginfo_t* info, void* ctx) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(info->si_addr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_mem);
    const u64 a = addr - base;
    if (!g_mem || addr < base || a >= (1ull << 32)) { chain_signal(sig, info, ctx); return; }
    const u32 p = (u32)(a >> WATCH_PAGE_SHIFT);
    bool write = true;
#if defined(__APPLE__) && defined(__aarch64__)
    if (ctx) {
        const auto* uc = static_cast<const ucontext_t*>(ctx);
        write = (uc->uc_mcontext->__es.__esr & 0x40u) != 0; // ESR_ELx WnR bit: 1 = write, 0 = read
    }
#endif
    const int saved_errno = errno;
    {
        Guard g;
        const u8 st = state[p].load(std::memory_order_relaxed);
        if (st == GPU) {
            stat_read_faults.fetch_add(1, std::memory_order_relaxed);
            if (pthread_equal(pthread_self(), queue_thread.load(std::memory_order_relaxed))) {
                if (holds_texel && holds_texel((u32)a))
                    kz_fatal(nullptr, "gpu: the renderer touched %08llX while the GPU owns it (%s)", (unsigned long long)a, write ? "write" : "read");
                if (opened_n == 8) kz_fatal(nullptr, "gpu: too many open pages");
                protect(p, 1, PROT_RW_V); opened[opened_n++] = p; if (write) bump(p);
                errno = saved_errno; return;
            }
            for (u32& w : wanted) if (!w) { w = p; break; }
            watch_waiting.fetch_add(1, std::memory_order_release);
        } else if (st == ARMED && write) {
            stat_write_faults.fetch_add(1, std::memory_order_relaxed);
            if (heat[p] < 255) heat[p]++;
            const u32 b = p & ~(GROUP - 1);
            runs(b, b + GROUP, [](u32 q) { return state[q].load(std::memory_order_relaxed) == ARMED; },
                [](u32 q, u32 n) { protect(q, n, PROT_RW_V); for (u32 k = q; k < q + n; k++) { state[k].store(FREE, std::memory_order_release); bump(k); } });
            errno = saved_errno; return;
        } else {
            // Another thread may have opened the page between the fault and acquiring the lock.
            bool ok = false;
#ifdef __APPLE__
            mach_vm_address_t start = reinterpret_cast<mach_vm_address_t>(g_mem + a);
            mach_vm_size_t size = 0; vm_region_basic_info_data_64_t rinfo{};
            mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj = MACH_PORT_NULL;
            if (mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64,
                reinterpret_cast<vm_region_info_t>(&rinfo), &count, &obj) == KERN_SUCCESS) {
                if (obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
                if (start <= reinterpret_cast<mach_vm_address_t>(g_mem + a))
                    ok = (rinfo.protection & VM_PROT_WRITE) || (!write && (rinfo.protection & VM_PROT_READ));
            }
#endif
            if (ok) { errno = saved_errno; return; }
            // Genuine unmapped guest fault — release lock before chaining.
            goto unhandled;
        }
    }
    // Wait outside the spinlock until the queue thread flushes the GPU-owned page.
    for (u32 tries = 0; state[p].load(std::memory_order_acquire) == GPU; tries++) {
        if (tries < 64) { cpu_relax(); continue; }
        struct timespec ts{ 0, 100000 }; nanosleep(&ts, nullptr);
        if ((tries & 63) == 0 && state[p].load(std::memory_order_acquire) == GPU) {
            Guard g;
            if (state[p].load(std::memory_order_relaxed) == GPU && std::find(wanted, std::end(wanted), p) == std::end(wanted))
                for (u32& w : wanted) if (!w) { w = p; break; }
        }
    }
    watch_waiting.fetch_sub(1, std::memory_order_release);
    errno = saved_errno;
    return;
unhandled:
    errno = saved_errno;
    chain_signal(sig, info, ctx);
}
void watch_init(void (*f)(u32), bool (*h)(u32)) {
    static bool once; flush = f; holds_texel = h; queue_thread.store(pthread_t{}, std::memory_order_relaxed);
    if (!once) {
        if ((u32)getpagesize() != WATCH_PAGE_SIZE) kz_fatal(nullptr, "gpu: host page size %d != %u", getpagesize(), WATCH_PAGE_SIZE);
        struct sigaction sa{}; sa.sa_sigaction = on_fault; sa.sa_flags = SA_SIGINFO; sigemptyset(&sa.sa_mask);
        if (sigaction(SIGBUS, &sa, &prev_bus) || sigaction(SIGSEGV, &sa, &prev_segv)) kz_fatal(nullptr, "gpu: sigaction failed");
        once = true;
    }
}
#endif

void watch_reclose() { if (!opened_n) return; Guard g; for (u32 i = 0; i < opened_n; i++) if (state[opened[i]].load(std::memory_order_relaxed) == GPU) protect(opened[i], 1, PROT_NONE_V); opened_n = 0; }
u64 watch_sum(u32 ea, u32 size, bool arm, bool& hot) {
    u32 a, e; span(ea, size, a, e); u64 s = 0; hot = false;
    if (arm) { Guard g; runs(a, e, [](u32 p) { return state[p].load(std::memory_order_relaxed) == FREE && heat[p] < HOT && !shared(p); }, [](u32 p, u32 n) { protect(p, n, PROT_RO_V); for (u32 k = p; k < p + n; k++) state[k].store(ARMED, std::memory_order_release); }); }
    for (u32 p = a; p < e; p++) { s += gen[p].load(std::memory_order_relaxed); hot |= state[p].load(std::memory_order_relaxed) == FREE; }
    return s;
}
void watch_wake() { wake_waiters(); }
void watch_cool(u32 ea, u32 size) { u32 a, e; span(ea, size, a, e); Guard g; memset(heat + a, 0, e - a); }
u32 watch_gen(u32 ea) { return gen[ea >> WATCH_PAGE_SHIFT].load(std::memory_order_relaxed); }
bool watch_arm(u32 ea, u32 size) {
    u32 a, e; span(ea, size, a, e); bool all = true; for (u32 p = a; p < e; p++) all &= state[p].load(std::memory_order_relaxed) == ARMED;
    if (all) return true;
    bool hot; watch_sum(ea, size, true, hot); return !hot;
}
void chores_before_write(u32 ea, u32 size);                          // vk.cpp: copies that were put off have to read what was there
void watch_gpu_owned(u32 ea, u32 size) { chores_before_write(ea, size); u32 a, e; span(ea, size, a, e); Guard g; runs(a, e, [](u32 p) { return state[p].load(std::memory_order_relaxed) != GPU; }, [](u32 p, u32 n) { protect(p, n, PROT_NONE_V); for (u32 k = p; k < p + n; k++) { state[k].store(GPU, std::memory_order_release); bump(k); } }); }
void watch_guest_owned(u32 ea, u32 size, bool ro) { u32 a, e; span(ea, size, a, e); { Guard g; runs(a, e, [&](u32 p) { return state[p].load(std::memory_order_relaxed) != (ro ? ARMED : FREE); }, [&](u32 p, u32 n) { protect(p, n, ro ? PROT_RO_V : PROT_RW_V); for (u32 k = p; k < p + n; k++) state[k].store(ro ? ARMED : FREE, std::memory_order_release); }); } wake_waiters(); }
bool watch_is_gpu_owned(u32 ea, u32 size) { u32 a, e; span(ea, size, a, e); for (u32 p = a; p < e; p++) if (state[p].load(std::memory_order_relaxed) == GPU) return true; return false; }
void watch_write_begin(u32 ea, u32 size) { chores_before_write(ea, size); u32 a, e; span(ea, size, a, e); Guard g; runs(a, e, [](u32 p) { return state[p].load(std::memory_order_relaxed) != FREE; }, [](u32 p, u32 n) { protect(p, n, PROT_RW_V); for (u32 k = p; k < p + n; k++) state[k].store(FREE, std::memory_order_release); }); for (u32 p = a; p < e; p++) bump(p); }
// Reads what the guest's memory holds although the GPU owns some of the pages: they are open for the length of f only, and still the GPU's. For texels that no surface holds.
void watch_peek(u32 ea, u32 size, const std::function<void()>& f) {
    u32 a, e; span(ea, size, a, e); Guard g; auto gpu = [](u32 p) { return state[p].load(std::memory_order_relaxed) == GPU; };
    runs(a, e, gpu, [](u32 p, u32 n) { protect(p, n, PROT_RO_V); }); f(); runs(a, e, gpu, [](u32 p, u32 n) { protect(p, n, PROT_NONE_V); });
}
void watch_discard(u32 ea, u32 size) { u32 a, e; span(ea, size, a, e); Guard g; for (u32 p = a; p < e; p++) { state[p].store(FREE, std::memory_order_release); heat[p] = 0; bump(p); } } // the pages come back unprotected and zeroed
void watch_service() {
    mark_queue_thread(); watch_reclose(); if (!watch_waiting.load(std::memory_order_acquire)) return;
    u32 w[64]; { Guard g; memcpy(w, wanted, sizeof w); memset(wanted, 0, sizeof wanted); }
    for (u32 p : w) if (p && state[p].load(std::memory_order_relaxed) == GPU) flush(p << WATCH_PAGE_SHIFT); // watch_guest_owned wakes them, now or when the copy arrives
}
u64 hash_bytes(const void* d, size_t n) {
    const u8* p = (const u8*)d; u64 h[4] = { n, n ^ 0x9E3779B97F4A7C15ull, n * 3, ~(u64)n }, w[4];
    auto mix = [](u64 a, u64 b) {
#ifdef _MSC_VER
        unsigned long long hi; u64 lo = _umul128(a ^ 0xA0761D6478BD642Full, b ^ 0xE7037ED1A0B428DBull, &hi); return lo ^ hi;
#else
        const unsigned __int128 prod = (unsigned __int128)(a ^ 0xA0761D6478BD642Full) * (b ^ 0xE7037ED1A0B428DBull);
        return (u64)prod ^ (u64)(prod >> 64);
#endif
    };
    for (; n >= 64; n -= 64, p += 64) for (int k = 0; k < 4; k++) { u64 v[2]; memcpy(v, p + k * 16, 16); h[k] = mix(h[k] ^ v[0], v[1]) + k; }
    if (n) { u8 t[64]{}; memcpy(t, p, n); for (int k = 0; k < 4; k++) { memcpy(w, t + k * 16, 16); h[k] = mix(h[k] ^ w[0], w[1]) + k; } }
    return mix(h[0] ^ h[1], h[2] ^ h[3]) ^ h[3];
}
}
