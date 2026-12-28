// Native replacements for lv2 system calls and sysPrxForUser. Anything absent here stops the program with its name.
#include "runtime.h"
#include "hle.h"
#include "spu.h"
#include "gcm.h"
#include "services.h"
#ifdef __APPLE__
#include "macos/address_wait.h"
#include <ctime>
#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#pragma comment(lib, "synchronization.lib")
#endif

using Clock = std::chrono::steady_clock;

const char* import_name(u32 nid) {
    static const std::unordered_map<u32, const char*> m = {
#include "nid_names.inc"
    };
    auto i = m.find(nid); return i == m.end() ? nullptr : i->second;
}

// ---- lightweight mutex: the guest structure itself is the lock word {owner, waiters, attribute, recursion, queue, pad}
static constexpr u32 LW_FREE = 0xFFFFFFFF, LW_DEAD = 0xFFFFFFFE;
static std::atomic_ref<u32> lw_word(u32 a, u32 o) { return std::atomic_ref<u32>(*(u32*)P(a + o)); }

static u32 lw_lock(u32 a, u32 me, u64 usec) {
    auto own = lw_word(a, 0); u32 raw = bs(me);
    u32 cur = LW_FREE;
    if (own.compare_exchange_strong(cur, raw, std::memory_order_acquire, std::memory_order_relaxed)) {
        st32(P(a + 12), 1); return OK;
    }
    if (cur == raw) {
        if (!(ld32(P(a + 8)) & 0x10)) return EDEADLK_;
        st32(P(a + 12), ld32(P(a + 12)) + 1); return OK;
    }
    const u64 end = usec ? kz_guest_us() + usec : 0; // the game's clock, as in wait_for
    auto wait = lw_word(a, 4);
    for (int spin = 0;; spin++) {
        cur = LW_FREE;
        if (own.compare_exchange_strong(cur, raw, std::memory_order_acquire, std::memory_order_relaxed)) {
            st32(P(a + 12), 1); return OK;
        }
        if (cur == bs(LW_DEAD)) return EINVAL_;
        if (!ld32(P(a + 8))) { static std::mutex lm; static std::map<u32, int> seen; std::lock_guard lg(lm); if (!seen[a]++) kz_log("lwmutex %08X was never created: lock refused (owner word %08X, lr %08X)", a, bs(cur), (u32)thread_self()->ctx.lr); return ESRCH_; } // never created: lv2 finds no sleep queue and fails. libmixer locks eight such mutexes (0x7A1D68) and ignores the error
        if (spin < 200) { _mm_pause(); continue; }
#ifdef __APPLE__
        const u64 now = usec ? kz_guest_us() : 0;
        if (usec && now >= end) return ETIMEDOUT_;
        wait.fetch_add(1, std::memory_order_seq_cst);
        if (own.load(std::memory_order_seq_cst) == cur)
            kz::darwin::wait_word(P(a), own, cur, usec ? std::min<u64>(end - now, 1000000) : 0);
        wait.fetch_sub(1, std::memory_order_relaxed);
#else
        DWORD ms = INFINITE;
        if (usec) {
            const u64 now = kz_guest_us(); if (now >= end) return ETIMEDOUT_;
            ms = (DWORD)std::max<u64>((end - now) / 1000, 1);
        }
        wait.fetch_add(1); WaitOnAddress(P(a), &cur, 4, ms); wait.fetch_sub(1);
#endif
    }
}
static u32 lw_unlock(u32 a, u32 me) {
    auto own = lw_word(a, 0);
    if (own.load(std::memory_order_relaxed) != bs(me)) return EPERM_;
    u32 n = ld32(P(a + 12)) - 1; st32(P(a + 12), n);
    if (!n) {
        own.store(LW_FREE, std::memory_order_seq_cst);
        if (lw_word(a, 4).load(std::memory_order_seq_cst))
#ifdef __APPLE__
            kz::darwin::wake(P(a));
#else
            WakeByAddressSingle(P(a));
#endif
    }
    return OK;
}
static void sys_lwmutex_create(PPUContext& ctx, u8*) {
    u32 m = A32(0), at = A32(1), proto = ld32(P(at)), rec = ld32(P(at + 4));
    if (rec != 0x10 && rec != 0x20) RET(EINVAL_);
    st32(P(m), LW_FREE); st32(P(m + 4), 0); st32(P(m + 8), proto | rec); st32(P(m + 12), 0); st32(P(m + 16), 0); st32(P(m + 20), 0);
    RET(OK);
}
static void sys_lwmutex_destroy(PPUContext& ctx, u8*) {
    u32 cur = LW_FREE; if (!lw_word(A32(0), 0).compare_exchange_strong(cur, bs(LW_DEAD))) RET(EBUSY_); RET(OK);
}
static void sys_lwmutex_lock(PPUContext& ctx, u8*) { RET(lw_lock(A32(0), thread_self()->id, A(1))); }
static void sys_lwmutex_trylock(PPUContext& ctx, u8*) {
    u32 a = A32(0), me = thread_self()->id, cur = LW_FREE;
    if (lw_word(a, 0).load() == bs(me)) RET(lw_lock(a, me, 0));
    if (!lw_word(a, 0).compare_exchange_strong(cur, bs(me))) RET(EBUSY_);
    st32(P(a + 12), 1); RET(OK);
}
static void sys_lwmutex_unlock(PPUContext& ctx, u8*) { RET(lw_unlock(A32(0), thread_self()->id)); }

