// SPU channels and MFC. Contract: docs/SPU.md. Design and known races: docs/SPURS.md.
// DMA runs synchronously inside the command, so a tag group is complete unless one of its lists is stalled.
#include "spu.h"
#ifdef __APPLE__
#include "macos/address_wait.h"
#include <sys/mman.h>
#include <thread>
#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <condition_variable>
#include <algorithm>
#include <map>
#include <vector>
#include "gcm.h"
#ifdef _WIN32
#pragma comment(lib, "synchronization.lib")
#endif
using namespace kz;

enum : u32 { MFC_PUT = 0x20, MFC_GET = 0x40, MFC_BARRIER_FLAG = 1, MFC_FENCE = 2, MFC_LIST = 4,
             MFC_PUTLLUC = 0xB0, MFC_PUTLLC = 0xB4, MFC_BARRIER = 0xC0, MFC_GETLLAR = 0xD0 };

static thread_local SpuThread* tl_spu;
void spu_bind(SpuThread* t) { tl_spu = t; }

// ---- fatal errors
void spu_die(SpuThread& t, const char* fmt, ...) {
    char b[1024]; va_list v; va_start(v, fmt); vsnprintf(b, sizeof b, fmt, v); va_end(v);
    char regs[512]; int n = 0;
    for (int i = 0; i < 12; i++) n += snprintf(regs + n, sizeof regs - n, "%s$%d %08X%08X%08X%08X", i % 2 ? "  " : "\n    ", i, ((u32*)&t.c.r[i])[3], ((u32*)&t.c.r[i])[2], ((u32*)&t.c.r[i])[1], ((u32*)&t.c.r[i])[0]);
    if (getenv("KZ_DUMP_MEM")) if (FILE* f = fopen("ls_dump.bin", "wb")) { fwrite(t.ls, 1, kSpuLsSize, f); fclose(f); }
    kz_fatal(nullptr, "SPU %08X (%s, program %s): %s\n  last MFC parameters lsa %X ea %08X_%08X size %X tag %u; registers as of the last function boundary:%s",
             t.id, t.name, t.c.program ? t.c.program->name : "-", b, t.c.mfc.lsa, t.c.mfc.eah, t.c.mfc.eal, t.c.mfc.size, t.c.mfc.tag, regs);
}
void kz::spu_fatal(const SpuContext& c, uint32_t pc, const char* what) { spu_die(*(SpuThread*)c.user, "%s at %05X", what, pc); }
#ifdef __APPLE__
// Uncommitted guard regions surround the SPU local store.
static void wake_line(std::atomic<u32>& w) { darwin::wake(&w); }
SpuThread* spu_new(const char* name) {
    auto* p = static_cast<u8*>(mmap(nullptr, kSpuLsSize + 0x20000, PROT_NONE,
                                    MAP_PRIVATE | MAP_ANON, -1, 0));
    if (p == MAP_FAILED || mprotect(p + 0x10000, kSpuLsSize, PROT_READ | PROT_WRITE))
        kz_fatal(nullptr, "cannot allocate SPU local store");
    auto* t = new SpuThread;
    t->name = name;
    t->ls = p + 0x10000;
    spu_reset(*t);
    return t;
}
void spu_delete(SpuThread* t) {
    munmap(t->ls - 0x10000, kSpuLsSize + 0x20000);
    delete t;
}
#else
static LONG CALLBACK spu_fault(EXCEPTION_POINTERS* e) {
    auto& r = *e->ExceptionRecord;
    if (!tl_spu) return EXCEPTION_CONTINUE_SEARCH;
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        u64 a = r.ExceptionInformation[1] - (u64)g_mem; const char* k = r.ExceptionInformation[0] ? "write" : "read";
        if (a < (1ull << 32) + 0x10000) spu_die(*tl_spu, "DMA %s of unmapped guest address %08llX", k, a);
        spu_die(*tl_spu, "host access violation (%s) at %p, address %llX, local store %p", k, r.ExceptionAddress, r.ExceptionInformation[1], tl_spu->ls);
    }
    if (r.ExceptionCode == EXCEPTION_STACK_OVERFLOW) { fputs("FATAL: host stack overflow on an SPU thread\n", stderr); TerminateProcess(GetCurrentProcess(), 3); }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- life cycle
