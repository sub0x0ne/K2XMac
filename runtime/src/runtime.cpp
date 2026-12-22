// Guest memory, threads, call dispatch and fatal-error reporting.
#include "runtime.h"
#include "cpus.h"
#include "gcm.h"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <process.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <condition_variable>
#include <string>
#include <thread>
#include <vector>

u8* g_mem;
PPUFunc** kz_func_table;
static thread_local GuestThread* tl_thread;

void kz_log(const char* fmt, ...) {
    char b[2048]; va_list v; va_start(v, fmt); vsnprintf(b, sizeof b, fmt, v); va_end(v);
    static const bool times = [] { const char* e = getenv("KZ_LOG_TIME"); return e && *e == '1'; }(); static const ULONGLONG t0 = GetTickCount64(); // KZ_LOG_TIME=1: milliseconds since the start before each line
    if (times) fprintf(stderr, "%6llu [%u] %s\n", GetTickCount64() - t0, tl_thread ? tl_thread->id : 0, b); else fprintf(stderr, "[%u] %s\n", tl_thread ? tl_thread->id : 0, b);
    fflush(stderr);
}

static bool readable(u32 a) {
    MEMORY_BASIC_INFORMATION m;
    return VirtualQuery(g_mem + a, &m, sizeof m) && m.State == MEM_COMMIT && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

static void dump(PPUContext& c) {
    fprintf(stderr, "  lr %08X ctr %08X cr %08X\n", (u32)c.lr, (u32)c.ctr, cr_get(c));
    for (int i = 0; i < 32; i++) fprintf(stderr, "  r%-2d %016llX%s", i, c.r[i], i % 4 == 3 ? "\n" : "");
    fprintf(stderr, "  guest stack:");
    u32 sp = (u32)c.r[1];
    for (int i = 0; i < 24 && sp && !(sp & 7) && readable(sp) && readable(sp + 16); i++) {
        fprintf(stderr, " %08X", (u32)ld64(g_mem + sp + 16));
        u32 up = (u32)ld64(g_mem + sp);
        if (up <= sp) break;
        sp = up;
    }
    fprintf(stderr, "\n");
    if (getenv("KZ_DUMP_MEM")) for (u32 at = (u32)c.r[1] & ~3u, i = 0; i < 2048 && readable(at); i++, at += 4) { // texts that the stack points to
        const u32 t = ld32(g_mem + at); if (t < 0x10000 || t >= 0xE0000000 || !readable(t) || !readable(t + 96)) continue; for (u32 o : { 0u, 16u }) { int n = 0; while (n < 80 && g_mem[t + o + n] >= 32) n++; if (n > 3) fprintf(stderr, "  [r1+%X] %08X+%u \"%.*s\"\n", i * 4, t, o, n, (const char*)g_mem + t + o); }
    }
    if (getenv("KZ_DUMP_MEM")) for (int i = 3; i < 32; i++) { // memory that registers point to
        u32 a = (u32)c.r[i] & ~15u; if (a < 0x1000000 || i == 13 || !readable(a - 64) || !readable(a + 255)) continue;
        for (u32 k = a - 64; k < a + 192; k += 32) { if (k == a - 64) fprintf(stderr, "  r%d:\n", i); fprintf(stderr, "      %08X:", k); for (u32 w = 0; w < 32; w += 4) fprintf(stderr, " %08X", ld32(g_mem + k + w)); fprintf(stderr, "\n"); }
    }
}

[[noreturn]] void kz_fatal(PPUContext* ctx, const char* fmt, ...) {
    static std::mutex m; m.lock(); // the first failure is the one reported; later ones block here until exit
    char b[2048]; va_list v; va_start(v, fmt); vsnprintf(b, sizeof b, fmt, v); va_end(v);
    fprintf(stderr, "\nFATAL on thread %u (%s): %s\n", tl_thread ? tl_thread->id : 0, tl_thread ? tl_thread->name.c_str() : "host", b);
    if (ctx) dump(*ctx);
    if (gcm_flips()) gcm_report();
    fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), 3);
    for (;;) Sleep(INFINITE);
}