// ---- kernel objects
struct Obj { virtual ~Obj() = default; };
struct Mutex : Obj { std::mutex m; std::condition_variable cv; u32 owner = 0, count = 0; bool rec = false; };
struct Cond : Obj { std::shared_ptr<Mutex> mtx; std::condition_variable cv; u64 seq = 0, wake = 0; };
struct Sem : Obj { std::mutex m; std::condition_variable cv; s32 v = 0, max = 0; };
static std::mutex obj_lock;
static std::map<u32, std::shared_ptr<Obj>> objs;
static u32 obj_next = 0x8D000100;
static u32 obj_add(std::shared_ptr<Obj> o) { std::lock_guard g(obj_lock); u32 id = obj_next; obj_next += 0x100; objs[id] = std::move(o); return id; }
template <class T> static std::shared_ptr<T> obj(u32 id) { std::lock_guard g(obj_lock); auto i = objs.find(id); return i == objs.end() ? nullptr : std::dynamic_pointer_cast<T>(i->second); }
template <class T> static u32 obj_del(u32 id) { std::lock_guard g(obj_lock); auto i = objs.find(id); if (i == objs.end() || !dynamic_cast<T*>(i->second.get())) return ESRCH_; objs.erase(i); return OK; }
// Time limits run on the game's clock (kz_guest_us), which stands still while the game is paused from outside (movie_pause.cpp): a limit cannot pass
// during a pause. Outside one the clocks go alike and this is one host wait.
template <class L, class C, class F> static bool wait_for(C& cv, L& l, u64 usec, F f) {
    if (!usec) { cv.wait(l, f); return true; }
    for (const u64 end = kz_guest_us() + usec;;) { const u64 now = kz_guest_us(); if (now >= end) return f(); if (cv.wait_for(l, std::chrono::microseconds(end - now), f)) return true; }
}
static u32 mtx_lock(Mutex& m, u32 me, u64 usec, bool tryit) {
    std::unique_lock l(m.m);
    if (m.owner == me) { if (!m.rec) return EDEADLK_; m.count++; return OK; }
    if (tryit && m.owner) return EBUSY_;
    if (!wait_for(m.cv, l, usec, [&] { return !m.owner; })) return ETIMEDOUT_;
    m.owner = me; m.count = 1; return OK;
}
static u32 mtx_unlock(Mutex& m, u32 me) {
    std::lock_guard l(m.m); if (m.owner != me) return EPERM_;
    if (!--m.count) { m.owner = 0; m.cv.notify_one(); } return OK;
}

// ---- event flags, reader/writer locks, event queues and ports
struct EvFlag : Obj { std::mutex m; std::condition_variable cv; u64 bits = 0; };
struct RwLock : Obj { std::mutex m; std::condition_variable cv; u32 readers = 0, writer = 0; };
struct Event { u64 d[4]; };
struct EvQueue : Obj { std::mutex m; std::condition_variable cv; std::deque<Event> q; u32 cap = 0; bool dead = false; };
struct EvPort : Obj { u64 name = 0; std::mutex m; std::shared_ptr<EvQueue> q; };

// Queues created with a key can be found by it, which is how cellAudio and cellMic are told about them.
static std::map<u64, u32> queue_keys; // guarded by obj_lock
u32 event_queue_by_key(u64 key) { std::lock_guard g(obj_lock); auto i = queue_keys.find(key); return i == queue_keys.end() ? 0 : i->second; }
u32 event_queue_push(u32 id, u64 source, u64 d1, u64 d2, u64 d3) { // events of SPU threads (spurs.cpp)
    auto q = obj<EvQueue>(id); if (!q) return ESRCH_; std::lock_guard l(q->m);
    if (q->q.size() >= q->cap) return EBUSY_; q->q.push_back({ { source, d1, d2, d3 } }); q->cv.notify_one(); return OK;
}
static bool ef_match(u64 v, u64 want, u32 mode) { return (mode & 1) ? (v & want) == want : (v & want) != 0; } // 1 AND, 2 OR
static void ef_take(EvFlag& f, u64 want, u32 mode) { if (mode & 0x10) f.bits &= ~want; else if (mode & 0x20) f.bits = 0; }
static u32 ef_wait(u32 id, u64 want, u32 mode, u32 out, u64 usec, bool tryit) {
    auto f = obj<EvFlag>(id); if (!f) return ESRCH_;
    std::unique_lock l(f->m);
    bool ok = ef_match(f->bits, want, mode);
    if (!ok && !tryit) ok = wait_for(f->cv, l, usec, [&] { return ef_match(f->bits, want, mode); });
    if (out) st64(P(out), f->bits);
    if (!ok) return tryit ? EBUSY_ : ETIMEDOUT_;
    ef_take(*f, want, mode); return OK;
}

struct Container : Obj { u32 size = 0; ~Container() override { mem_charge(-(s64)size); } };

