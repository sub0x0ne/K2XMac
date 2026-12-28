// Darwin side of the headless guest runtime. No renderer or platform UI.
#include "runtime.h"
#include "cpus.h"
#include "gcm.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <pthread.h>
#include <sys/sysctl.h>
#include <thread>
#include <time.h>
#include <vector>

unsigned cpu_count() {
    const auto n = std::max(1u, std::thread::hardware_concurrency());
    const auto* limit = std::getenv("KZ_CPUS");
    return limit ? std::min(n, unsigned(std::max(1, std::atoi(limit)))) : n;
}
unsigned pcore_count() {
    static const unsigned p = [] {
        u32 n = 0;
        size_t sz = sizeof(n);
        if (sysctlbyname("hw.perflevel0.physicalcpu", &n, &sz, nullptr, 0) == 0 && n > 0)
            return unsigned(n);
        return cpu_count();
    }();
    return std::min(p, cpu_count());
}
u64 gcm_time_ns() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
void timeline(const char* what, u32 a, u32 b) {
    static const bool enabled = std::getenv("KZ_TIMELINE") != nullptr;
    if (enabled) kz_log("timeline %llu %s %u %u", gcm_time_ns(), what, a, b);
}

static thread_local GuestThread* tl_thread;
#include "guest_threads.inc"

void kz_log(const char* fmt, ...) {
    char text[2048];
    va_list v;
    va_start(v, fmt);
    vsnprintf(text, sizeof text, fmt, v);
    va_end(v);
    std::fprintf(stderr, "[%u] %s\n", tl_thread ? tl_thread->id : 0, text);
}
void kz_fatal(PPUContext* ctx, const char* fmt, ...) {
    char text[2048];
    va_list v;
    va_start(v, fmt);
    vsnprintf(text, sizeof text, fmt, v);
    va_end(v);
    kz_log("FATAL: %s (lr=%08X sp=%08X)", text, ctx ? u32(ctx->lr) : 0, ctx ? u32(ctx->r[1]) : 0);
    std::_Exit(3);
}
void kz_bad_call(PPUContext& c, u32 from, u32 to) { kz_fatal(&c, "unknown call %08X -> %08X", from, to); }
void kz_bad_jump(PPUContext& c, u32 from, u32 to) { kz_fatal(&c, "unknown jump %08X -> %08X", from, to); }
void kz_trap(PPUContext& c, u32 pc) { kz_fatal(&c, "trap at %08X", pc); }
void kz_unimplemented(PPUContext& c, u32 pc, u32 w) { kz_fatal(&c, "unsupported %08X at %08X", w, pc); }
void kz_exception_resume(PPUContext& c, u32 pc) { kz_fatal(&c, "guest exception at %08X", pc); }

namespace {
using Steady = std::chrono::steady_clock;
inline u64 raw_ns() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
std::mutex clock_mutex; // writer-only lock for kz_clock_stop()
std::atomic<u32> clock_seq{0};
std::atomic<u64> clock_origin{raw_ns()};
std::atomic<u64> clock_frozen_ns{0};
std::atomic<bool> clock_paused{false};
u64 guest_ns() {
    for (;;) {
        const u32 s0 = clock_seq.load(std::memory_order_acquire);
        if (s0 & 1) { std::this_thread::yield(); continue; }
        const bool p = clock_paused.load(std::memory_order_relaxed);
        const u64 val = p ? clock_frozen_ns.load(std::memory_order_relaxed)
                          : clock_origin.load(std::memory_order_relaxed);
        const u64 res = p ? val : [&] { const u64 now = raw_ns(); return now >= val ? now - val : 0; }();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (clock_seq.load(std::memory_order_relaxed) == s0) return res;
    }
}
std::atomic<bool> frozen;
void gate() {
    if (tl_thread) frozen.wait(true);
}
void* run_guest(void* arg) {
    auto* t = static_cast<GuestThread*>(arg);
    tl_thread = t;
    if (!t->name.empty()) pthread_setname_np(t->name.c_str());
    // On PS3, lower priority number = higher priority (main is 1001; gcm interrupts is 1;
    // audio/mixer threads also run above main). Give main and higher-priority guest threads
    // interactive QoS so audio/interrupt threads are never starved behind worker threads.
    if (t->name == "main" || t->prio.load(std::memory_order_relaxed) < 1001) thread_critical();
    _mm_setcsr(0x1f80);
    guest_call(t->ctx, t->opd);
    t->exit_code = t->ctx.r[3];
    tl_thread = nullptr;
    return nullptr;
}
}