static void wake_line(std::atomic<u32>& w) { WakeByAddressAll(&w); }
SpuThread* spu_new(const char* name) {
    static std::once_flag once; std::call_once(once, [] { AddVectoredExceptionHandler(1, spu_fault); });
    auto* t = new SpuThread; t->name = name;
    // Unmapped pages on both sides turn a stray host access into a fault.
    u8* p = (u8*)VirtualAlloc(nullptr, kSpuLsSize + 0x20000, MEM_RESERVE, PAGE_READWRITE);
    if (!p || !VirtualAlloc(p + 0x10000, kSpuLsSize, MEM_COMMIT, PAGE_READWRITE)) kz_fatal(nullptr, "cannot allocate SPU local store (error %lu)", GetLastError());
    t->ls = p + 0x10000; spu_reset(*t); return t;
}
void spu_delete(SpuThread* t) { VirtualFree(t->ls - 0x10000, 0, MEM_RELEASE); delete t; }
#endif
// Lines that SPUs sleep on. A DMA transfer into one wakes the sleeper; without this only conditional stores would.
alignas(64) static std::atomic<u32> sleep_on[16];
void spu_reset(SpuThread& t) {
    spu_context_init(t.c, t.ls, &t); t.c.mem = g_mem; t.c.sleep_on = (u32*)sleep_on;
    t.res_ea = 0; t.atomic_ready = false; t.spin_count = 0;
    t.stalled = t.stall_notify = 0; t.held.clear();
    t.ev_status = t.ev_mask = 0; t.dec_base = kz_timebase(); t.out_full = false; t.in_mbox.clear();
}
#ifdef _WIN32
static const bool hooks = [] { res_wake = wake_line; res_yield = [] { SwitchToThread(); }; return true; }();

#endif