// ---- timers: post {name, data1, data2, time} to an event queue
struct Timer : Obj {
    std::mutex m; std::condition_variable cv; std::shared_ptr<EvQueue> q; u64 name = 0, d1 = 0, d2 = 0, gen = 0; bool run = false;
};
static u64 now_us() { return kz_guest_us(); }
static u32 timer_start(const std::shared_ptr<Timer>& t, u64 base, u64 period) { // base: first expiry in system time, 0 = one period from now
    std::unique_lock l(t->m); if (t->run) return EBUSY_; if (!t->q) return 0x8001001E; if (!base && !period) return EINVAL_;
    t->run = true; u64 g = ++t->gen, at = base ? base : now_us() + period;
    std::thread([t, g, at, period]() mutable {
        std::unique_lock l(t->m);
        for (;;) {
            for (;;) { const u64 now = kz_guest_us(); if (now >= at) break; if (t->cv.wait_for(l, std::chrono::microseconds(at - now), [&] { return !t->run || t->gen != g; })) return; } // `at` is the game's time
            if (!t->run || t->gen != g) return;
            if (auto q = t->q) { std::lock_guard ql(q->m); if (q->q.size() < q->cap) { q->q.push_back({ { t->name, t->d1, t->d2, at } }); q->cv.notify_one(); } }
            if (!period) { t->run = false; return; }
            at += period;
        }
    }).detach();
    return OK;
}

// ---- shared memory objects. One may be mapped at several addresses; the engine maps a ring of 64 KB blocks read-only and writable side by side (0x72060).
struct Shm : Obj { u32 size = 0, maps = 0; void* sec = nullptr; ~Shm() override { if (sec) section_close(sec); mem_charge(-(s64)size); } };
static std::mutex map_lock;
static std::map<u32, u32> areas;                     // reserved address ranges
static std::map<u32, std::shared_ptr<Shm>> mapped; static std::map<Shm*, u32> shm_ids;
static u32 shm_create(u32 size, u64 flags, u32 out) {
    u32 page = (flags & 0xF00) == 0x200 ? 0x10000 : 0x100000;
    if (!size || size % page) return EALIGN_;
    if (!mem_charge(size)) return ENOMEM_;
    auto s = std::make_shared<Shm>(); s->size = size; s->sec = section_create(size); if (!s->sec) return ENOMEM_; u32 id = obj_add(s); { std::lock_guard g(map_lock); shm_ids[s.get()] = id; } st32(P(out), id); return OK;
}
static u32 shm_map_locked(u32 id, u32 addr, u64 flags) {
    auto s = obj<Shm>(id); if (!s) return ESRCH_; u32 prot = (u32)flags & 0xC0000; if (prot == 0xC0000) return EINVAL_; // 0x80000 read only, 0x40000 read and write
    if (!section_map(s->sec, addr, s->size, prot == 0x80000)) return EBUSY_;
    s->maps++; mapped[addr] = s; return OK;
}
static u32 shm_unmap(u32 addr, u32 out) {
    std::lock_guard g(map_lock); auto i = mapped.find(addr); if (i == mapped.end()) return EINVAL_;
    auto s = i->second; rsx_discard(addr, s->size); section_unmap(addr, s->size); s->maps--; if (out) st32(P(out), shm_ids[s.get()]); mapped.erase(i); return OK;
}
static u32 shm_free(u32 id) { std::lock_guard g(map_lock); auto s = obj<Shm>(id); if (!s) return ESRCH_; if (s->maps) return EBUSY_; shm_ids.erase(s.get()); return obj_del<Shm>(id); }
static void sys_mmapper_allocate_memory(PPUContext& ctx, u8*) { RET(shm_create(A32(0), A(1), A32(2))); }
static void sys_mmapper_map_memory(PPUContext& ctx, u8*) { std::lock_guard g(map_lock); RET(shm_map_locked(A32(1), A32(0), A(2))); }
static void sys_mmapper_unmap_memory(PPUContext& ctx, u8*) { RET(shm_unmap(A32(0), A32(1))); }
static void sys_mmapper_free_memory(PPUContext& ctx, u8*) { RET(shm_free(A32(0))); }

// ---- lightweight condition variables: {mutex*, queue id}
static void sys_lwcond_create(PPUContext& ctx, u8*) {
    auto m = std::make_shared<Mutex>(); auto c = std::make_shared<Cond>(); c->mtx = m; // host mutex guards only the wait counters
    st32(P(A(0)), A32(1)); st32(P(A(0) + 4), obj_add(c)); RET(OK);
}
static void sys_lwcond_destroy(PPUContext& ctx, u8*) { RET(obj_del<Cond>(ld32(P(A(0) + 4)))); }
static void lwcond_wake(PPUContext& ctx, bool all) {
    auto c = obj<Cond>(ld32(P(A(0) + 4))); if (!c) RET(ESRCH_);
    { std::lock_guard l(c->mtx->m); if (all) c->wake = c->seq; else if (c->wake < c->seq) c->wake++; } c->cv.notify_all(); RET(OK);
}
static void sys_lwcond_signal(PPUContext& ctx, u8*) { lwcond_wake(ctx, false); }
static void sys_lwcond_signal_all(PPUContext& ctx, u8*) { lwcond_wake(ctx, true); }
static void sys_lwcond_wait(PPUContext& ctx, u8*) {
    u32 lw = ld32(P(A(0))), me = thread_self()->id; auto c = obj<Cond>(ld32(P(A(0) + 4))); if (!c) RET(ESRCH_);
    if (lw_word(lw, 0).load() != bs(me)) RET(EPERM_);
    u32 depth = ld32(P(lw + 12)); bool ok;
    { std::unique_lock l(c->mtx->m); u64 mine = c->seq++; st32(P(lw + 12), 1); lw_unlock(lw, me); ok = wait_for(c->cv, l, A(1), [&] { return c->wake > mine; }); }
    lw_lock(lw, me, 0); st32(P(lw + 12), depth); RET(ok ? OK : ETIMEDOUT_);
}

