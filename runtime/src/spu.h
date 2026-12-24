// One SPU as the recompiled code sees it: local store, channels, MFC. Which programs run on it is decided elsewhere (spurs.cpp).
#pragma once
#include "runtime.h"
#include <kz/reservation.h>
#include <kz/spu_context.h>
#include <vector>

constexpr u32 SPU_EV_TAG = 1, SPU_EV_STALL = 2, SPU_EV_DEC = 0x20, SPU_EV_LOCKLINE = 0x400;

struct SpuThread {
    kz::SpuContext c;
    u8* ls = nullptr;
    const char* name = "";                                 // program or task, for messages
    u32 id = 0;                                            // lv2 SPU thread id
    u64 iterations = 0;

    // reservation
    u32 res_ea = 0, res_ver = 0;                           // res_ea 0 = none
    alignas(64) u8 res_data[128];
    u32 atomic_status = 0; bool atomic_ready = false;
    u32 spin_ea = 0, spin_ver = 0, spin_count = 0;         // repeated GETLLAR of an unchanged line

    // MFC tag groups and list stalls
    struct Cmd { u32 op, lsa, eal, size, tag; };
    u32 stalled = 0, stall_notify = 0;                     // tags with a stalled list; those not yet read from channel 25
    std::vector<Cmd> held;                                 // rest of stalled lists and commands ordered behind them

    u32 ev_status = 0, ev_mask = 0;
    u64 dec_base = 0;                                      // timebase at which the decrementer reads zero
    std::vector<u32> in_mbox; u32 out_mbox = 0; bool out_full = false; // in_mbox is guarded by mbox_lock in spu.cpp

    // Supplied by the scheduler.
    u32 (*ext)(SpuThread&, u32 target) = nullptr;          // spu_extern_branch
    u32 (*stop)(SpuThread&, u32 signal, u32 pc) = nullptr; // returns the next pc or kSpuExit; nullptr: every stop is fatal
    u32 (*event)(SpuThread&, u32 port, u32 d0, u32 d1) = nullptr; // sends an event through an SPU port, returns the lv2 result
    void (*line_stored)(SpuThread&, u32 line) = nullptr;   // after a conditional store to watch_line
    u32 watch_line = 0; const u8* wrote = nullptr;          // what that store put there (null: not a conditional store); res_data is what was there before
    void* owner = nullptr;
};

SpuThread* spu_new(const char* name);                      // allocates local store; zeroed
void spu_delete(SpuThread* t);
void spu_reset(SpuThread& t);                              // registers, channels, reservation; not local store
void spu_mbox_push(SpuThread& t, u32 v);                   // sys_spu_thread_write_spu_mb
void spu_bind(SpuThread* t);                               // the SPU this host thread runs, for crash reports
[[noreturn]] void spu_die(SpuThread& t, const char* fmt, ...);

inline SpuThread& spu_of(kz::SpuContext& c) { return *(SpuThread*)c.user; }
inline u32 ls32(const SpuThread& t, u32 a) { return ld32(t.ls + a); }
inline void ls_w32(SpuThread& t, u32 a, u32 v) { st32(t.ls + a, v); }

// ---- guest lines, for native code that shares structures with SPU programs
// Runs f(line pointer) with conditional stores to the line excluded; f returns false if it changed nothing.
template <class F> inline bool line_update(u32 ea, F f) {
    auto& w = kz::res_word(ea); u32 v = kz::res_lock(w);
    bool changed = f(g_mem + (ea & ~127u)); kz::res_unlock(w, v, changed); return changed;
}
// Consistent copy of a line with respect to conditional stores. Returns its version.
u32 line_read(u32 ea, void* out);
// Atomic operation on one guest word that conditional stores must not miss. expect and value are in guest byte order.
inline bool guest_cas32(u32 ea, u32& expect, u32 value) {
    auto& w = kz::res_word(ea); u32 v = kz::res_lock(w);
    bool ok = std::atomic_ref<u32>(*(u32*)(g_mem + ea)).compare_exchange_strong(expect, value); kz::res_unlock(w, v, ok); return ok;
}
// Provided by imports.cpp: sends an event to an lv2 event queue as if from one of its ports.
u32 event_queue_push(u32 id, u64 source, u64 d1, u64 d2, u64 d3);
// System calls on SPU threads (spurs.cpp). False when n is none of them.
bool spu_syscall(PPUContext& ctx, u32 n);