void kz_clock_stop(bool stop) {
    std::lock_guard guard(clock_mutex);
    if (stop == clock_paused.load(std::memory_order_relaxed)) return;
    const u32 s = clock_seq.load(std::memory_order_relaxed);
    clock_seq.store(s + 1, std::memory_order_seq_cst);
    const u64 now = raw_ns();
    if (stop) {
        const u64 orig = clock_origin.load(std::memory_order_relaxed);
        clock_frozen_ns.store(now >= orig ? now - orig : 0, std::memory_order_relaxed);
        clock_paused.store(true, std::memory_order_relaxed);
    } else {
        const u64 frozen = clock_frozen_ns.load(std::memory_order_relaxed);
        clock_origin.store(now - frozen, std::memory_order_relaxed);
        clock_paused.store(false, std::memory_order_relaxed);
    }
    clock_seq.store(s + 2, std::memory_order_release);
}
u64 kz_guest_us() { return guest_ns() / 1000; }
u64 kz_timebase() {
    const auto ns = guest_ns();
    return ns / 1000000000 * 79800000 + ns % 1000000000 * 79800000 / 1000000000;
}
void kz_freeze(bool on) {
    frozen.store(on);
    if (!on) frozen.notify_all();
}
void sleep_us(u64 us) {
    if (!us) { std::this_thread::yield(); return; }
    auto deadline = Steady::now() + std::chrono::microseconds(std::min(us, u64{1} << 40));
    if (us > 50) std::this_thread::sleep_until(deadline);
    else while (Steady::now() < deadline) _mm_pause();
}
void game_sleep(PPUContext& ctx) {
    const u64 us = ctx.r[3];
    // Level/section loading polls with 100 ms sleeps on the main thread (K2XPC 1.1.0);
    // polling at 1 ms removes repeated 100 ms hitches when entering a new area.
    if (us == 100000) {
        static const u32 poll = [] { const char* e = std::getenv("KZ_LOAD_POLL"); return e ? (u32)std::atoi(e) : 1000u; }();
        sleep_us(poll);
        return;
    }
    sleep_us(us);
}
void thread_critical() { pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); }
void thread_start(GuestThread* t) {
    std::lock_guard guard(threads_lock);
    if (t->handle) kz_fatal(&t->ctx, "thread already started");
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) || pthread_attr_setstacksize(&attr, 64u << 20) ||
        (!t->joinable && pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED)))
        kz_fatal(&t->ctx, "cannot configure guest thread");
    pthread_t id;
    int error = pthread_create(&id, &attr, run_guest, t);
    pthread_attr_destroy(&attr);
    if (error) kz_fatal(&t->ctx, "pthread_create: %s", strerror(error));
    t->handle = id;
}
u32 thread_join(GuestThread* t) {
    pthread_t id;
    {
        std::lock_guard guard(threads_lock);
        if (!t) return ESRCH_;
        if (t == tl_thread) return EDEADLK_;
        if (!t->handle || !t->joinable) return EINVAL_;
        id = static_cast<pthread_t>(t->handle);
        t->joinable = false; // only one joiner; never hold the registry lock across join
    }
    return pthread_join(id, nullptr) ? EINVAL_ : OK;
}
u32 thread_detach(GuestThread* t) {
    std::lock_guard guard(threads_lock);
    if (!t) return ESRCH_;
    if (!t->handle || !t->joinable || pthread_detach(static_cast<pthread_t>(t->handle))) return EINVAL_;
    t->joinable = false;
    return OK;
}
void thread_exit(u64 code) {
    if (!tl_thread) kz_fatal(nullptr, "thread_exit outside guest thread");
    tl_thread->exit_code = code;
    tl_thread = nullptr;
    pthread_exit(nullptr);
}
void kz_syscall(PPUContext& ctx, u8* base) {
    gate();
    if (!syscall_dispatch(ctx, base, u32(ctx.r[11])))
        kz_fatal(&ctx, "unsupported syscall %u", u32(ctx.r[11]));
}
void kz_import(PPUContext& ctx, u8* base, u32 i) {
    gate();
    if (i >= kz_import_count) kz_fatal(&ctx, "invalid import index %u", i);
    static const auto table = [] {
        std::vector<ImportFn> functions;
        for (u32 n = 0; n < kz_import_count; ++n) {
            auto* name = import_name(kz_imports[n].nid);
            functions.push_back(name ? import_lookup(name) : nullptr);
        }
        return functions;
    }();
    if (!table[i]) {
        const auto& item = kz_imports[i];
        auto* name = import_name(item.nid);
        kz_fatal(&ctx, "unsupported import %s:%08X (%s)", item.lib, item.nid, name ? name : "unknown");
    }
    table[i](ctx, base);
}