// ---- sysPrxForUser: threads and process
static void sys_initialize_tls(PPUContext& ctx, u8*) { // (thread id, image, file size, memory size)
    if (ctx.r[13]) return;
    tls_configure(A32(1), A32(2), A32(3)); ctx.r[13] = tls_create();
}
static void sys_ppu_thread_create(PPUContext& ctx, u8*) { // (id*, entry, arg, prio, stack size, flags, name)
    const char* n = A32(6) ? (const char*)P(A(6)) : "";
    GuestThread* t = thread_new(A32(1), A(2), (s32)A32(3), A32(4), n, A(5) & 1);
    st64(P(A(0)), t->id); kz_log("thread %u created: %s", t->id, n); thread_start(t); RET(OK);
}
static void sys_ppu_thread_exit(PPUContext& ctx, u8*) { thread_exit(A(0)); }
static void sys_ppu_thread_get_id(PPUContext& ctx, u8*) { st64(P(A(0)), thread_self()->id); RET(OK); }
static void sys_ppu_thread_once(PPUContext& ctx, u8*) { // (once control*, init function)
    static std::recursive_mutex m; std::lock_guard g(m);
    u32 c = A32(0); if (ld32(P(c)) == 0) { u32 f = A32(1); guest_call(ctx, f); st32(P(c), 1); }
}
static void sys_time_get_system_time(PPUContext& ctx, u8*) {
    ctx.r[3] = kz_guest_us();
}
static void sys_process_exit(PPUContext& ctx, u8*) {
    kz_log("guest process exit, status %d", (s32)A32(0)); fflush(nullptr);
#ifdef __APPLE__
    std::_Exit(A32(0) ? 4 : 0);
#else
    TerminateProcess(GetCurrentProcess(), A32(0) ? 4 : 0);
#endif
}

// ---- cellSync mutex: a ticket lock {u16 now serving, u16 next ticket}, also taken by SPU code through the same word
static void cellSyncMutexInitialize(PPUContext& ctx, u8*) { if (!A32(0)) RET(0x80410104); if (A32(0) & 3) RET(0x80410110); st32(P(A(0)), 0); RET(OK); }
static void cellSyncMutexLock(PPUContext& ctx, u8*) {
    u32 a = A32(0); if (!a) RET(0x80410104); if (a & 3) RET(0x80410110);
    auto w = lw_word(a, 0); u32 cur = w.load(), next;
    do { u32 v = bs(cur); next = bs((v & 0xFFFF0000) | ((v + 1) & 0xFFFF)); } while (!guest_cas32(a, cur, next)); // SPU code may hold a reservation on the line
    u32 ticket = bs(cur) & 0xFFFF;
    for (int i = 0; bs(w.load()) >> 16 != ticket; i++) { if (i < 1000) _mm_pause(); else std::this_thread::yield(); }
    RET(OK);
}
static void cellSyncMutexTryLock(PPUContext& ctx, u8*) {
    u32 a = A32(0); if (!a) RET(0x80410104); if (a & 3) RET(0x80410110);
    auto w = lw_word(a, 0); u32 cur = w.load();
    for (;;) { u32 v = bs(cur); if (v >> 16 != (v & 0xFFFF)) RET(0x8041010A); if (guest_cas32(a, cur, bs((v & 0xFFFF0000) | ((v + 1) & 0xFFFF)))) RET(OK); }
}
static void cellSyncMutexUnlock(PPUContext& ctx, u8*) {
    u32 a = A32(0); if (!a) RET(0x80410104); if (a & 3) RET(0x80410110);
    auto w = lw_word(a, 0); u32 cur = w.load(); while (!guest_cas32(a, cur, bs(bs(cur) + 0x10000))) {} RET(OK);
}

// ---- cellSysmodule: library code is native and always present, so loading is bookkeeping
static std::mutex mod_lock; static std::map<u32, int> modules;
static void cellSysmoduleSetMemcontainer(PPUContext& ctx, u8*) { RET(OK); }
static void cellSysmoduleInitialize(PPUContext& ctx, u8*) { RET(OK); }
static void cellSysmoduleFinalize(PPUContext& ctx, u8*) { RET(OK); }
static void cellSysmoduleLoadModule(PPUContext& ctx, u8*) { std::lock_guard g(mod_lock); modules[A32(0)]++; kz_log("module %04X loaded", A32(0)); RET(OK); }
static void cellSysmoduleUnloadModule(PPUContext& ctx, u8*) { std::lock_guard g(mod_lock); auto i = modules.find(A32(0)); if (i == modules.end()) RET(0x80012002); if (!--i->second) modules.erase(i); RET(OK); }
static void cellSysmoduleIsLoaded(PPUContext& ctx, u8*) { std::lock_guard g(mod_lock); RET(modules.count(A32(0)) ? OK : 0x80012002); }