void kz_bad_call(PPUContext& c, u32 from, u32 to) { kz_fatal(&c, "call from %08X to %08X, which is not a known function", from, to); }
void kz_bad_jump(PPUContext& c, u32 from, u32 to) { kz_fatal(&c, "jump from %08X to unexpected target %08X", from, to); }
void kz_trap(PPUContext& c, u32 at) { kz_fatal(&c, "trap instruction at %08X", at); }
void kz_unimplemented(PPUContext& c, u32 at, u32 w) { kz_fatal(&c, "unimplemented instruction %08X at %08X", w, at); }

// ---- the game's clock. It stands still while the game is paused from outside (a paused movie, movie_pause.cpp), and goes on from there afterwards:
// the time base, the system time and the times of sound blocks all come from it. {stopped at, time lost} change together, as one published pair.
struct GuestClock { s64 stopped, lost; }; static GuestClock clocks[64]; static std::atomic<const GuestClock*> clock_now{ &clocks[0] }; static std::mutex clock_lock;
static s64 qpc() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static const u64 qpc_hz = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (u64)f.QuadPart; }();
static u64 guest_qpc() { const GuestClock* c = clock_now.load(std::memory_order_acquire); return (u64)((c->stopped ? c->stopped : qpc()) - c->lost); }
void kz_clock_stop(bool stop) {
    std::lock_guard g(clock_lock); const GuestClock* c = clock_now.load(); if (stop == (c->stopped != 0)) return; static u32 n = 0; GuestClock& next = clocks[++n % 64];
    next = stop ? GuestClock{ qpc(), c->lost } : GuestClock{ 0, c->lost + (qpc() - c->stopped) }; clock_now.store(&next, std::memory_order_release);
}
u64 kz_guest_us() { const u64 q = guest_qpc(); return q / qpc_hz * 1000000ull + q % qpc_hz * 1000000ull / qpc_hz; }
u64 kz_timebase() { // 79.8 MHz, the rate the engine is told by sys_time_get_timebase_frequency
    const u64 q = guest_qpc(); return q / qpc_hz * 79800000ull + q % qpc_hz * 79800000ull / qpc_hz;
}