// ---- lines
static __forceinline void copy128(void* d, const void* s) {
    for (int i = 0; i < 4; i++) _mm256_storeu_si256((__m256i*)d + i, _mm256_loadu_si256((const __m256i*)s + i));
}
static std::atomic<u32> sleep_slots{ 0 };
static std::atomic<u32> sleeping_spus{ 0 };
static u32 sleep_slot() { thread_local u32 n = sleep_slots++ & 15; return n; }
std::atomic<u64> spu_wait_stat[4];                           // sleeps, woken in time, line had changed without a wake-up, SPU time in sleeps (us)
static __forceinline void lines_written(u32 ea, u32 size) {
    // The stores must be visible before the sleepers are looked up. A fence here would cost 3% of all SPU time, as it waits for every pending store. Sleeping is
    // rare, so the sleeper pays: it makes all processors finish their stores after it has announced itself (line_sleep).
#ifdef __APPLE__
    // Darwin uses a paired full fence instead of FlushProcessWriteBuffers.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!sleeping_spus.load(std::memory_order_relaxed)) return;
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
    u32 a = ea & ~127u, n = ea + size - a;
    for (auto& s : sleep_on) if (u32 e = s.load(std::memory_order_relaxed); e && e - a < n) { auto& w = res_word(e); w.fetch_and(~kResWaiters); wake_line(w); }
}
void kz::spu_lines_written(uint32_t ea, uint32_t size) { lines_written(ea, size); }
static __forceinline bool same128(const void* a, const void* b) {
    __m256i x = _mm256_setzero_si256();
    for (int i = 0; i < 4; i++) x = _mm256_or_si256(x, _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)a + i), _mm256_loadu_si256((const __m256i*)b + i)));
    return _mm256_testz_si256(x, x);
}
u32 line_read(u32 ea, void* out) {
    auto& w = res_word(ea);
    for (;;) {
        u32 v = res_version(w);
        std::atomic_signal_fence(std::memory_order_seq_cst); copy128(out, g_mem + (ea & ~127u)); std::atomic_thread_fence(std::memory_order_acquire);
        if (!((w.load(std::memory_order_acquire) ^ v) & ~kResWaiters)) return v;
    }
}
// Writes 16 bytes of a conditional store at once. Plain stores of other threads that land after the line was compared count as later than this
// store, so whatever they wrote stays. The size matters: PPU code reads job manager records of 16 bytes entry by entry and relies on two entries
// that a PUTLLC changes together never appearing one without the other (0x3BD660; test "handover").
static void store_quad(u64* p, const u64* old, const u64* val) {
    alignas(16) long long cur[2] = { (long long)old[0], (long long)old[1] }; u64 next[2] = { val[0], val[1] };
    auto replace = [&] {
#ifdef __APPLE__
        using Quad = unsigned __int128;
        static_assert(__atomic_always_lock_free(sizeof(Quad), nullptr));
        Quad expected, desired;
        memcpy(&expected, cur, sizeof expected);
        memcpy(&desired, next, sizeof desired);
        bool ok = __atomic_compare_exchange_n(reinterpret_cast<Quad*>(p), &expected, desired,
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        if (!ok) memcpy(cur, &expected, sizeof expected);
        return ok;
#else
        return _InterlockedCompareExchange128((volatile long long*)p, (long long)next[1], (long long)next[0], cur);
#endif
    };
    while (!replace()) for (int w = 0; w < 2; w++) {
        next[w] = 0;
        for (int i = 0; i < 64; i += 32) {
            u32 c = (u32)((u64)cur[w] >> i), o = (u32)(old[w] >> i), n = (u32)(val[w] >> i), r = n;
            if (c != o) r = n == o ? c : ((c ^ o) & 0xFFFF ? c & 0xFFFF : n & 0xFFFF) | ((c ^ o) >> 16 ? c & 0xFFFF0000 : n & 0xFFFF0000);
            next[w] |= (u64)r << i;
        }
    }
}
static bool line_store(u32 ea, const u8* old, const u8* val) {  // the version word is locked
    u64* p = (u64*)(g_mem + ea);
    if (!same128(p, old)) return false;
    u64 o[16], n[16]; memcpy(o, old, 128); memcpy(n, val, 128);
    for (int i = 0; i < 16; i += 2) if (o[i] != n[i] || o[i + 1] != n[i + 1]) store_quad(p + i, o + i, n + i);
    return true;
}
static bool res_lost(SpuThread& t) {
    return ((res_word(t.res_ea).load(std::memory_order_acquire) ^ t.res_ver) & ~kResWaiters) || !same128(g_mem + t.res_ea, t.res_data);
}
static void line_sleep(SpuThread& t, std::atomic<u32>& w, u32 want, u32 ms) { // want: the word as it must still be, with the waiter bit set
    sleeping_spus.fetch_add(1, std::memory_order_relaxed);
    auto& s = sleep_on[sleep_slot()]; s.store(t.res_ea, std::memory_order_seq_cst);
#ifdef __APPLE__
    std::atomic_thread_fence(std::memory_order_seq_cst);
#else
    FlushProcessWriteBuffers();
#endif
    if (!res_lost(t)) {
        u64 t0 = kz_timebase();
#ifdef __APPLE__
        bool woken = darwin::wait_word(&w, w, want, u64(ms) * 1000);
#else
        bool woken = WaitOnAddress(&w, &want, 4, ms);
#endif
        spu_wait_stat[0]++; spu_wait_stat[1] += woken; spu_wait_stat[3] += (u64)((kz_timebase() - t0) / 79.8);
        if (!woken && res_lost(t)) spu_wait_stat[2]++;
    }
    s.store(0, std::memory_order_release);
    sleeping_spus.fetch_sub(1, std::memory_order_relaxed);
}
static void getllar(SpuThread& t, u32 lsa, u32 ea) {
    ea &= ~127u;
    t.res_ver = line_read(ea, t.res_data); t.res_ea = ea;
    copy128(t.ls + (lsa & 0x3FF80), t.res_data);
    // A program polling a line nobody touches: slow down, then sleep in short steps until the line changes.
    if (t.spin_ea == ea && !((t.spin_ver ^ t.res_ver) & ~kResWaiters)) {
        if (++t.spin_count > 64) { if (t.spin_count < 1024) for (int i = 0; i < 16; i++) _mm_pause(); else {
            u32 v = t.res_ver; auto& w = res_word(ea);
            if ((v & kResWaiters) || w.compare_exchange_strong(v, v | kResWaiters)) line_sleep(t, w, v | kResWaiters, 1);
        } }
    } else { t.spin_ea = ea; t.spin_ver = t.res_ver; t.spin_count = 0; }
    t.atomic_status = 4; t.atomic_ready = true;
}
static void putllc(SpuThread& t, u32 lsa, u32 ea) {
    ea &= ~127u; bool ok = false;
    if (t.res_ea == ea && ea) {
        auto& w = res_word(ea); u32 v = t.res_ver;
        if (res_lock_if(w, v)) { ok = line_store(ea, t.res_data, t.ls + (lsa & 0x3FF80)); res_unlock(w, v, ok); }
    }
    t.res_ea = 0; t.spin_count = 0; t.atomic_status = ok ? 0 : 1; t.atomic_ready = true;
    if (ok && ea == t.watch_line && t.line_stored) { t.wrote = t.ls + (lsa & 0x3FF80); t.line_stored(t, ea); t.wrote = nullptr; }
}
static void putlluc(SpuThread& t, u32 lsa, u32 ea) {
    ea &= ~127u; auto& w = res_word(ea); u32 v = res_lock(w);
    copy128(g_mem + ea, t.ls + (lsa & 0x3FF80)); res_unlock(w, v, true);
    if (t.res_ea == ea) t.res_ea = 0;
    t.atomic_status = 2; t.atomic_ready = true;
    if (ea == t.watch_line && t.line_stored) t.line_stored(t, ea);
}

// ---- DMA
thread_local std::string* dbg_dma;
static void transfer(SpuThread& t, bool put, u32 lsa, u32 ea, u32 size) {
    if (!size) return; if (dbg_dma) { char b[64]; snprintf(b, sizeof b, " %s %X %08X %X;", put ? "P" : "G", lsa, ea, size); *dbg_dma += b; }
    lsa &= kSpuLsMask;
    if (size > 0x4000 || (size < 16 ? (size & (size - 1)) || ((lsa ^ ea) & 15) || (ea & (size - 1)) : ((size | lsa | ea) & 15)))
        spu_die(t, "invalid DMA: %s lsa %X ea %08X size %X", put ? "PUT" : "GET", lsa, ea, size);
    u8* g = g_mem + ea; u8* l = t.ls + lsa; u8* d = put ? g : l; const u8* s = put ? l : g;
    if (put && size <= 16) { switch (size) { case 1: *(volatile u8*)d = *(volatile u8*)s; break; case 2: *(volatile u16*)d = *(volatile u16*)s; break; case 4: *(volatile u32*)d = *(volatile u32*)s; break; case 8: *(volatile u64*)d = *(volatile u64*)s; break; default: _mm_store_si128((__m128i*)d, _mm_load_si128((const __m128i*)s)); } return lines_written(ea, size); }
    switch (size) { // single copy atomic, as on the console
    case 1: *(volatile u8*)d = *(volatile u8*)s; return;
    case 2: *(volatile u16*)d = *(volatile u16*)s; return;
    case 4: *(volatile u32*)d = *(volatile u32*)s; return;
    case 8: *(volatile u64*)d = *(volatile u64*)s; return;
    case 16: _mm_store_si128((__m128i*)d, _mm_load_si128((const __m128i*)s)); return;
    }
    if (u32 room = kSpuLsSize - lsa; size > room) { transfer(t, put, lsa, ea, room); transfer(t, put, 0, ea + room, size - room); return; }
    if (size == 128) copy128(d, s); else memcpy(d, s, size);
    if (put) lines_written(ea, size);
}
static void set_pending(SpuThread& t) { t.c.int_pending = (t.ev_status & t.ev_mask) != 0; }
// Runs a list until its end or a stall. cmd is updated to what is left. True when finished.
static bool run_list(SpuThread& t, SpuThread::Cmd& m) {
    bool put = !(m.op & MFC_GET);
    if ((m.size & 7) || (m.eal & 7) || m.size > 0x4000) spu_die(t, "invalid DMA list at %X size %X", m.eal, m.size);
    while (m.size) {
        u32 a = m.eal & kSpuLsMask, w = ls32(t, a), ea = ls32(t, a + 4), n = w & 0x7FFF;
        u32 lsa = n < 16 ? (m.lsa & ~15u) | (ea & 15) : m.lsa;
        transfer(t, put, lsa, ea, n);
        m.lsa = (m.lsa + n + 15) & ~15u; m.eal += 8; m.size -= 8;
        if (w >> 31) { t.stalled |= 1u << m.tag; t.stall_notify |= 1u << m.tag; t.ev_status |= SPU_EV_STALL; set_pending(t); return false; }
    }
    return true;
}
static bool execute(SpuThread& t, SpuThread::Cmd& m) { // false: stalled, m holds the rest
    if (m.op & MFC_LIST) return run_list(t, m);
    transfer(t, !(m.op & MFC_GET), m.lsa, m.eal, m.size); return true;
}
static bool held_tag(const SpuThread& t, u32 tag) { for (auto& h : t.held) if (h.tag == tag) return true; return false; }
static void resume(SpuThread& t, u32 tag) {
    t.stalled &= ~(1u << tag);
    for (size_t i = 0; i < t.held.size();) {
        if (t.held[i].tag != tag) { i++; continue; }
        SpuThread::Cmd m = t.held[i];
        if (!execute(t, m)) { t.held[i] = m; return; } // (still busy)
        t.held.erase(t.held.begin() + i);
    }
    t.c.busy = t.stalled || !t.held.empty();
}
void kz::spu_mfc_command(SpuContext& c, uint32_t word) {
    SpuThread& t = spu_of(c); u32 op = word & 0xFF; SpuMfcParams p = c.mfc;
    if (p.eah) spu_die(t, "MFC command %02X with a 64-bit address", op);
    switch (op) {
    case MFC_GETLLAR: return getllar(t, p.lsa, p.eal);
    case MFC_PUTLLC: return putllc(t, p.lsa, p.eal);
    case MFC_PUTLLUC: return putlluc(t, p.lsa, p.eal);
    case MFC_BARRIER: return; // everything before it has already happened; a stalled list continues after the stall by definition
    }
    if (p.tag > 31) spu_die(t, "MFC command %02X with tag %u", op, p.tag);
    if (u32 f = op & ~7u; (f != MFC_PUT && f != MFC_GET) || (op & 3) == 3) spu_die(t, "MFC command %02X is not supported", op);
    SpuThread::Cmd m{ op, p.lsa, p.eal, p.size, p.tag };
    // Behind a stalled list of the same tag, a fence or barrier waits, and so does everything after it. Commands without
    // either may overtake it, which is also what keeps two lists of one tag from being stalled at the same time.
    if (!t.held.empty() && held_tag(t, m.tag)) {
        bool wait = op & (MFC_BARRIER_FLAG | MFC_FENCE | MFC_LIST), first = true;
        for (auto& h : t.held) if (h.tag == m.tag) { if (!first) wait = true; first = false; }
        if (wait) { t.held.push_back(m); return; }
    }
    if (!execute(t, m)) t.held.push_back(m);
    t.c.busy = t.stalled || !t.held.empty();
}

// ---- events
static void poll_events(SpuThread& t) {
    if ((t.ev_mask & SPU_EV_LOCKLINE) && t.res_ea && res_lost(t)) { t.res_ea = 0; t.ev_status |= SPU_EV_LOCKLINE; }
    if ((t.ev_mask & SPU_EV_DEC) && (s64)(kz_timebase() - t.dec_base) > 0) t.ev_status |= SPU_EV_DEC;
}
// Reservation loss is the only event a program can sleep for: everything else is raised by the program itself or by time.
static u32 wait_event(SpuThread& t) {
#if defined(__APPLE__) && defined(__aarch64__)
    const u64 spin_until = gcm_time_ns() + 50000ull; // ~50 us
#endif
    for (u32 n = 0;; n++) {
        poll_events(t);
        if (u32 e = t.ev_status & t.ev_mask) return e;
#if defined(__APPLE__) && defined(__aarch64__)
        if (gcm_time_ns() < spin_until) { for (int i = 0; i < 32; i++) _mm_pause(); continue; }
#else
        if (n < 256) { for (int i = 0; i < 8; i++) _mm_pause(); continue; }   // about 50 us
#endif
        if (!t.res_ea) {
            if (!(t.ev_mask & SPU_EV_DEC)) spu_die(t, "waits for events %X but holds no reservation", t.ev_mask);
#ifdef __APPLE__
            std::this_thread::yield();
#else
            SwitchToThread();
#endif
            continue;
        }
        // Conditional stores wake the sleeper at once. Plain stores and DMA are only seen when the time is up.
        auto& w = res_word(t.res_ea); u32 v = t.res_ver & ~kResWaiters, want = v | kResWaiters;
        if (w.compare_exchange_strong(v, want) || v == want) line_sleep(t, w, want, n < 1256 ? 1 : 2);
    }
}

// ---- mailboxes. sys_spu_thread_send_event and throw_event travel through the two outbound ones.
static std::mutex mbox_lock; static std::condition_variable mbox_cv;
void spu_mbox_push(SpuThread& t, u32 v) { { std::lock_guard g(mbox_lock); t.in_mbox.push_back(v); } mbox_cv.notify_all(); }
static void interrupt_mbox(SpuThread& t, u32 v) {
    u32 d1 = t.out_mbox; if (!t.out_full) spu_die(t, "interrupt mailbox %08X without data in the outbound mailbox", v);
    t.out_full = false;
    if (v >= 0x80000000) spu_die(t, "event flag request %08X through the interrupt mailbox is not supported", v);
    if (!t.event) spu_die(t, "event %08X sent, but nothing receives events here", v);
    u32 r = t.event(t, v >> 24 & 63, v & 0xFFFFFF, d1);
    if (v < 0x40000000) spu_mbox_push(t, r);               // send_event reports back, throw_event does not
}

// ---- channels
uint32_t kz::spu_rdch(SpuContext& c, uint32_t ch) {
    SpuThread& t = spu_of(c);
    switch (ch) {
    case 0: return wait_event(t);
    case 8: return (u32)(t.dec_base - kz_timebase());
    case 11: return t.ev_mask;
    case 13: return c.int_enabled;
    case 24: {
        if (!t.c.tag_requested) spu_die(t, "tag status read without a request");
        t.c.tag_requested = false; u32 done = t.c.tag_mask & ~t.stalled;
        if (t.c.tag_update == 2 ? done != t.c.tag_mask : t.c.tag_update == 1 && !done && t.c.tag_mask) spu_die(t, "waits for tags %X while lists on %X are stalled", t.c.tag_mask, t.stalled);
        return done; }
    case 25: { if (!t.stall_notify) spu_die(t, "reads list stall status, but no list is stalled"); u32 v = t.stall_notify; t.stall_notify = 0; return v; }
    case 27: if (!t.atomic_ready) spu_die(t, "atomic status read without a command"); t.atomic_ready = false; return t.atomic_status;
    case 29: { std::unique_lock l(mbox_lock); mbox_cv.wait(l, [&] { return !t.in_mbox.empty(); }); u32 v = t.in_mbox.front(); t.in_mbox.erase(t.in_mbox.begin()); return v; }
    }
    spu_die(t, "read of channel %u is not supported", ch);
}
void kz::spu_wrch(SpuContext& c, uint32_t ch, uint32_t v) {
    SpuThread& t = spu_of(c);
    switch (ch) {
    case 1: t.ev_mask = v; if (v & ~(SPU_EV_TAG | SPU_EV_STALL | SPU_EV_DEC | SPU_EV_LOCKLINE)) spu_die(t, "event mask %X is not supported", v); set_pending(t); return;
    case 2: t.ev_status &= ~v; set_pending(t); return;
    case 7: t.dec_base = kz_timebase() + v; return;
    case 22: t.c.tag_mask = v; return;
    case 23: if (v > 2) spu_die(t, "tag update request %X", v); t.c.tag_update = v; t.c.tag_requested = true; return;
    case 26: if (!(t.stalled >> (v & 31) & 1)) spu_die(t, "acknowledges a stall on tag %u, which is not stalled", v); resume(t, v & 31); return;
    case 28: if (t.out_full) spu_die(t, "outbound mailbox overrun"); t.out_mbox = v; t.out_full = true; return;
    case 30: interrupt_mbox(t, v); return;
    case 69: return; // performance monitor bookmark (elf08): has no effect on the program
    }
    spu_die(t, "write of %08X to channel %u is not supported", v, ch);
}
uint32_t kz::spu_rchcnt(SpuContext& c, uint32_t ch) {
    SpuThread& t = spu_of(c);
    switch (ch) {
    case 0: poll_events(t); return (t.ev_status & t.ev_mask) != 0;
    case 21: return 16;
    case 22: case 23: return 1;
    case 24: return t.c.tag_requested && (t.c.tag_update == 0 || !t.c.tag_mask || (t.c.tag_update == 2 ? !(t.c.tag_mask & t.stalled) : (t.c.tag_mask & ~t.stalled) != 0));
    case 25: return t.stall_notify != 0;
    case 27: return t.atomic_ready;
    case 28: return !t.out_full;
    case 29: { std::lock_guard g(mbox_lock); return (u32)t.in_mbox.size(); }
    case 30: return 1;
    }
    spu_die(t, "count of channel %u is not supported", ch);
}

// ---- control
uint32_t kz::spu_stop(SpuContext& c, uint32_t signal, uint32_t pc, uint32_t) {
    SpuThread& t = spu_of(c); if (t.stop) return t.stop(t, signal, pc);
    spu_die(t, "stop %X at %05X", signal, pc);
}
uint32_t kz::spu_halt(SpuContext& c, uint32_t pc) { spu_die(spu_of(c), "halt instruction at %05X: an assertion in the SPU program failed", pc); }
uint32_t kz::spu_extern_branch(SpuContext& c, uint32_t target) {
    SpuThread& t = spu_of(c); if (t.ext) return t.ext(t, target);
    spu_die(t, "branch to %05X, outside the program", target);
}
// The WWS job manager's interrupt handler saves every register it uses, so it runs as a nested program and then goes on.
uint32_t kz::spu_interrupts_enabled(SpuContext& c, uint32_t next) {
    SpuThread& t = spu_of(c); c.srr0 = next; c.int_enabled = 0;
    if (!t.ext) spu_die(t, "interrupt without a handler");
    return t.ext(t, 0);
}

// Only called by SPU code generated with --verify.
void kz::spu_verify_failed(__m128i fast, __m128i exact, uint32_t pc) { alignas(16) u32 a[4], b[4]; _mm_store_si128((__m128i*)a, fast); _mm_store_si128((__m128i*)b, exact); kz_fatal(nullptr, "SPU float run at %05X: %08X %08X %08X %08X, exact %08X %08X %08X %08X", pc, a[3], a[2], a[1], a[0], b[3], b[2], b[1], b[0]); }
// ... and with --count: every 1200 pictures, the float runs that had to be computed again most often, per picture.
void kz::spu_run_again(const char* program, uint32_t pc) {
    static std::mutex m; static std::map<std::pair<const char*, u32>, u64> n; static u64 from = gcm_flips(); std::lock_guard g(m); n[{ program, pc }]++; const u64 f = gcm_flips(); if (f < from + 1200) return;
    std::vector<std::pair<u64, std::pair<const char*, u32>>> v; u64 all = 0; for (auto& [k, c] : n) { v.push_back({ c, k }); all += c; } std::sort(v.rbegin(), v.rend()); std::string t; for (size_t i = 0; i < v.size() && i < 40; i++) { char b[64]; snprintf(b, sizeof b, " %s:%05X %.1f;", v[i].second.first, v[i].second.second, (double)v[i].first / (f - from)); t += b; }
    kz_log("float runs computed again per picture: %.1f in %zu places:%s", (double)all / (f - from), n.size(), t.c_str()); n.clear(); from = f;
}