static std::unordered_map<std::string_view, ImportFn>& registry() { static std::unordered_map<std::string_view, ImportFn> m; return m; }
void import_register(const char* name, ImportFn fn) { if (!registry().emplace(name, fn).second) kz_fatal(nullptr, "%s is defined twice", name); }
ImportFn import_lookup(const char* name) {
    if (auto r = registry().find(name); r != registry().end()) return r->second;
#define E(n) { #n, n }
    static const std::unordered_map<std::string_view, ImportFn> m = {
        E(sys_lwmutex_create), E(sys_lwmutex_destroy), E(sys_lwmutex_lock), E(sys_lwmutex_trylock), E(sys_lwmutex_unlock),
        E(sys_initialize_tls), E(sys_ppu_thread_create), E(sys_ppu_thread_exit), E(sys_ppu_thread_get_id), E(sys_ppu_thread_once),
        E(sys_time_get_system_time), E(sys_process_exit),
        E(sys_mmapper_allocate_memory), E(sys_mmapper_map_memory), E(sys_mmapper_unmap_memory), E(sys_mmapper_free_memory),
        E(cellSyncMutexInitialize), E(cellSyncMutexLock), E(cellSyncMutexTryLock), E(cellSyncMutexUnlock),
        E(cellSysmoduleInitialize), E(cellSysmoduleSetMemcontainer), E(cellSysmoduleFinalize), E(cellSysmoduleLoadModule), E(cellSysmoduleUnloadModule), E(cellSysmoduleIsLoaded),
        E(sys_lwcond_create), E(sys_lwcond_destroy), E(sys_lwcond_signal), E(sys_lwcond_signal_all), E(sys_lwcond_wait),
    };
#undef E
    auto i = m.find(name); return i == m.end() ? nullptr : i->second;
}