// ---- memory
void mem_decommit(u32 a, u32 n) { VirtualFree(g_mem + a, n, MEM_DECOMMIT); }
void mem_commit(u32 a, u32 n) {
    if (!VirtualAlloc(g_mem + a, n, MEM_COMMIT, PAGE_READWRITE)) kz_fatal(nullptr, "cannot commit %u bytes at %08X (error %lu)", n, a, GetLastError());
}
// The area for shared memory objects consists of placeholders, so that an object (a page file section) can be mapped at several addresses at once
// and its pages are really the same memory. The rest of the address space is reserved normally and committed on demand.
#ifndef KZ_MAP_HI // a debugging build may need part of the range for itself
#define KZ_MAP_HI 0xC0000000
#endif
static constexpr u32 MAP_LO = 0x30000000, MAP_HI = KZ_MAP_HI;
static std::mutex view_lock; static std::map<u32, u32> view_free; // placeholder runs: address -> size
static decltype(&VirtualAlloc2) p_alloc2; static decltype(&MapViewOfFile3) p_map3; static decltype(&UnmapViewOfFile2) p_unmap2;
void mem_init() {
    HMODULE k = GetModuleHandleW(L"kernelbase.dll"); p_alloc2 = (decltype(p_alloc2))GetProcAddress(k, "VirtualAlloc2"); p_map3 = (decltype(p_map3))GetProcAddress(k, "MapViewOfFile3"); p_unmap2 = (decltype(p_unmap2))GetProcAddress(k, "UnmapViewOfFile2");
    if (!p_alloc2 || !p_map3 || !p_unmap2) kz_fatal(nullptr, "Windows 10 version 1803 or newer is needed");
    const u64 all = (1ull << 32) + 0x10000;      // one extra 64 KB that stays unmapped catches accesses running off the top
    g_mem = (u8*)p_alloc2(nullptr, nullptr, all, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    if (!g_mem) kz_fatal(nullptr, "cannot reserve guest address space (error %lu)", GetLastError());
    if (getenv("KZ_KBM_LOG")) kz_log("guest memory at %p", g_mem); // for tools that look into a running test
    auto normal = [&](u64 a, u64 n) { if (!p_alloc2(nullptr, g_mem + a, n, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) kz_fatal(nullptr, "cannot set up guest address space (error %lu)", GetLastError()); };
    VirtualFree(g_mem, MAP_LO, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); VirtualFree(g_mem + MAP_HI, all - MAP_HI, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    normal(0, MAP_LO); normal(MAP_HI, all - MAP_HI); view_free[MAP_LO] = MAP_HI - MAP_LO;
}
void* section_create(u32 n) { return CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, n, nullptr); } // zeroed
void section_close(void* s) { CloseHandle((HANDLE)s); }
bool section_map(void* s, u32 a, u32 n, bool readonly) {
    std::lock_guard g(view_lock); auto i = view_free.upper_bound(a); if (a & 0xFFFF || n & 0xFFFF || i == view_free.begin()) return false; --i; u32 f = i->first, fs = i->second; if ((u64)a + n > (u64)f + fs) return false;
    if (n != fs && !VirtualFree(g_mem + a, n, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) kz_fatal(nullptr, "cannot split guest address space at %08X (error %lu)", a, GetLastError());
    if (!p_map3((HANDLE)s, nullptr, g_mem + a, 0, n, MEM_REPLACE_PLACEHOLDER, readonly ? PAGE_READONLY : PAGE_READWRITE, nullptr, 0)) kz_fatal(nullptr, "cannot map shared memory at %08X (error %lu)", a, GetLastError());
    view_free.erase(i); if (a > f) view_free[f] = a - f; if (a + n < f + fs) view_free[a + n] = f + fs - a - n; return true;
}
void section_unmap(u32 a, u32 n) {
    std::lock_guard g(view_lock); if (!p_unmap2(GetCurrentProcess(), g_mem + a, MEM_PRESERVE_PLACEHOLDER)) kz_fatal(nullptr, "cannot unmap shared memory at %08X (error %lu)", a, GetLastError());
    rsx_discard(a, n);
    auto i = view_free.lower_bound(a); u32 lo = a, sz = n; if (i != view_free.end() && i->first == a + n) { sz += i->second; i = view_free.erase(i); }
    if (i != view_free.begin()) { auto p = std::prev(i); if (p->first + p->second == a) { lo = p->first; sz += p->second; view_free.erase(p); } }
    if (sz != n && !VirtualFree(g_mem + lo, sz, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) kz_fatal(nullptr, "cannot join guest address space at %08X (error %lu)", lo, GetLastError());
    view_free[lo] = sz;
}
#include "guest_threads.inc"

// ---- precise sleeping
// Short waits spin, giving way to any thread that wants the core. A thread that polls like that for more than 1 ms, or asks for 1 ms or more, gets a
// timer instead, which ends 0.5 ms late at worst but leaves the core to others. Only the engine's main thread may spin longer (short_poll): when it waits for the
// GPU or for jobs, the next frame waits for it, and Windows' timers made it 0.3 to 1.5 ms late, twice per frame.
// Tells Windows not to save power on this thread. Nothing more: keeping these threads on the fast cores of a processor with two kinds was measured to be
// slower by a tenth, with and without moving all others to the slow ones.
void thread_critical() { if (const char* e = getenv("KZ_PRIO")) SetThreadPriority(GetCurrentThread(), atoi(e)); THREAD_POWER_THROTTLING_STATE t{ THREAD_POWER_THROTTLING_CURRENT_VERSION, THREAD_POWER_THROTTLING_EXECUTION_SPEED, 0 }; SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &t, sizeof t); }
static const bool exact_main = [] { const char* e = getenv("KZ_EXACT_MAIN"); return e ? *e != '0' : cpu_count() >= 8; }();
static bool short_poll() { thread_local const bool main = exact_main && tl_thread && tl_thread->name == "main"; return main; }
void sleep_us(u64 us) {
    static const u64 hz = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (u64)f.QuadPart; }();
    auto now = [] { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (u64)t.QuadPart; };
    thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS); thread_local u64 polling_since = 0, last = 0;
    u64 t = now(); if (t - last > hz / 20000) polling_since = t; // more than 50 us of work since the last sleep: not the same poll
    if (us >= 1000 || t - polling_since > (short_poll() ? hz / 50 : hz / 1000)) {
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)std::clamp<u64>(us, 400, 1ull << 40) * 10;
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE); else Sleep((DWORD)std::max<u64>(us / 1000, 1));
    } else for (const u64 end = t + us * hz / 1000000; now() < end;) { if (us > 20) SwitchToThread(); for (int i = 0; i < 8; i++) _mm_pause(); }
    last = now();
}

// The engine's pause between two looks at something it waits for (sys_timer_usleep). Where the main thread waits for all jobs of a frame (1.29: sub_62720) it looks once per
// millisecond, which costs nothing at 30 fps; here it looks at the same counters all the time and goes on when all are zero.
extern std::atomic<u64> main_loop_start; // sampler.cpp
void game_sleep(PPUContext& ctx) {
    const u64 us = ctx.r[3];
    if ((u32)ctx.lr == 0x627CC && us <= 1000 && short_poll()) {
        const u32 n = ld32(g_mem + 0x11F1460), table = ld32(g_mem + 0x11F1464); if (n && n <= 64 && table) {
            for (const u64 t0 = gcm_time_ns(); gcm_time_ns() - t0 < us * 1000;) { bool busy = false; for (u32 i = 0; i < n && !busy; i++) busy = ld32(g_mem + ld32(g_mem + table + i * 4) + 16) != 0; if (!busy) { main_loop_start = gcm_time_ns(); return; } if (static const bool tl = getenv("KZ_TIMELINE"); tl) { static u32 last; u32 m = 0; for (u32 i = 0; i < n; i++) if (ld32(g_mem + ld32(g_mem + table + i * 4) + 16)) m |= 1u << i; if (m != last) timeline("busy queues", last = m, ld32(g_mem + table + 4 * __builtin_ctz(m | 1u << 31))); } for (int i = 0; i < 24; i++) _mm_pause(); }
            return; } }
    sleep_us(us);
}

static LONG CALLBACK on_fault(EXCEPTION_POINTERS* e) {
    auto& r = *e->ExceptionRecord;
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && tl_thread) {
        u64 a = r.ExceptionInformation[1] - (u64)g_mem;
        if (a < (1ull << 32) + 0x10000) { // where in the host code: a generated function of the game module, named by its PDB (llvm-symbolizer)
            HMODULE m = nullptr; wchar_t mn[MAX_PATH] = L"?"; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)r.ExceptionAddress, &m); if (m) GetModuleFileNameW(m, mn, MAX_PATH);
            const wchar_t* base_name = wcsrchr(mn, L'\\'); kz_fatal(&tl_thread->ctx, "guest %s of unmapped address %08llX (host code %ls+%llX)", r.ExceptionInformation[0] ? "write" : "read", a, base_name ? base_name + 1 : mn, (u64)((u8*)r.ExceptionAddress - (u8*)m));
        }
        kz_fatal(&tl_thread->ctx, "host access violation at %p, address %llX", r.ExceptionAddress, r.ExceptionInformation[1]);
    }
    if (r.ExceptionCode == EXCEPTION_STACK_OVERFLOW) { fputs("FATAL: host stack overflow\n", stderr); TerminateProcess(GetCurrentProcess(), 3); }
    return EXCEPTION_CONTINUE_SEARCH;
}