// ---- lv2 system calls
bool syscall_dispatch(PPUContext& ctx, u8* base, u32 n) {
    u32 me = thread_self()->id;
    auto ret = [&](u32 v) { ctx.r[3] = (u64)(s64)(s32)v; return true; };
    switch (n) {
    case 1: return ret(1);                                                    // process_getpid
    case 22: sys_process_exit(ctx, base); return true;
    case 41: thread_exit(A(0));
    case 43: std::this_thread::yield(); return ret(OK);
    case 49: { GuestThread* t = thread_self(); st32(P(A(0)), t->stack); st32(P(A(0) + 4), t->stack_size); return ret(OK); } // ppu_thread_get_stack_information
#ifdef __APPLE__
    case 44: {
        GuestThread* t = thread_find(A(0));
        const u32 result = thread_join(t);
        if (!result && A32(1)) st64(P(A(1)), t->exit_code);
        return ret(result); }
    case 45: return ret(thread_detach(thread_find(A(0))));
#else
    case 44: { // ppu_thread_join(id, status*)
        GuestThread* t = thread_find(A(0)); if (!t) return ret(ESRCH_); if (!t->joinable) return ret(EINVAL_); if (t == thread_self()) return ret(EDEADLK_);
        WaitForSingleObject(t->handle, INFINITE); t->joinable = false; if (A32(1)) st64(P(A(1)), t->exit_code); return ret(OK); }
    case 45: { GuestThread* t = thread_find(A(0)); if (!t) return ret(ESRCH_); t->joinable = false; return ret(OK); }
#endif
    case 47: { GuestThread* t = thread_find(A(0)); if (!t) return ret(ESRCH_); const s32 p = (s32)A32(1); t->prio = p;
#ifdef __APPLE__
        if (t == thread_self() && p < 1001) thread_critical();
#endif
        return ret(OK); }
    case 48: { GuestThread* t = thread_find(A(0)); if (!t) return ret(ESRCH_); st32(P(A(1)), (u32)t->prio); return ret(OK); }
    case 82: { auto f = std::make_shared<EvFlag>(); f->bits = A(2); st32(P(A(0)), obj_add(f)); return ret(OK); } // event_flag_create(id*, attr*, init)
    case 83: return ret(obj_del<EvFlag>(A32(0)));
    case 85: return ret(ef_wait(A32(0), A(1), A32(2), A32(3), A(4), false));
    case 86: return ret(ef_wait(A32(0), A(1), A32(2), A32(3), 0, true));
    case 87: { auto f = obj<EvFlag>(A32(0)); if (!f) return ret(ESRCH_); std::lock_guard l(f->m); f->bits |= A(1); f->cv.notify_all(); return ret(OK); }
    case 118: { auto f = obj<EvFlag>(A32(0)); if (!f) return ret(ESRCH_); std::lock_guard l(f->m); f->bits &= A(1); return ret(OK); }
    case 139: { auto f = obj<EvFlag>(A32(0)); if (!f) return ret(ESRCH_); std::lock_guard l(f->m); st64(P(A(1)), f->bits); return ret(OK); }
    case 120: st32(P(A(0)), obj_add(std::make_shared<RwLock>())); return ret(OK);
    case 121: return ret(obj_del<RwLock>(A32(0)));
    case 122: case 123: { auto r = obj<RwLock>(A32(0)); if (!r) return ret(ESRCH_); std::unique_lock l(r->m); auto f = [&] { return !r->writer; };
        if (n == 123 ? !f() : !wait_for(r->cv, l, A(1), f)) return ret(n == 123 ? EBUSY_ : ETIMEDOUT_); r->readers++; return ret(OK); }
    case 124: { auto r = obj<RwLock>(A32(0)); if (!r) return ret(ESRCH_); std::lock_guard l(r->m); if (!r->readers) return ret(EPERM_); r->readers--; r->cv.notify_all(); return ret(OK); }
    case 125: case 126: { auto r = obj<RwLock>(A32(0)); if (!r) return ret(ESRCH_); std::unique_lock l(r->m); if (r->writer == me) return ret(EDEADLK_); auto f = [&] { return !r->writer && !r->readers; };
        if (n == 126 ? !f() : !wait_for(r->cv, l, A(1), f)) return ret(n == 126 ? EBUSY_ : ETIMEDOUT_); r->writer = me; return ret(OK); }
    case 127: { auto r = obj<RwLock>(A32(0)); if (!r) return ret(ESRCH_); std::lock_guard l(r->m); if (r->writer != me) return ret(EPERM_); r->writer = 0; r->cv.notify_all(); return ret(OK); }
    case 128: { auto q = std::make_shared<EvQueue>(); q->cap = A32(3); if (!q->cap || q->cap > 127) return ret(EINVAL_);
        if (A(2) && event_queue_by_key(A(2))) return ret(0x80010014); u32 id = obj_add(q); if (A(2)) { std::lock_guard g(obj_lock); queue_keys[A(2)] = id; } st32(P(A(0)), id); return ret(OK); } // EEXIST // event_queue_create(id*, attr*, key, size)
    case 129: { auto q = obj<EvQueue>(A32(0)); if (!q) return ret(ESRCH_); { std::lock_guard l(q->m); q->dead = true; } q->cv.notify_all();
        { std::lock_guard g(obj_lock); for (auto i = queue_keys.begin(); i != queue_keys.end();) i = i->second == A32(0) ? queue_keys.erase(i) : std::next(i); } return ret(obj_del<EvQueue>(A32(0))); }
    case 130: { // event_queue_receive: the event comes back in r4..r7
        auto q = obj<EvQueue>(A32(0)); if (!q) return ret(ESRCH_); std::unique_lock l(q->m);
        if (!wait_for(q->cv, l, A(2), [&] { return q->dead || !q->q.empty(); })) return ret(ETIMEDOUT_);
        if (q->q.empty()) return ret(0x80010013); // ECANCELED: destroyed while waiting
        Event e = q->q.front(); q->q.pop_front(); for (int i = 0; i < 4; i++) ctx.r[4 + i] = e.d[i]; return ret(OK); }
    case 131: { // event_queue_tryreceive(id, events*, capacity, count*)
        auto q = obj<EvQueue>(A32(0)); if (!q) return ret(ESRCH_); std::lock_guard l(q->m); u32 k = 0, cap = A32(2), o = A32(1);
        for (; k < cap && !q->q.empty(); k++, q->q.pop_front()) for (int i = 0; i < 4; i++) st64(P(o + k * 32 + i * 8), q->q.front().d[i]);
        st32(P(A(3)), k); return ret(OK); }
    case 70: st32(P(A(0)), obj_add(std::make_shared<Timer>())); return ret(OK);
    case 71: { auto t = obj<Timer>(A32(0)); if (!t) return ret(ESRCH_); { std::lock_guard l(t->m); t->run = false; } t->cv.notify_all(); return ret(obj_del<Timer>(A32(0))); }
    case 73: { auto t = obj<Timer>(A32(0)); return ret(t ? timer_start(t, A(1), A(2)) : ESRCH_); }
    case 74: { auto t = obj<Timer>(A32(0)); if (!t) return ret(ESRCH_); { std::lock_guard l(t->m); t->run = false; } t->cv.notify_all(); return ret(OK); }
    case 75: { auto t = obj<Timer>(A32(0)); auto q = obj<EvQueue>(A32(1)); if (!t || !q) return ret(ESRCH_); std::lock_guard l(t->m); if (t->q) return ret(0x8001001D); t->q = q; t->name = A(2) ? A(2) : A32(0); t->d1 = A(3); t->d2 = A(4); return ret(OK); }
    case 76: { auto t = obj<Timer>(A32(0)); if (!t) return ret(ESRCH_); { std::lock_guard l(t->m); if (!t->q) return ret(0x8001001E); t->run = false; t->q = nullptr; } t->cv.notify_all(); return ret(OK); }
    // raw file calls share the cellFs implementation; only open has an extra mode argument
    case 801: ctx.r[6] = A(4); ctx.r[7] = A(5); import_lookup("cellFsOpen")(ctx, base); return true;
    case 802: import_lookup("cellFsRead")(ctx, base); return true;
    case 803: import_lookup("cellFsWrite")(ctx, base); return true;
    case 804: import_lookup("cellFsClose")(ctx, base); return true;
    case 808: import_lookup("cellFsStat")(ctx, base); return true;
    case 812: fs_rename(ctx); return true;
    case 814: import_lookup("cellFsUnlink")(ctx, base); return true;
    case 818: import_lookup("cellFsLseek")(ctx, base); return true;
    case 133: { auto q = obj<EvQueue>(A32(0)); if (!q) return ret(ESRCH_); std::lock_guard l(q->m); q->q.clear(); return ret(OK); }
    case 134: { auto p = std::make_shared<EvPort>(); p->name = A(2); u32 id = obj_add(p); if (!p->name) p->name = id; st32(P(A(0)), id); return ret(OK); } // event_port_create(id*, type, name)
    case 135: return ret(obj_del<EvPort>(A32(0)));
    case 136: { auto p = obj<EvPort>(A32(0)); auto q = obj<EvQueue>(A32(1)); if (!p || !q) return ret(ESRCH_); std::lock_guard l(p->m); if (p->q) return ret(0x8001001D); p->q = q; return ret(OK); } // EISCONN
    case 137: { auto p = obj<EvPort>(A32(0)); if (!p) return ret(ESRCH_); std::lock_guard l(p->m); if (!p->q) return ret(0x8001001E); p->q = nullptr; return ret(OK); } // ENOTCONN
    case 138: { auto p = obj<EvPort>(A32(0)); if (!p) return ret(ESRCH_); std::shared_ptr<EvQueue> q; { std::lock_guard l(p->m); q = p->q; } if (!q) return ret(0x8001001E);
        std::lock_guard l(q->m); if (q->q.size() >= q->cap) return ret(EBUSY_); q->q.push_back({ { p->name, A(1), A(2), A(3) } }); q->cv.notify_one(); return ret(OK); }
    case 169: kz_log("spu_initialize: %u SPUs, %u raw", A32(0), A32(1)); if (A32(1)) kz_fatal(&ctx, "raw SPUs are not supported"); return ret(OK);
    case 330: { // mmapper_allocate_address(size, flags, alignment, address*)
        std::lock_guard g(map_lock); u32 sz = A32(0), al = std::max(A32(2), 0x10000000u); if (!sz || sz & 0xFFFFFFF) return ret(EALIGN_); u64 at = 0x30000000;
        for (auto& [a, z] : areas) { at = (at + al - 1) & ~(u64)(al - 1); if (at + sz <= a) break; at = (u64)a + z; }
        at = (at + al - 1) & ~(u64)(al - 1); if (at + sz > 0xC0000000) return ret(ENOMEM_); areas[(u32)at] = sz; st32(P(A(3)), (u32)at); return ret(OK); }
    case 331: { std::lock_guard g(map_lock); return ret(areas.erase(A32(0)) ? OK : EINVAL_); }
    case 332: return ret(shm_create(A32(1), A(2), A32(3)));                    // mmapper_allocate_shared_memory(key, size, flags, id*)
    case 329: return ret(shm_free(A32(0)));
    case 334: { std::lock_guard g(map_lock); return ret(shm_map_locked(A32(1), A32(0), A(2))); }
    case 335: return ret(shm_unmap(A32(0), A32(1)));
    case 337: { // mmapper_search_and_map(start, id, flags, address*)
        std::lock_guard g(map_lock); auto ar = areas.upper_bound(A32(0)); if (ar == areas.begin()) return ret(EINVAL_); --ar; auto s = obj<Shm>(A32(1)); if (!s) return ret(ESRCH_);
        for (u64 a = ar->first; a + s->size <= (u64)ar->first + ar->second; a += 0x100000) { u32 e = shm_map_locked(A32(1), (u32)a, A(2)); if (e == EBUSY_) continue; if (!e) st32(P(A(3)), (u32)a); return ret(e); }
        return ret(ENOMEM_); }
    case 90: { // semaphore_create(id*, attr*, initial, max)
        auto s = std::make_shared<Sem>(); s->v = (s32)A32(2); s->max = (s32)A32(3); if (s->max <= 0 || s->v < 0 || s->v > s->max) return ret(EINVAL_);
        st32(P(A(0)), obj_add(s)); return ret(OK); }
    case 91: return ret(obj_del<Sem>(A32(0)));
    case 92: { auto s = obj<Sem>(A32(0)); if (!s) return ret(ESRCH_); std::unique_lock l(s->m); if (!wait_for(s->cv, l, A(1), [&] { return s->v > 0; })) return ret(ETIMEDOUT_); s->v--; return ret(OK); }
    case 93: { auto s = obj<Sem>(A32(0)); if (!s) return ret(ESRCH_); std::lock_guard l(s->m); if (s->v <= 0) return ret(EBUSY_); s->v--; return ret(OK); }
    case 94: { auto s = obj<Sem>(A32(0)); if (!s) return ret(ESRCH_); s32 k = (s32)A32(1); if (k <= 0) return ret(EINVAL_); std::lock_guard l(s->m); if (s->v + (s64)k > s->max) return ret(EBUSY_); s->v += k; s->cv.notify_all(); return ret(OK); }
    case 114: { auto s = obj<Sem>(A32(0)); if (!s) return ret(ESRCH_); std::lock_guard l(s->m); st32(P(A(1)), (u32)s->v); return ret(OK); }
    case 100: { // mutex_create(id*, attr*): attr {protocol, recursive, ...}
        auto m = std::make_shared<Mutex>(); m->rec = ld32(P(A(1) + 4)) == 0x10; st32(P(A(0)), obj_add(m)); return ret(OK); }
    case 101: return ret(obj_del<Mutex>(A32(0)));
    case 102: { auto m = obj<Mutex>(A32(0)); return ret(m ? mtx_lock(*m, me, A(1), false) : ESRCH_); }
    case 103: { auto m = obj<Mutex>(A32(0)); return ret(m ? mtx_lock(*m, me, 0, true) : ESRCH_); }
    case 104: { auto m = obj<Mutex>(A32(0)); return ret(m ? mtx_unlock(*m, me) : ESRCH_); }
    case 105: { auto m = obj<Mutex>(A32(1)); if (!m) return ret(ESRCH_); auto c = std::make_shared<Cond>(); c->mtx = m; st32(P(A(0)), obj_add(c)); return ret(OK); }
    case 106: return ret(obj_del<Cond>(A32(0)));
    case 107: { // cond_wait: release the mutex, wait for a signal issued after this point, take it back
        auto c = obj<Cond>(A32(0)); if (!c) return ret(ESRCH_); Mutex& m = *c->mtx; std::unique_lock l(m.m);
        if (m.owner != me) return ret(EPERM_);
        u32 depth = m.count; u64 mine = c->seq++; m.owner = 0; m.count = 0; m.cv.notify_one();
        bool ok = wait_for(c->cv, l, A(1), [&] { return c->wake > mine; });
        m.cv.wait(l, [&] { return !m.owner; }); m.owner = me; m.count = depth; return ret(ok ? OK : ETIMEDOUT_); }
    case 108: case 109: { auto c = obj<Cond>(A32(0)); if (!c) return ret(ESRCH_); std::lock_guard l(c->mtx->m); if (n == 109) c->wake = c->seq; else if (c->wake < c->seq) c->wake++; c->cv.notify_all(); return ret(OK); }
    case 141: game_sleep(ctx); return ret(OK);
    case 142: std::this_thread::sleep_for(std::chrono::seconds(A32(0))); return ret(OK);
    case 144: { // time_get_timezone(minutes east of UTC*, summer time minutes*)
#ifdef __APPLE__
        const auto now = std::time(nullptr);
        std::tm local{};
        if (!localtime_r(&now, &local)) return ret(EINVAL_);
        const auto offset = local.tm_gmtoff;
        local.tm_isdst = 0;
        const auto standard = std::mktime(&local);
        const auto dst = standard == -1 ? 0 : standard - now;
        st32(P(A(0)), u32((offset - dst) / 60)); st32(P(A(1)), u32(dst / 60)); return ret(OK); }
#else
        TIME_ZONE_INFORMATION z; DWORD k = GetTimeZoneInformation(&z); st32(P(A(0)), (u32)-z.Bias); st32(P(A(1)), k == TIME_ZONE_ID_DAYLIGHT ? (u32)-z.DaylightBias : 0); return ret(OK); }
#endif
    case 145: { // time_get_current_time(sec*, nsec*)
        auto t = std::chrono::system_clock::now().time_since_epoch(); u64 ns = (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(t).count();
        st64(P(A(0)), ns / 1000000000); st64(P(A(1)), ns % 1000000000); return ret(OK); }
    case 147: ctx.r[3] = 79800000; return true;                               // time_get_timebase_frequency
    case 348: { // memory_allocate(size, page flags, address*)
        u32 sz = A32(0); u64 fl = A(1); u32 pg = fl == 0x200 ? 0x10000 : 0x100000; if (!sz || sz % pg) return ret(EALIGN_);
        u32 a = mem_alloc(sz, pg); if (!a) return ret(ENOMEM_); st32(P(A(2)), a); kz_log("memory_allocate %u KB -> %08X", sz / 1024, a); return ret(OK); }
    case 349: return ret(mem_free(A32(0)) ? OK : EINVAL_);
    case 352: { u32 t, a; mem_info(t, a); st32(P(A(0)), t); st32(P(A(0) + 4), a); return ret(OK); }
    case 341: { // memory_container_create(id*, size): takes its size out of the game's budget at once. The game hands containers only to libraries, which are native here
        u32 sz = A32(1); if (sz < 0x100000) return ret(ENOMEM_); sz &= ~0xFFFFFu; if (!mem_charge(sz)) return ret(ENOMEM_); auto c = std::make_shared<Container>(); c->size = sz; st32(P(A(0)), obj_add(c)); return ret(OK); }
    case 342: return ret(obj_del<Container>(A32(0)));
    case 351: { // memory_get_page_attribute(address, {u64 attribute, u64 access, u32 page size, u32 pad}*)
#ifdef __APPLE__
        if (!mem_readable(A32(0))) return ret(EINVAL_);
#else
        MEMORY_BASIC_INFORMATION m; if (!VirtualQuery(P(A(0)), &m, sizeof m) || m.State != MEM_COMMIT) return ret(EINVAL_);
#endif
        u32 o = A32(1); st64(P(o), 0x40000); st64(P(o + 8), 0xF); st32(P(o + 16), 0x10000); st32(P(o + 20), 0); return ret(OK); } // read/write, open to PPU and SPU
    case 402: if (A32(3)) st32(P(A(3)), 0); return ret(OK);                   // tty_read: no console input
#ifndef KZ_HEADLESS
    case 872: return ret(system_psid(A32(0)));                               // ss_get_open_psid
#endif
    case 403: { // tty_write(channel, buffer, length, written*)
        fwrite(P(A(1)), 1, A32(2), stdout); fflush(stdout); if (A32(3)) st32(P(A(3)), A32(2)); return ret(OK); }
    }
    return spu_syscall(ctx, n);
}