// KZ_STACKS=20 writes the guest call stack of every thread 20 s after start, to find out what a hang is waiting for.
void stacks_now() {
    if (gcm_flips()) { u32 put = ld32(g_mem + 0xE0000040), get = ld32(g_mem + 0xE0000044), e = gcm_io_to_ea(get); kz_log("command queue: put %08X, get %08X, words there: %08X %08X %08X %08X", put, get, e ? ld32(g_mem + e) : 0, e ? ld32(g_mem + e + 4) : 0, e ? ld32(g_mem + e + 8) : 0, e ? ld32(g_mem + e + 12) : 0); }
    std::lock_guard g(threads_lock);
    for (auto& [id, t] : threads) {
        if (WaitForSingleObject(t->handle, 0) != WAIT_TIMEOUT) continue; std::string s; char b[24]; u32 sp = (u32)t->ctx.r[1];
        for (int i = 0; i < 16 && sp && !(sp & 7) && readable(sp) && readable(sp + 16); i++) { snprintf(b, sizeof b, " %08X", (u32)ld64(g_mem + sp + 16)); s += b; u32 up = (u32)ld64(g_mem + sp); if (up <= sp) break; sp = up; }
        kz_log("stack %llu %s: lr %08X r11 %llX r3 %llX:%s", id, t->name.c_str(), (u32)t->ctx.lr, t->ctx.r[11], t->ctx.r[3], s.c_str());
    }
}
static void stacks_after(double sec) { Sleep((DWORD)(sec * 1000)); stacks_now(); }
static unsigned __stdcall thread_main(void* p) {
    auto* t = (GuestThread*)p; tl_thread = t; { std::wstring n(t->name.begin(), t->name.end()); SetThreadDescription(GetCurrentThread(), (n.empty() ? L"guest " + std::to_wstring(t->id) : n).c_str()); }
    ULONG guard = 0x8000; SetThreadStackGuarantee(&guard);
    if (t->name == "main") { thread_critical(); }
    guest_call(t->ctx, t->opd);
    thread_exit(t->ctx.r[3]);
}
void thread_start(GuestThread* t) {
    static std::once_flag once; std::call_once(once, [] { AddVectoredExceptionHandler(1, on_fault); if (const char* e = getenv("KZ_STACKS")) std::thread(stacks_after, atof(e)).detach(); });
    // Guest call depth maps to host frames, so host stacks are reserved generously; pages commit on use.
    t->handle = (void*)_beginthreadex(nullptr, 64 << 20, thread_main, t, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!t->handle) kz_fatal(nullptr, "cannot create host thread");
}
void thread_exit(u64 code) {
    kz_log("thread ended: %s, code %llX", tl_thread->name.c_str(), code);
    tl_thread->exit_code = code; tl_thread = nullptr;
    _endthreadex(0); for (;;) Sleep(INFINITE);
}

static std::vector<ImportFn> import_fn;
// ---- standing still (movie_pause.cpp): game threads wait at their next system or library call. A thread that is waiting already stays where it is.
static std::atomic<bool> frozen{ false }; static std::mutex freeze_lock; static std::condition_variable freeze_cv;
void kz_freeze(bool on) { { std::lock_guard g(freeze_lock); frozen = on; } if (!on) freeze_cv.notify_all(); }
// KZ_TIMELINE also shows what the engine's main thread waits for: calls of more than 15 us, with their return address
u64 gcm_time_ns();
static bool main_timeline() { static const bool on = getenv("KZ_TIMELINE") != nullptr; return on && tl_thread && tl_thread->name == "main"; }
static void freeze_gate() { if (!frozen.load(std::memory_order_relaxed) || !tl_thread) return; std::unique_lock l(freeze_lock); freeze_cv.wait(l, [] { return !frozen.load(); }); }
void kz_import(PPUContext& ctx, u8* base, u32 i) {
    static std::once_flag once;
    std::call_once(once, [] { for (u32 k = 0; k < kz_import_count; k++) { const char* n = import_name(kz_imports[k].nid); import_fn.push_back(n ? import_lookup(n) : nullptr); } });
    if (!import_fn[i]) {
        const char* n = import_name(kz_imports[i].nid);
        // Diagnostic only (KZ_PROBE=1): logs the missing call, returns 0 and goes on, to see what the engine asks for next.
        // Everything after the first such line runs on made-up results and says nothing about correctness.
        static const bool probe = [] { const char* e = getenv("KZ_PROBE"); return e && *e == '1'; }();
        if (probe) {
            static std::atomic<u32> seen; if (++seen > 2000) kz_fatal(&ctx, "probe: 2000 missing calls logged, stopping");
            kz_log("PROBE %s.%s (%08X) args %llX %llX %llX %llX %llX %llX %llX %llX  lr %08X", kz_imports[i].lib, n ? n : "?", kz_imports[i].nid, ctx.r[3], ctx.r[4], ctx.r[5], ctx.r[6], ctx.r[7], ctx.r[8], ctx.r[9], ctx.r[10], (u32)ctx.lr);
            ctx.r[3] = 0; return;
        }
        kz_fatal(&ctx, "import not implemented: %s.%s (nid %08X), args %llX %llX %llX %llX", kz_imports[i].lib, n ? n : "?", kz_imports[i].nid, ctx.r[3], ctx.r[4], ctx.r[5], ctx.r[6]);
    }
    if (static const u32 trace = [] { const char* e = getenv("KZ_TRACE_IMPORTS"); return e ? (u32)atoi(e) : 0u; }(); trace) { // KZ_TRACE_IMPORTS=N: the first N calls, for bring-up
        static std::atomic<u32> n; if (n++ < trace) { const char* nm = import_name(kz_imports[i].nid); u32 a0 = (u32)ctx.r[3], a1 = (u32)ctx.r[4];
            auto str = [](u32 a) -> std::string { if (a < 0x10000 || a >= 0xF0000000u || !g_mem || !readable(a) || !readable(a + 79)) return {}; const char* c = (const char*)(g_mem + a); std::string r; for (int k = 0; k < 80 && c[k] >= 32 && c[k] < 127; k++) r += c[k]; return r.size() >= 3 ? " \"" + r + "\"" : std::string(); };
            kz_log("call %s.%s (%08X, %08X%s%s) lr %08X", kz_imports[i].lib, nm ? nm : "?", a0, a1, str(a0).c_str(), str(a1).c_str(), (u32)ctx.lr); } }
    freeze_gate();
    if (main_timeline()) { const u64 t0 = gcm_time_ns(); const u32 lr = (u32)ctx.lr; import_fn[i](ctx, base); if (const u64 d = gcm_time_ns() - t0; d > 15000) timeline("main import", lr, (u32)d); return; }
    import_fn[i](ctx, base);
}
void kz_syscall(PPUContext& ctx, u8* base) {
    freeze_gate();
    struct Note { u64 t0; u32 lr, n; bool on; ~Note() { if (on) if (const u64 d = gcm_time_ns() - t0; d > 15000) timeline("main call", n << 24 ^ (lr & 0xFFFFFF), (u32)d); } } note{ 0, (u32)ctx.lr, (u32)ctx.r[11], main_timeline() }; if (note.on) note.t0 = gcm_time_ns();
    u32 n = (u32)ctx.r[11]; static const bool slow_log = getenv("KZ_SLOW_CALLS") != nullptr; const u64 t0 = slow_log ? GetTickCount64() : 0; const u64 a3 = ctx.r[3], a4 = ctx.r[4], lr = ctx.lr;
    if (slow_log) { struct Done { u64 t0, a3, a4, lr; u32 n; ~Done() { u64 d = GetTickCount64() - t0; if (d >= 300) kz_log("slow call %u (%llX, %llX) from %08llX: %llu ms", n, a3, a4, lr, d); } } done{ t0, a3, a4, lr, n }; if (!syscall_dispatch(ctx, base, n)) kz_fatal(&ctx, "syscall not implemented: %u", n); return; }
    if (!syscall_dispatch(ctx, base, n)) kz_fatal(&ctx, "syscall not implemented: %u, args %llX %llX %llX %llX", n, ctx.r[3], ctx.r[4], ctx.r[5], ctx.r[6]);
}
