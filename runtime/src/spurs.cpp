// Native cellSpurs. The SPURS kernel and the taskset policy are native; the WWS job manager (policy0) and all jobs and tasks are
// the recompiled originals. Guest structures that SPU programs or recompiled PPU code touch keep their layout. See docs/SPURS.md.
#include "hle.h"
#include "spu.h"
#include "spurs.h"
#include "cpus.h"
#include "gcm.h"
#ifdef __APPLE__
#include "macos/spurs_host.h"
#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <process.h>
#include <timeapi.h>
#endif
#include <algorithm>
#include <vector>
#include <string>
#include <mutex>
#include <map>
#include <cstring>
#include <cwchar>
#include <thread>
#ifdef __APPLE__
#define CALLBACK
#else
#pragma comment(lib, "synchronization.lib")
#pragma comment(lib, "winmm.lib")
namespace spurs_host {
inline void destroy(void* fiber) { DeleteFiber(fiber); }
inline void suspend(Task& t) { SwitchToFiber(t.on->fiber); }
inline void resume(Task& t) { SwitchToFiber(t.fiber); }
inline u32 worker_label(Worker& w) { return w.index | GetCurrentProcessorNumber() << 16; }
inline void join(Worker& w) { WaitForSingleObject(w.thread, INFINITE); CloseHandle(w.thread); }
}
#endif
using namespace kz;

static const bool job_stats = getenv("KZ_JOBSTATS") != nullptr, jobs_on = job_stats || getenv("KZ_TIMELINE");
static std::mutex inst_lock; static std::atomic<Inst*> insts[8];
Inst* find_inst(u32 ea) { for (auto& i : insts) if (Inst* p = i.load(std::memory_order_acquire); p && p->ea == ea) return p; return nullptr; }
static SpuVec pref64(u64 v) { return _mm_set_epi32((s32)(v >> 32), (s32)v, 0, 0); }

static Set runnable_tasks(const u8* ts) { // ready, just created, or waiting with its signal delivered
    return (set_load(ts + T_READY) | set_load(ts + T_PENDING) | (set_load(ts + T_WAITING) & set_load(ts + T_SIGNALLED))) & set_load(ts + T_ENABLED) & ~set_load(ts + T_RUNNING);
}

// ---- wake-up
void kick(Inst& in, u32 n, u32 groups) {
    for (u32 g = 0; g < GROUPS; g++) if (groups >> g & 1) {
        auto& b = in.bells[g];
        b.epoch.fetch_add(1); u32 s = b.sleepers.load(), k = n; if (!s) continue;
        if (k >= s) b.epoch.notify_all(); else while (k--) b.epoch.notify_one();
    }
}
static void finish_shutdown(Inst& in, u32 wid) { // lock held
    auto& w = in.w[wid]; if (w.state != ST_SHUTTING_DOWN || w.cont) return;
    w.state = ST_REMOVABLE; st8(P(in.ea + S_STATE + wid), ST_REMOVABLE);
    if (w.ts) for (auto& t : w.ts->tasks) if (t) { spurs_host::destroy(t->fiber); spu_delete(t->spu); delete t; t = nullptr; }
    in.changed.notify_all();
}
static void shut_down(Inst& in, u32 wid) { // lock held
    if (in.w[wid].state != ST_RUNNABLE) return;
    in.w[wid].state = ST_SHUTTING_DOWN; st8(P(in.ea + S_STATE + wid), ST_SHUTTING_DOWN); finish_shutdown(in, wid);
}
// An SPU program changed the first line of CellSpurs: a ready count, a signal, or a message to the system service.
static void spurs_line_stored(SpuThread& t, u32 ea) {
    Inst& in = *((Worker*)t.owner)->in; u8* g = P(ea); u32 more = 0, who = 0;
    for (u32 i = 0; i < WKL_MAX; i++) if (g[S_READY + i] > t.res_data[S_READY + i]) more = in.nspus, who |= 1u << in.w[i].group;
    if (int from = ((Worker*)t.owner)->wid; t.wrote && from >= 0) for (u32 i = 0; i < WKL_MAX; i++) // what this program itself changed: it has added a job to another list
        if (t.wrote[S_READY + i] > t.res_data[S_READY + i] && (int)i != from) {
            if (in.w[from].ts) { const u64 key = (u64)i << 32 | (u32)ld64(t.ls + LS_TASKSET + T_INFO + 16); for (auto& f : in.feeders) { u64 v = f.load(std::memory_order_relaxed); if (v == key || (!v && f.compare_exchange_strong(v, key)) || v == key) break; } }
            if (!(in.fed_by[i].load(std::memory_order_relaxed) >> from & 1)) in.fed_by[i] |= 1u << from;
        }
    if (jobs_on && in.nspus > 1) for (u32 i = 0; i < WKL_MAX; i++) if (g[S_READY + i] != t.res_data[S_READY + i]) timeline("ready by spu", i << 16 | ((Worker*)t.owner)->index, t.res_data[S_READY + i] << 8 | g[S_READY + i]);
    if (u32 sig = ld16(g + S_SIGNAL) & ~ld16(t.res_data + S_SIGNAL)) { more = std::max(more, 1u); for (u32 i = 0; i < WKL_MAX; i++) if (sig & (0x8000 >> i)) who |= 1u << in.w[i].group; }
    if (g[S_MESSAGE]) {
        line_update(ea, [](u8* l) { l[S_MESSAGE] = 0; return true; });
        std::lock_guard l(in.m); for (u32 i = 0; i < WKL_MAX; i++) if (P(ea + S_STATE)[i] == ST_SHUTTING_DOWN) shut_down(in, i);
    }
    if (more) kick(in, more, who);
}

// ---- choosing work. All of it under the instance lock.
// Tasks run for a millisecond and more without giving way, and the engine's jobs for the frame on its way to the screen then wait for them. On the console
// that is the price of having six SPUs; here tasks get threads of their own when the processor has enough.
static bool needs_spu(Inst& in, u32 i, const Worker& me, bool& idle_only) {
    auto& w = in.w[i]; idle_only = false; const u32 spu = me.num; if (me.group != w.group) return false;
    if (w.state != ST_RUNNABLE || !w.prio[spu] || w.cont >= w.max_cont) return false;
    if (w.ts) return count(runnable_tasks(P(w.ts->ea))) > w.claiming;
    if (ld16(P(in.ea + S_SIGNAL)) & (0x8000 >> i)) return true;
    u32 ready = ld8(P(in.ea + S_READY + i));
    if (ready > w.cont) return true;
    idle_only = true; return ready && ready + w.idle_request > w.cont;
}
static int best_workload(Inst& in, Worker& me) {
    int best = -1; u32 best_key = ~0u;
    for (u32 k = 0; k < WKL_MAX; k++) {
        u32 i = (me.rotate + k) % WKL_MAX; bool idle;
        if (!needs_spu(in, i, me, idle)) continue;
        u32 key = (u32)idle << 16 | in.w[i].prio[me.num] << 8 | in.w[i].cont; // real demand, priority, then the least served
        if (key < best_key) best_key = key, best = (int)i;
    }
    return best;
}
static void take(Inst& in, u32 i) { in.w[i].cont++; if (in.w[i].ts) in.w[i].claiming++; }
static void untake(Inst& in, u32 i) { in.w[i].cont--; if (in.w[i].ts) in.w[i].claiming--; finish_shutdown(in, i); }
static void leave(Inst& in, Worker& me) { // the taskset path has already given its claim back
    if (me.wid >= 0) { in.w[me.wid].cont--; finish_shutdown(in, (u32)me.wid); me.wid = -1; }
}
// Should this SPU give up its workload? Returns the workload to switch to, or the current one.
static u32 poll_workload(Worker& me) {
    Inst& in = *me.in; std::lock_guard l(in.m); u32 cur = (u32)me.wid;
    if (me.next >= 0) return (u32)me.next;
    if (in.quit || in.w[cur].state != ST_RUNNABLE) return WKL_SYSTEM;
    int best = -1; u32 best_key = ~0u, mine = in.w[cur].prio[me.num] << 8 | (in.w[cur].cont - 1);
    for (u32 i = 0; i < WKL_MAX; i++) {
        bool idle; if (i == cur || !needs_spu(in, i, me, idle) || idle) continue;
        u32 key = in.w[i].prio[me.num] << 8 | in.w[i].cont;
        // a higher priority always wins; among equals only a workload that stays behind after the move
        if (key < mine && key < best_key) best_key = key, best = (int)i;
    }
    if (best < 0) return cur;
    me.next = best; take(in, (u32)best); return (u32)best;
}

// ---- programs
static const bool trace = [] { const char* e = getenv("KZ_SPU_LOG"); return e && *e == '1'; }(); // logs every job and task
static void kernel_area(SpuThread& s, Worker& me, u32 wid) {
    Inst& in = *me.in; Workload& w = in.w[wid];
    st64(s.ls + LS_SPURS, in.ea); ls_w32(s, LS_SPURS + 8, me.num); ls_w32(s, LS_SPURS + 12, KERNEL_TAG);
    st64(s.ls + LS_WKL, w.module); ls_w32(s, LS_WKL + 8, w.unique); ls_w32(s, LS_WKL + 12, wid);
    ls_w32(s, LS_CALLS, KERNEL_EXIT); ls_w32(s, LS_CALLS + 4, KERNEL_SELECT);
    s.owner = &me; s.id = me.id; s.watch_line = in.ea; s.line_stored = spurs_line_stored;
}
static u32 port_event(SpuThread& t, u32 port, u32 d0, u32 d1) {
    Inst& in = *((Worker*)t.owner)->in; u32 q; std::shared_ptr<PortSem> sem;
    { std::lock_guard g(in.port_lock); q = in.ports[port].queue; sem = in.ports[port].sem; }
    if (sem) { { std::lock_guard g(sem->m); sem->n++; } sem->cv.notify_all(); return OK; }
    if (!q) return 0x8001001E; // ENOTCONN
    return event_queue_push(q, 0xFFFFFFFF53505501ull, t.id, (u64)port << 32 | d0, d1);
}

// Guerrilla's sound mixer loads its effects and decoders as further modules into the same local store and calls them through their header: {16-byte GUID,
// u32 offset of the entry, size, bss, -, 0xC0DEC0DE, -, link base, flags (bit 31: such a module)}. Finds the one that contains target.
// KZ_JOBSTATS=1: logs the time spent in each job module, per frame, every 600 flips.
static void job_count(const char* name, u64 ns) {
    static std::mutex m; static std::map<std::string, std::pair<u64, u64>> all; static u64 from = gcm_flips(); std::lock_guard g(m); auto& e = all[name]; e.first++; e.second += ns;
    if (u64 f = gcm_flips(); f >= from + 600) { std::string t; std::vector<std::pair<u64, std::string>> v; for (auto& [n, x] : all) { char b[80]; snprintf(b, sizeof b, " %s %.1fx %.0f us = %.2f ms;", n.c_str(), (double)x.first / (f - from), x.second / 1e3 / x.first, x.second / 1e6 / (f - from)); v.push_back({ x.second, b }); } std::sort(v.rbegin(), v.rend()); for (auto& x : v) t += x.second; kz_log("jobs per frame:%s", t.c_str()); all.clear(); from = f; }
}
static const Worker::Plugin* find_plugin(SpuThread& s, Worker& me, u32 target) {
    for (auto& g : me.plugins) if (g.p && target - g.base < g.p->mem_size && !memcmp(s.ls + g.base, g.p->guid, 16)) return &g;
    for (u32 a = target & ~15u; a >= LS_IMAGE; a -= 16) if (ls32(s, a + 0x20) == 0xC0DEC0DE) {
        auto* p = spu_find_program(s.ls + a); if (!p || target - a >= p->mem_size) return nullptr;
        auto& g = me.plugins[me.plugin_next++ & 3]; g = { p, a }; return &g;
    }
    return nullptr;
}

// Policy module. Everything outside the running program ends up in policy_ext: kernel calls, jobs, and jobs calling back.
static u32 policy_ext(SpuThread& s, u32 target) {
    Worker& me = *(Worker*)s.owner; SpuContext& c = s.c; const SpuProgram& pm = *me.policy; u32 ret = spu_word0(c.r[0]) & kSpuLsMask;
    if (target == 0) {                                     // interrupt: the module has put "bra handler" at address 0
        u32 w = ls32(s, 0), next = c.srr0; if (w >> 23 != 0x60) spu_die(s, "interrupt, but the vector holds %08X", w);
        return spu_run(c, pm, LS_POLICY, (w >> 7 & 0xFFFF) << 2 & kSpuLsMask, next);
    }
    if (target == KERNEL_EXIT) return kSpuExit;
    if (target == KERNEL_SELECT) {
        if (spu_word0(c.r[3]) != 1) spu_die(s, "SPURS kernel select with argument %X", spu_word0(c.r[3]));
        c.r[3] = spu_pref(poll_workload(me)); return ret;
    }
    if (target - LS_POLICY < pm.mem_size) return spu_run(c, pm, LS_POLICY, target, ret); // a job uses the job API
    // A job. The job manager keeps the module's address at 0x1320.
    u32 base = ls32(s, 0x1320) & kSpuLsMask;
    if (!(me.job && me.job_base == base && !memcmp(s.ls + base, me.job->guid, 16))) { me.job = base >= LS_IMAGE && !(base & 15) ? spu_find_program(s.ls + base) : nullptr; me.job_base = base; }
    const u64 t0 = jobs_on ? gcm_time_ns() : 0;
    if (!me.job || target - base >= me.job->mem_size) if (auto* g = find_plugin(s, me, target)) {
        auto* p = g->p; const char* caller = s.name; s.name = p->name; u32 r = spu_run(c, *p, g->base, target, ret); s.name = caller; return r;
    }
    if (!me.job || target - base >= me.job->mem_size) spu_die(s, "branch to %05X, which belongs to no known module (job module at %05X)", target, base);
    s.name = me.job->name; me.in->jobs++; if (trace) kz_log("SPU %08X.%u workload %d: job %s", me.in->ea, me.index, me.wid, s.name);
     static const u32 dbg_post = getenv("KZ_DBG_POST") ? atoi(getenv("KZ_DBG_POST")) : 0; extern thread_local std::string* dbg_dma; std::string dbg_text; const bool dbg = dbg_post && gcm_flips() >= dbg_post && gcm_flips() < dbg_post + 3 && me.job->name[0] == 'w' && atoi(me.job->name + 3) >= 6 && atoi(me.job->name + 3) <= 22;
     if (dbg) { char b[64]; snprintf(b, sizeof b, "POST flip %llu spu %u %s r3 %X:", gcm_flips(), me.index, me.job->name, spu_word0(c.r[3])); dbg_text = b; const u32 cx = spu_word0(c.r[3]) & kSpuLsMask; for (u32 i = 0; i < 0x40; i += 4) { snprintf(b, sizeof b, " %08X", ls32(s, cx + i)); dbg_text += b; } const u32 u = ls32(s, cx + 0x20) & kSpuLsMask; dbg_text += " USER"; for (u32 i = 0; i < 0x100; i += 4) { snprintf(b, sizeof b, " %08X", ls32(s, u + i)); dbg_text += b; } dbg_text += " DMA"; c.mem = nullptr; dbg_dma = &dbg_text; }
     const SpuProgram* ran = me.job; u32 r = spu_run(c, *me.job, base, target, ret); if (dbg) { dbg_dma = nullptr; c.mem = g_mem; static FILE* const f = fopen("build/runs/post.txt", "w"); dbg_text += "\n"; fwrite(dbg_text.data(), 1, dbg_text.size(), f); fflush(f); } s.name = pm.name; if (jobs_on) { u64 n = gcm_time_ns() - t0; if (job_stats) job_count(ran->name, n); timeline(ran->name, spurs_host::worker_label(me), (u32)n); } return r;
}
static void run_policy(Worker& me, u32 wid) {
    SpuThread& s = *me.spu; Workload& w = me.in->w[wid];
    if (w.size > LS_IMAGE + 0x1000 - LS_POLICY) kz_fatal(nullptr, "SPURS policy module %08X is too large (%X)", w.module, w.size);
    memcpy(s.ls + LS_POLICY, P(w.module), w.size);
    me.policy = spu_find_program(s.ls + LS_POLICY); if (!me.policy) kz_fatal(nullptr, "SPURS policy module at %08X was not recompiled", w.module);
    spu_reset(s); kernel_area(s, me, wid); s.name = me.policy->name; s.ext = policy_ext; s.stop = nullptr; s.event = port_event; me.job = nullptr;
    s.c.r[0] = spu_pref(KERNEL_EXIT); s.c.r[3] = spu_pref(0x100); s.c.r[4] = pref64(w.arg);
    spu_run(s.c, *me.policy, LS_POLICY, me.policy->entry, KERNEL_EXIT);
    if (!s.held.empty()) spu_die(s, "the policy module left with stalled DMA lists");
}

// Tasks
static u32 task_stop(SpuThread& s, u32 signal, u32 pc) {
    if (signal == 0x102) { s.out_full = false; ls_w32(s, LS_EXIT_CODE, s.out_mbox); return kSpuExit; } // sys_spu_thread_exit
    if (signal == 0x3FFF) { // assertion functions get the message in $3
        const char* m = (const char*)s.ls + (spu_word0(s.c.r[3]) & kSpuLsMask); u32 n = 0; while (n < 120 && m[n] >= 32 && m[n] < 127) n++;
        spu_die(s, "assertion failed (stopd) at %05X: %.*s", pc, n > 5 ? n : 0, m);
    }
    spu_die(s, "stop %X at %05X", signal, pc);
}
static u32 task_ext(SpuThread& s, u32 target) {
    Worker& me = *(Worker*)s.owner; SpuContext& c = s.c; u32 ret = spu_word0(c.r[0]) & kSpuLsMask;
    if (target != TASK_SYSCALL) spu_die(s, "branch to %05X, outside the task", target);
    u32 ea = (u32)ld64(s.ls + LS_TASKSET + 0xB8), id = ls32(s, LS_TASKSET + 0xD4), what = spu_word0(c.r[3]);
    switch (what) {
    case 0: return kSpuExit;
    case 1: case 2:                                          // yield, wait for a signal
        if (!me.in->w[ls32(s, LS_WKL + 12)].ts->tasks[id]) spu_die(s, "a task without context save area cannot wait");
        // The task may only become visible as waiting once its stack is no longer in use, so the worker does that part.
        me.after = what == 1 ? A_YIELD : A_WAIT; { u32 csr = _mm_getcsr(); spurs_host::suspend(*me.in->w[ls32(s, LS_WKL + 12)].ts->tasks[id]); _mm_setcsr(csr); }
        c.r[3] = spu_pref(0); return ret;
    case 3: { // poll: bit 0 = another task of this set can run, bit 1 = another workload should run
        u32 r = any(runnable_tasks(P(ea))) ? 1 : 0; if (poll_workload(me) != (u32)me.wid) r |= 2;
        c.r[3] = spu_pref(r); return ret; }
    }
    spu_die(s, "task system call %u is not implemented", what);
}
static void task_load(SpuThread& s, Worker& me, u32 wid, Taskset& ts, u32 id, u32& entry, const SpuProgram*& prog) {
    u8* info = P(ts.ea + T_INFO + id * T_INFO_SIZE); u32 elf = (u32)ld64(info + 16); u8* e = P(elf);
    u32 ph = ld32(e + 28), n = ld16(e + 44); prog = nullptr; entry = ld32(e + 24);
    for (u32 i = 0; i < n; i++) {
        u8* p = e + ph + i * 32; if (ld32(p) != 1) continue;
        u32 o = ld32(p + 4), va = ld32(p + 8), fs = ld32(p + 16), ms = ld32(p + 20);
        if (va < LS_IMAGE || va + (u64)ms > kSpuLsSize || fs > ms) kz_fatal(nullptr, "SPU ELF %08X: segment %X+%X does not fit", elf, va, ms);
        memcpy(s.ls + va, e + o, fs); memset(s.ls + va + fs, 0, ms - fs);
        if (!prog) prog = spu_find_program(s.ls + va);
    }
    if (!prog) kz_fatal(nullptr, "SPURS task: the SPU ELF at %08X was not recompiled", elf);
    spu_reset(s); kernel_area(s, me, wid); s.name = prog->name; s.ext = task_ext; s.stop = task_stop; s.event = port_event;
    memset(s.ls + LS_TASKSET, 0, LS_IMAGE - LS_TASKSET);
    memcpy(s.ls + LS_TASKSET + 0x80, info, T_INFO_SIZE);                               // arguments, ELF, context save area, LS pattern
    st64(s.ls + LS_TASKSET + 0xB8, ts.ea); ls_w32(s, LS_TASKSET + 0xC4, TASK_SYSCALL);
    ls_w32(s, LS_TASKSET + 0xD0, KERNEL_TAG); ls_w32(s, LS_TASKSET + 0xD4, id); ls_w32(s, 0x2FB8, LS_TASKSET);
    s.c.r[0] = spu_pref(TASK_RETURN); s.c.r[1] = spu_pref(0x3FFB0);
    s.c.r[3] = _mm_set_epi64x((s64)ld64(info), (s64)ld64(info + 8));
    s.c.r[4] = _mm_set_epi64x((s64)ld64(P(ts.ea + T_ARGS)), (s64)me.in->ea);
}
static void CALLBACK task_fiber(void* p) {
    Task& t = *(Task*)p; spu_run(t.spu->c, *t.program, LS_IMAGE, t.entry, TASK_RETURN);
    t.on->after = A_EXIT; spurs_host::suspend(t);
}
static void run_taskset(Worker& me, u32 wid) {
    Inst& in = *me.in; Taskset& ts = *in.w[wid].ts; int id = -1; u32 last; { std::lock_guard l(in.m); last = ts.last; }
    line_update(ts.ea, [&](u8* l) {
        Set go = runnable_tasks(l); if (!any(go)) return false;
        id = first(go & after(last)); if (id < 0) id = first(go);                      // round robin
        Set b = bit_of((u32)id);
        set_store(l + T_READY, (set_load(l + T_READY) | set_load(l + T_PENDING)) & ~b); set_store(l + T_PENDING, {});
        if (any(set_load(l + T_WAITING) & b)) { set_store(l + T_WAITING, set_load(l + T_WAITING) & ~b); set_store(l + T_SIGNALLED, set_load(l + T_SIGNALLED) & ~b); }
        set_store(l + T_RUNNING, set_load(l + T_RUNNING) | b); return true;
    });
    { std::lock_guard l(in.m); in.w[wid].claiming--; if (id >= 0) ts.last = (u32)id; }
    if (id < 0) return;
    in.tasks_run++; if (trace) kz_log("SPU %08X.%u workload %u: task %d", in.ea, me.index, wid, id);
    Set b = bit_of((u32)id); u8* info = P(ts.ea + T_INFO + id * T_INFO_SIZE); Task*& slot = ts.tasks[id]; SpuThread* ran;
    if (!slot && !ld64(info + 24)) {                         // runs to completion: no second stack or local store needed
        u32 entry; const SpuProgram* p; ran = me.spu; task_load(*ran, me, wid, ts, (u32)id, entry, p);
#ifndef __APPLE__
        // The engine's tasks (visible surfaces, then the lists of drawing commands) run one after the other, and the next frame cannot start before the last is done. So they come before
        // the jobs, which run beside them: Windows gives a thread of higher priority a processor at once, and one of the fast ones where there are two kinds.
        static const int prio = [] { const char* e = getenv("KZ_TPRIO"); return e ? atoi(e) : THREAD_PRIORITY_HIGHEST; }(); const bool up = prio && in.nspus > 1; if (up) SetThreadPriority(GetCurrentThread(), prio);
        struct Down { bool up; ~Down() { if (up) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); } } down{ up };
#endif
        const u64 t0 = jobs_on ? gcm_time_ns() : 0; spu_run(ran->c, *p, LS_IMAGE, entry, TASK_RETURN); if (jobs_on) { const u64 n = gcm_time_ns() - t0; if (job_stats) job_count(p->name, n); timeline(p->name, spurs_host::worker_label(me), (u32)n); }
    } else {
        if (!slot) {
            auto* t = new Task; t->spu = spu_new("task"); task_load(*t->spu, me, wid, ts, (u32)id, t->entry, t->program);
#ifdef __APPLE__
            t->fiber = new spurs_host::Stack(t, task_fiber);
#else
            t->fiber = CreateFiberEx(0x10000, 0x800000, FIBER_FLAG_FLOAT_SWITCH, task_fiber, t);
            if (!t->fiber) kz_fatal(nullptr, "cannot create a task stack (error %lu)", GetLastError());
#endif
            slot = t;
        }
        Task& t = *slot; ran = t.spu;
        for (;;) {
            t.on = &me; kernel_area(*ran, me, wid); me.active = ran; spu_bind(ran); const u64 t0 = jobs_on ? gcm_time_ns() : 0; spurs_host::resume(t); if (jobs_on && in.nspus > 1) timeline(t.program->name, spurs_host::worker_label(me), (u32)(gcm_time_ns() - t0)); spu_bind(me.spu); me.active = me.spu;
            if (me.after == A_EXIT) break;
            bool again = false;
            line_update(ts.ea, [&](u8* l) {
                Set sig = set_load(l + T_SIGNALLED); again = false;
                if (me.after == A_YIELD) set_store(l + T_READY, set_load(l + T_READY) | b);
                else if (any(sig & b)) { set_store(l + T_SIGNALLED, sig & ~b); again = true; return true; }
                else set_store(l + T_WAITING, set_load(l + T_WAITING) | b);
                set_store(l + T_RUNNING, set_load(l + T_RUNNING) & ~b); return true;
            });
            if (!again) return;                              // from here on another worker may already be running it
        }
    }
    u32 code = ls32(*ran, LS_EXIT_CODE), box = ts.exit_box[id]; ts.exit_box[id] = 0;
    if (slot) { spurs_host::destroy(slot->fiber); spu_delete(slot->spu); delete slot; slot = nullptr; }
    if (box) { st32(P(box), code); st32(P(box + 4), 1); }
    line_update(ts.ea, [&](u8* l) { for (u32 o : { T_RUNNING, T_READY, T_PENDING, T_ENABLED, T_SIGNALLED, T_WAITING }) set_store(l + o, set_load(l + o) & ~b); return true; });
}

// ---- workers: one host thread per virtual SPU
#ifdef __APPLE__
static void* worker_main(void* p) {
#else
static unsigned __stdcall worker_main(void* p) {
#endif
    Worker& me = *(Worker*)p; Inst& in = *me.in;
#ifdef __APPLE__
    pthread_setname_np("SPURS worker");
#else
    wchar_t n[32]; swprintf(n, 32, L"SPURS %08X.%u", in.ea, me.index); SetThreadDescription(GetCurrentThread(), n);
#endif
#ifdef __APPLE__
    if (in.nspus == 1) {
        // Dedicated single-SPU SPURS instance (audio mixer / Snd.NextSynth): always keep
        // interactive QoS so audio never starves behind rendering or physics workers.
        thread_critical();
    } else if (me.group != G_TASKS && pcore_count() >= 8) {
        thread_critical();
    } else {
        // On Macs with <= 6 P-cores (e.g. 4P+6E MacBook Air), run bulk SPURS workers at
        // USER_INITIATED so they spread across E-cores + spare P-cores without preempting
        // main, RSX FIFO/recorder, or audio threads.
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    }
#else
    if (in.nspus > 1 && me.group != G_TASKS) thread_critical();
#endif
#ifdef __APPLE__
    uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    me.tid = u32(tid);
    spu_bind(me.spu);
#else
    ULONG guard = 0x8000; SetThreadStackGuarantee(&guard); me.tid = GetCurrentThreadId();
    me.fiber = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH); spu_bind(me.spu);
#endif
#if !(defined(__APPLE__) && defined(__aarch64__))
    static const int spins = [] { if (const char* e = getenv("KZ_SPINS")) return atoi(e); u32 n = cpu_count(); return n >= 8 ? 100 : 20; }();
#endif
    while (!in.quit) {
        auto& bell = in.bells[me.group]; u32 epoch = bell.epoch.load(); bool more = false;
        {
            std::lock_guard l(in.m); leave(in, me);
            if (me.next >= 0) { u32 w = (u32)me.next; me.next = -1; if (in.w[w].state == ST_RUNNABLE) me.wid = (int)w; else untake(in, w); }
            if (me.wid < 0) { me.wid = best_workload(in, me); if (me.wid >= 0) take(in, (u32)me.wid); }
            if (me.wid >= 0) {
                me.rotate = (u32)me.wid + 1;
                if (u32 sig = 0x8000 >> me.wid; ld16(P(in.ea + S_SIGNAL)) & sig) line_update(in.ea, [&](u8* g) { st16(g + S_SIGNAL, (u16)(ld16(g + S_SIGNAL) & ~sig)); return true; });
                if (bell.sleepers.load()) more = best_workload(in, me) >= 0;
            }
        }
        if (me.wid < 0) {
#if defined(__APPLE__) && defined(__aarch64__)
            // ARM64 yield is ~1 cycle (not ~30 ns like x86 pause); bound the spin by wall time (~10 us)
            // so SPURS workers catch back-to-back jobs without kernel futex round-trips.
            static const u64 spin_ns = [] {
                if (const char* e = getenv("KZ_SPINS")) return u64(std::max(0, atoi(e))) * 100ull;
                return cpu_count() >= 8 ? 10000ull : 2000ull;
            }();
            if (spin_ns) {
                const u64 deadline = gcm_time_ns() + spin_ns;
                while (bell.epoch.load(std::memory_order_relaxed) == epoch) {
                    for (int k = 0; k < 32; ++k) _mm_pause();
                    if (gcm_time_ns() >= deadline) break;
                }
            }
#else
            for (int i = 0; i < spins && bell.epoch.load(std::memory_order_relaxed) == epoch; i++) _mm_pause();
#endif
            if (jobs_on && in.nspus > 1) timeline("sleep", 0, me.index);
            bell.sleepers++; if (!in.quit) bell.epoch.wait(epoch); bell.sleepers--;
            continue;
        }
        if (jobs_on && in.nspus > 1) timeline("enter", (u32)me.wid, me.index);
        if (more) kick(in, 1, 1u << me.group);              // pass the wake-up on
        if (in.w[me.wid].ts) run_taskset(me, (u32)me.wid); else run_policy(me, (u32)me.wid);
    }
    { std::lock_guard l(in.m); leave(in, me); if (me.next >= 0) { untake(in, (u32)me.next); me.next = -1; } }
    spu_bind(nullptr);
#ifndef __APPLE__
    ConvertFiberToThread();
#endif
    return 0;
}
static void start_workers(Inst& in) { // lock held; instances that never get a workload cost nothing
    if (!in.workers.empty()) return;
#ifndef __APPLE__
    static std::once_flag once; std::call_once(once, [] { timeBeginPeriod(1); });
#endif
    static std::atomic<u32> groups{ 0 }; u32 g = groups++;
    for (u32 i = 0; i < in.nspus + in.task_workers; i++) {
        auto w = std::make_unique<Worker>(); w->group = i < in.nspus ? G_SPU : G_TASKS; w->num = i < in.nspus ? i : i - in.nspus; w->in = &in; w->index = i; w->id = 0x04000000 + (g << 8) + i; w->spu = spu_new("idle"); w->spu->id = w->id; w->active = w->spu;
        in.workers.push_back(std::move(w));
    }
#ifdef __APPLE__
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) || pthread_attr_setstacksize(&attr, 16 << 20))
        kz_fatal(nullptr, "cannot configure SPURS workers");
    for (auto& w : in.workers) {
        pthread_t thread;
        if (pthread_create(&thread, &attr, worker_main, w.get())) kz_fatal(nullptr, "cannot create SPURS worker");
        w->thread = thread;
    }
    pthread_attr_destroy(&attr);
#else
    for (auto& w : in.workers) if (!(w->thread = (void*)_beginthreadex(nullptr, 16 << 20, worker_main, w.get(), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr))) kz_fatal(nullptr, "cannot create an SPU thread");
#endif
}

// SPU thread system calls that PPU code uses on SPURS threads (the printf service). False when not handled.
SpuThread* spu_running_on(u32 tid) { for (auto& i : insts) if (Inst* p = i.load()) for (auto& w : p->workers) if (w->tid == tid) return w->active.load(); return nullptr; } // for sampler.cpp
static Worker* find_worker(u32 id) { for (auto& i : insts) if (Inst* p = i.load()) for (auto& w : p->workers) if (w->id == id) return w.get(); return nullptr; }
bool spu_syscall(PPUContext& ctx, u32 n) {
    if (n != 181 && n != 182 && n != 190) return false;
    Worker* w = find_worker(A32(0)); auto ret = [&](u32 v) { ctx.r[3] = (u64)(s64)(s32)v; return true; };
    if (!w) return ret(ESRCH_);
    SpuThread& s = *w->active.load();
    if (n == 190) { spu_mbox_push(s, A32(1)); return ret(OK); }                      // write_spu_mb(id, value)
    u32 a = A32(1), t = A32(3); if (a >= kSpuLsSize || (t != 1 && t != 2 && t != 4 && t != 8) || (a & (t - 1))) return ret(EINVAL_);
    if (n == 181) { u64 v = A(2); if (t == 1) st8(s.ls + a, (u8)v); else if (t == 2) st16(s.ls + a, (u16)v); else if (t == 4) st32(s.ls + a, (u32)v); else st64(s.ls + a, v); return ret(OK); } // write_ls(id, address, value, size)
    st64(P(A(2)), t == 1 ? ld8(s.ls + a) : t == 2 ? ld16(s.ls + a) : t == 4 ? ld32(s.ls + a) : ld64(s.ls + a)); return ret(OK); // read_ls(id, address, value*, size)
}

// ---- library functions: instance
static std::string guest_str(u32 a, u32 n = 64) { return a ? std::string((char*)P(a), strnlen((char*)P(a), n)) : std::string(); }

// Attribute objects are opaque to callers; the fields are ours.
HLE(_cellSpursAttributeInitialize) { // (attribute, revision, sdk version, SPUs, SPU priority, PPU priority, exit if no work)
    u32 a = A32(0); NEED(a, 8, CORE_E); if (A32(3) < 1 || A32(3) > 8) RET(CORE_E | E_INVAL);
    memset(P(a), 0, 512); for (u32 i = 1; i < 7; i++) st32(P(a + i * 4), A32(i)); RET(OK);
}
HLE(cellSpursAttributeSetNamePrefix) { // (attribute, prefix, length)
    NEED(A(0), 8, CORE_E); if (!A32(1)) RET(CORE_E | E_NULL); if (A32(2) > 15) RET(CORE_E | E_INVAL);
    memset(P(A32(0) + 32), 0, 16); memcpy(P(A32(0) + 32), P(A(1)), A32(2)); RET(OK);
}
HLE(cellSpursAttributeSetSpuThreadGroupType) { NEED(A(0), 8, CORE_E); RET(OK); } // how lv2 would share SPUs with other thread groups; there are none
#ifndef __APPLE__
// The animation library keeps poses that do not fit into an SPU's local store in main memory, 32 KB for each SPU, and an SPU finds its own by its number. The engine sets that up for its 5 SPUs (sub_35000). The sixth we may
// add then has none, and a blend of more poses than fit stops it: the exoskeleton's skeleton is so large that only three do. The library takes up to 6 (edgeAnim: size of the areas, set up).
PPU_FUNC(orig_0039E068); PPU_FUNC(orig_0039E1E8);
PPU_FUNC(sub_0039E068) { if ((u32)ctx.r[3] == 5) ctx.r[3] = 6; orig_0039E068(ctx, base); }   // (SPUs, which of them, size)
PPU_FUNC(sub_0039E1E8) { if ((u32)ctx.r[4] == 5) ctx.r[4] = 6; orig_0039E1E8(ctx, base); }   // (context, SPUs, which of them, size, areas)
#endif
HLE(cellSpursInitializeWithAttribute) { // (spurs, attribute)
    u32 s = A32(0), a = A32(1); NEED(s, 128, CORE_E); NEED(a, 8, CORE_E);
    std::lock_guard g(inst_lock); if (find_inst(s)) RET(CORE_E | E_STAT);
    auto* in = new Inst; in->ea = s; in->nspus = ld32(P(a + 12)); in->spu_prio = (s32)ld32(P(a + 16)); in->ppu_prio = (s32)ld32(P(a + 20)); in->exit_if_no_work = ld32(P(a + 24)) & 1;
    in->prefix = guest_str(a + 32, 15);
    // Experiment only: another number of virtual SPUs for the main instance. The job manager's queue has room for seven, the
    // engine's priority tables for six.
    // The engine asks for 5. Its priority tables have entries for 6, so with enough processors it gets that many. With fewer than its other threads leave room for, more SPUs only
    // take turns with the main and the drawing thread, which everything waits for (measured on 4 cores: docs/STATUS.md, "Processor").
    if (in->nspus == 5) { const u32 n = cpu_count(); in->nspus = n >= 8 ? 6 : n >= 6 ? 5 : 4; }
    if (const char* e = getenv("KZ_SPUS"); e && in->nspus > 1) in->nspus = (u32)std::clamp(atoi(e), 1, 6); // 8 crashed the game's job manager (policy0) on SPU 7: its data exists for 6 SPUs
    if (u32 n = cpu_count(); in->nspus == 6 && n >= 12) in->task_workers = std::min(n - 8, 6u);
    if (const char* e = getenv("KZ_TASK_WORKERS"); e && in->nspus > 1) in->task_workers = (u32)std::clamp(atoi(e), 0, 6); // 8 (SPURS has room for 8 SPUs) stalled the game in loading: its tasks expect SPU numbers below 6
    memset(P(s), 0, S_SIZE); st8(P(s + S_NSPUS), (u8)in->nspus);
    for (auto& i : insts) if (!i.load()) { i.store(in, std::memory_order_release); kz_log("SPURS %08X: %u SPUs %s", s, in->nspus, in->prefix.c_str()); RET(OK); }
    delete in; RET(CORE_E | E_NOMEM);
}
HLE(cellSpursFinalize) {
    INST(in, A(0));
    { std::lock_guard l(in->m); for (auto& w : in->w) if (w.state != ST_NONE) RET(CORE_E | E_BUSY); }
    in->quit = true; kick(*in, 64); for (auto& w : in->workers) { spurs_host::join(*w); spu_delete(w->spu); w->active = w->spu = nullptr; }
    std::lock_guard g(inst_lock); for (auto& i : insts) if (i.load() == in) i.store(nullptr); // the object itself stays: a late caller may still hold it
    RET(OK);
}
HLE(cellSpursGetInfo) { // (spurs, info[280]); offsets confirmed by the engine's own debug output
    INST(in, A(0)); u32 o = A32(1); if (!o) RET(CORE_E | E_NULL); memset(P(o), 0, 280);
    st32(P(o), in->nspus); st32(P(o + 4), (u32)in->spu_prio); st32(P(o + 8), (u32)in->ppu_prio); st8(P(o + 12), in->exit_if_no_work);
    std::lock_guard l(in->m); for (u32 i = 0; i < in->workers.size(); i++) st32(P(o + 0x28 + i * 4), in->workers[i]->id);
    memcpy(P(o + 0x58), in->prefix.c_str(), in->prefix.size()); st32(P(o + 0x68), (u32)in->prefix.size()); RET(OK);
}
// SPU exceptions stop this program with a report, so a handler would never be called.
HLE(cellSpursSetExceptionEventHandler) { INST(in, A(0)); if (A32(1) >= WKL_MAX) RET(POLICY_E | E_INVAL); RET(OK); }
HLE(cellSpursAttachLv2EventQueue) { // (spurs, queue, port*, dynamic)
    INST(in, A(0)); u32 p = A32(2); if (!p) RET(CORE_E | E_NULL); std::lock_guard g(in->port_lock); u32 n = ld8(P(p));
    if (A32(3)) { for (n = 16; n < 64 && in->ports[n].used; n++) {} if (n == 64) RET(CORE_E | E_BUSY); } else if (n > 63) RET(CORE_E | E_INVAL); else if (in->ports[n].used) RET(CORE_E | E_BUSY);
    in->ports[n] = { A32(1), nullptr, true }; st8(P(p), (u8)n); RET(OK);
}
HLE(cellSpursDetachLv2EventQueue) { // (spurs, port)
    INST(in, A(0)); u32 n = A32(1) & 0xFF; if (n > 63) RET(CORE_E | E_INVAL); std::lock_guard g(in->port_lock); if (!in->ports[n].used) RET(CORE_E | E_STAT);
    in->ports[n] = {}; RET(OK);
}

// ---- workloads
static int add_workload(Inst& in, Workload&& w) {
    std::lock_guard l(in.m);
    for (u32 i = 0; i < WKL_MAX; i++) if (in.w[i].state == ST_NONE) {
        w.state = ST_RUNNABLE; w.unique = ++in.unique & 0xFF; u8* e = P(in.ea + S_WKLINFO + i * 32);
        st64(e, w.module); st64(e + 8, w.arg); st32(e + 16, w.size); st8(e + 20, (u8)w.unique); memcpy(e + 24, w.prio, 8);
        line_update(in.ea, [&](u8* g) { g[S_READY + i] = 0; st16(g + S_SIGNAL, (u16)(ld16(g + S_SIGNAL) & ~(0x8000 >> i))); return true; });
        line_update(in.ea + 0x80, [&](u8* g) { g[i] = ST_RUNNABLE; st32(g + S_ENABLED - 0x80, ld32(g + S_ENABLED - 0x80) | 0x80000000u >> i); return true; });
        if (w.ts) st32(P(w.ts->ea + T_WID), i);
        in.w[i] = std::move(w); start_workers(in); return (int)i;
    }
    return -1;
}
HLE(_cellSpursWorkloadAttributeInitialize) { // (attribute, revision, sdk, module, size, u64 data, priorities[8], min contention, max contention)
    u32 a = A32(0); NEED(a, 8, POLICY_E); NEED(A(3), 16, POLICY_E); if (!A32(6)) RET(POLICY_E | E_NULL);
    u32 maxc = ld32(P(ctx.r[1] + 0x74)); if (!A32(7) || !maxc) RET(POLICY_E | E_INVAL);
    memset(P(a), 0, 512); st32(P(a), A32(3)); st32(P(a + 4), A32(4)); st64(P(a + 8), A(5)); memcpy(P(a + 16), P(A(6)), 8); st32(P(a + 24), std::min(maxc, 8u)); RET(OK);
}
HLE(cellSpursWorkloadAttributeSetName) { NEED(A(0), 8, POLICY_E); st32(P(A(0) + 28), A32(1)); st32(P(A(0) + 32), A32(2)); RET(OK); } // (attribute, class, instance)
HLE(cellSpursAddWorkloadWithAttribute) { // (spurs, id*, attribute)
    INST(in, A(0)); u32 a = A32(2); if (!A32(1)) RET(POLICY_E | E_NULL); NEED(a, 8, POLICY_E);
    Workload w; w.module = ld32(P(a)); w.size = ld32(P(a + 4)); w.arg = ld64(P(a + 8)); memcpy(w.prio, P(a + 16), 8); w.max_cont = ld32(P(a + 24));
    w.cls_ea = ld32(P(a + 28)); w.name_ea = ld32(P(a + 32));
    const SpuProgram* p = spu_find_program(P(w.module)); if (!p) kz_fatal(&ctx, "SPURS policy module at %08X was not recompiled", w.module);
    std::string what = guest_str(w.cls_ea) + " " + guest_str(w.name_ea) + " (" + p->name + ")"; u64 arg = w.arg;
    // The frame waits for the post effects: the graphics queue cannot go on until the last of them is done. On the console nothing is lost when they share
    // the SPUs with jobs of the next frame, since the frame rate is fixed; above 30 fps they go first. With one SPU more, jobs may use that one too.
    static const bool first = [] { const char* e = getenv("KZ_POST_FIRST"); return !e || *e != '0'; }(); if (first && guest_str(w.name_ea) == "jm_post") for (u8& q : w.prio) if (q) q = 1;
    if (in->nspus > 5 && w.max_cont == 5) w.max_cont = in->nspus;
    // Physics ray casts (jm_havok, 8 ms of work per frame) and skinning, particle geometry and light probes (jm_gfx, 11 ms) go to the task workers as well. They
    // belong to the next frame, and would share six SPUs with the post effects of this one. The job manager wants SPU numbers that are unique within a
    // workload, which they are since no other worker takes these jobs. None of the modules in these workloads (wws04; wws00, 01, 05, 23) reads its number;
    // the animation jobs (wws24) do and stay.
    const std::string name = guest_str(w.name_ea); static const int aside = [] { const char* e = getenv("KZ_ASIDE"); return e ? atoi(e) : 2; }(); if (in->task_workers && ((aside > 0 && name == "jm_havok") || (aside > 1 && name == "jm_gfx") || (aside > 2 && name == "jm_particles"))) w.group = G_TASKS;
    int i = add_workload(*in, std::move(w)); if (i < 0) RET(POLICY_E | E_AGAIN);
    st32(P(A(1)), (u32)i); { auto& x = in->w[i]; kz_log("SPURS %08X: workload %d = %s, data %08X, priorities %u %u %u %u %u %u %u %u, up to %u", in->ea, i, what.c_str(), (u32)arg, x.prio[0], x.prio[1], x.prio[2], x.prio[3], x.prio[4], x.prio[5], x.prio[6], x.prio[7], x.max_cont); } RET(OK);
}
HLE(cellSpursShutdownWorkload) { INST(in, A(0)); WKL(in, A32(1)); shut_down(*in, A32(1)); RET(OK); }
HLE(cellSpursWaitForWorkloadShutdown) {
    INST(in, A(0)); WKL(in, A32(1)); if (w.state == ST_RUNNABLE) RET(POLICY_E | E_STAT);
    in->changed.wait(lock, [&] { return w.state == ST_REMOVABLE; }); RET(OK);
}
static u32 remove_workload(Inst& in, u32 i) { // lock held
    if (in.w[i].state != ST_REMOVABLE) return POLICY_E | E_STAT;
    line_update(in.ea, [&](u8* g) { g[S_READY + i] = 0; return true; });
    line_update(in.ea + 0x80, [&](u8* g) { g[i] = ST_NONE; st32(g + S_ENABLED - 0x80, ld32(g + S_ENABLED - 0x80) & ~(0x80000000u >> i)); return true; });
    in.w[i] = {}; in.fed_by[i] = 0; for (auto& f : in.fed_by) f &= ~(1u << i); for (auto& f : in.feeders) if (u64 v = f.load(); v && v >> 32 == i) f = 0; return OK;
}
HLE(cellSpursRemoveWorkload) { INST(in, A(0)); WKL(in, A32(1)); RET(remove_workload(*in, A32(1))); }
HLE(cellSpursReadyCountStore) { // (spurs, id, value)
    INST(in, A(0)); u32 i = A32(1), v = A32(2); if (i >= WKL_MAX || v > 255) RET(POLICY_E | E_INVAL);
    if (ld8(P(in->ea + S_STATE + i)) != ST_RUNNABLE) RET(POLICY_E | E_STAT);
    if (jobs_on) timeline("ready by ppu", i, v);
    { static const u32 dbg_post = getenv("KZ_DBG_POST") ? atoi(getenv("KZ_DBG_POST")) : 0; static u32 seen; Workload& w = in->w[i];
      if (dbg_post && gcm_flips() >= dbg_post && gcm_flips() < dbg_post + 3 && guest_str(w.name_ea) == "jm_post") {
        static FILE* const f = fopen("build/runs/postlists.txt", "w"); const u32 d = (u32)w.arg; for (int k = 0; k < 4; k++) { const u32 n = ld32(P(d + 0x20 + 4 * k)), arr = ld32(P(d + 0x30 + 4 * k)), said = ld16(P(d + 0x40 + 16 * k)); fprintf(f, "flip %llu lr %X thread kind %d entries %u at %08X announced %u, value %u\n", gcm_flips(), (u32)ctx.lr, k, n, arr, said, v);
          if (k == (int)ld8(P(d + 0x10 + 4)) || said) for (u32 q = 0; q < n && q < 64; q++) { const u64 e = ld64(P(arr + q * 8)); if (e) fprintf(f, "   entry %u: %016llX\n", q, e); } }
        fprintf(f, "  stack:"); for (u32 sp = (u32)ctx.r[1], q = 0; q < 12 && sp; q++) { sp = (u32)ld64(P(sp)); if (!sp) break; fprintf(f, " %X", (u32)ld64(P(sp + 16))); } fprintf(f, "\n"); fprintf(f, "  data:"); for (u32 q = 0; q < 0x80; q += 4) fprintf(f, " %08X", ld32(P(d + q))); fprintf(f, "\n"); fflush(f); (void)seen; } }
    line_update(in->ea, [&](u8* g) { g[S_READY + i] = (u8)v; return true; }); if (v) kick(*in, in->nspus, 1u << in->w[i].group); RET(OK);
}
HLE(cellSpursRequestIdleSpu) { INST(in, A(0)); if (A32(2) > 7) RET(POLICY_E | E_INVAL); WKL(in, A32(1)); w.idle_request = A32(2); lock.unlock(); kick(*in, in->nspus); RET(OK); } // (spurs, id, count)
HLE(cellSpursSetPriorities) { // (spurs, id, priorities[8])
    INST(in, A(0)); if (!A32(2)) RET(POLICY_E | E_NULL); for (int i = 0; i < 8; i++) if (P(A(2))[i] > 15) RET(POLICY_E | E_INVAL);
    WKL(in, A32(1)); memcpy(w.prio, P(A(2)), 8); memcpy(P(in->ea + S_WKLINFO + A32(1) * 32 + 24), w.prio, 8); lock.unlock(); kick(*in, in->nspus); RET(OK);
}
// The engine empties a job list once it is told that all of its jobs are done. But jobs also come from jobs of other lists: particle jobs add theirs to jm_gfx and jm_havok.
// While paused, the main thread empties jm_gfx with particle jobs still running; a job added between its last check and clearing was lost and deadlocked the game (K2XPC issue 70).
static bool feeder_task(Inst& in, u32 i, const Taskset& ts) {
    const Set go = (runnable_tasks(P(ts.ea)) | set_load(P(ts.ea) + T_RUNNING)) & set_load(P(ts.ea) + T_ENABLED); if (!any(go)) return false;
    for (u32 id = 0; id < 128; id++) if (any(go & bit_of(id))) { const u64 key = (u64)i << 32 | (u32)ld64(P(ts.ea + T_INFO + id * T_INFO_SIZE + 16)); for (auto& f : in.feeders) if (f.load(std::memory_order_relaxed) == key) return true; }
    return false;
}
static bool list_open(Inst& in, u32 i) { // lock held
    static const bool on = [] { const char* e = getenv("KZ_FEED_WAIT"); return !e || *e != '0'; }();
    Workload& w = in.w[i]; const u32 from = in.fed_by[i].load(); bool open = false; if (!on || !from || w.state != ST_RUNNABLE) return false;
    for (u32 k = 0; k < WKL_MAX && !open; k++) if (from >> k & 1) { auto& f = in.w[k]; open = f.ts ? feeder_task(in, i, *f.ts) : f.cont || (f.state == ST_RUNNABLE && ld8(P(in.ea + S_READY + k))); }
    if (!open) open = ld8(P(in.ea + S_READY + i)) != 0;
    if (!open) { w.open_since = 0; return false; }
    const u64 now = gcm_time_ns() / 1000000; if (!w.open_since) w.open_since = now;
    if (now - w.open_since < 2000) return true;
    if (now - w.open_since < 100000) { kz_log("SPURS %08X: workload %u is fed by %X, which do not finish; not waiting for them", in.ea, i, from); w.open_since = now - 100000; }
    return false;
}
HLE(cellSpursGetWorkloadInfo) { // (spurs, id, info[48]). The engine takes "ready count 0 and contention 0" to mean that all jobs are done.
    INST(in, A(0)); u32 o = A32(2); if (!o) RET(POLICY_E | E_NULL); WKL(in, A32(1)); u32 i = A32(1);
    st64(P(o), w.arg); memcpy(P(o + 8), w.prio, 8); st32(P(o + 16), w.module); st32(P(o + 20), w.size); st32(P(o + 24), w.cls_ea); st32(P(o + 28), w.name_ea);
    const bool wait = !w.cont && list_open(*in, i); if (w.cont) w.open_since = 0;
    st8(P(o + 32), (u8)(wait ? 1 : w.cont)); st8(P(o + 33), 1); st8(P(o + 34), (u8)w.max_cont); st8(P(o + 35), ld8(P(in->ea + S_READY + i)));
    st8(P(o + 36), (u8)w.idle_request); st8(P(o + 37), (ld16(P(in->ea + S_SIGNAL)) & 0x8000 >> i) != 0); memset(P(o + 38), 0, 10);
    if (wait) { lock.unlock(); std::this_thread::yield(); }
    RET(OK);
}

// ---- tasksets
HLE(_cellSpursTasksetAttributeInitialize) { // (attribute, revision, sdk, u64 argument, priorities[8], max contention)
    u32 a = A32(0); NEED(a, 8, TASK_E); if (!A32(4)) RET(TASK_E | E_NULL); if (!A32(5)) RET(TASK_E | E_INVAL);
    for (int i = 0; i < 8; i++) if (P(A(4))[i] > 15) RET(TASK_E | E_INVAL);
    memset(P(a), 0, 512); st64(P(a + 8), A(3)); memcpy(P(a + 16), P(A(4)), 8); st32(P(a + 24), std::min(A32(5), 8u)); st32(P(a + 32), 0x1900); RET(OK);
}
HLE(cellSpursTasksetAttributeSetName) { NEED(A(0), 8, TASK_E); st32(P(A(0) + 28), A32(1)); RET(OK); }
HLE(cellSpursTasksetAttributeSetTasksetSize) { NEED(A(0), 8, TASK_E); if (A32(1) != 0x1900 && A32(1) != 0x2900) RET(TASK_E | E_INVAL); st32(P(A(0) + 32), A32(1)); RET(OK); }
HLE(cellSpursCreateTasksetWithAttribute) { // (spurs, taskset, attribute)
    INST(in, A(0)); u32 t = A32(1), a = A32(2); NEED(t, 128, TASK_E); NEED(a, 8, TASK_E);
    memset(P(t), 0, ld32(P(a + 32))); st64(P(t + T_SPURS), in->ea); st64(P(t + T_ARGS), ld64(P(a + 8))); st32(P(t + 0x70), 0x00008080); // no task waits for the workload flag, none ran yet
    Workload w; w.ts = std::make_unique<Taskset>(); if (in->task_workers) w.group = G_TASKS; w.ts->ea = t; w.arg = t; memcpy(w.prio, P(a + 16), 8); w.max_cont = ld32(P(a + 24)); std::string n = guest_str(ld32(P(a + 28)));
    int i = add_workload(*in, std::move(w)); if (i < 0) RET(TASK_E | E_AGAIN);
    kz_log("SPURS %08X: workload %d = taskset %08X %s", in->ea, i, t, n.c_str()); RET(OK);
}
Inst* taskset_inst(u32 t, u32& wid) {
    Inst* in = find_inst((u32)ld64(P(t + T_SPURS))); if (!in) return nullptr;
    wid = ld32(P(t + T_WID)); return wid < WKL_MAX && ld64(P(in->ea + S_WKLINFO + wid * 32 + 8)) == t ? in : nullptr;
}
HLE(cellSpursTasksetUnsetExceptionEventHandler) { TASKSET(in, wid, A(0)); RET(OK); }
HLE(cellSpursShutdownTaskset) { TASKSET(in, wid, A(0)); std::lock_guard l(in->m); shut_down(*in, wid); RET(OK); }
HLE(cellSpursJoinTaskset) {
    TASKSET(in, wid, A(0)); std::unique_lock l(in->m); in->changed.wait(l, [&] { return in->w[wid].state == ST_REMOVABLE; }); RET(remove_workload(*in, wid));
}
static u32 create_task(u32 ts, u32 out, u32 elf, u32 save, u32 size, u32 pattern, u32 arg, u32 box) {
    if (!ts || !elf) return TASK_E | E_NULL;
    if ((ts & 127) || (elf & 15) || (save & 127)) return TASK_E | E_ALIGN;
    u32 wid; Inst* in = taskset_inst(ts, wid); if (!in || ld8(P(in->ea + S_STATE + wid)) != ST_RUNNABLE) return TASK_E | E_STAT;
    u8* e = P(elf); if (ld32(e) != 0x7F454C46 || ld8(e + 4) != 1 || ld16(e + 18) != 23 || ld32(e + 24) < LS_IMAGE) return TASK_E | E_NOEXEC;
    if (save && (size < 0x400 || size > 0x3D400 || !pattern || (ld32(P(pattern)) & 0xFC000000))) return TASK_E | E_INVAL; // the low 12 KB belong to SPURS
    int id = -1;
    line_update(ts, [&](u8* l) {
        Set en = set_load(l + T_ENABLED); id = first(~en); if (id < 0) return false;
        Set b = bit_of((u32)id); set_store(l + T_ENABLED, en | b); for (u32 o : { T_READY, T_PENDING, T_SIGNALLED, T_WAITING }) set_store(l + o, set_load(l + o) & ~b); return true;
    });
    if (id < 0) return TASK_E | E_AGAIN;                     // callers retry in a loop
    u8* info = P(ts + T_INFO + id * T_INFO_SIZE); if (arg) memcpy(info, P(arg), 16); else memset(info, 0, 16);
    st64(info + 16, elf); st64(info + 24, save ? save | (size - 0x400) >> 11 : 0); if (pattern) memcpy(info + 32, P(pattern), 16); else memset(info + 32, 0, 16);
    in->w[wid].ts->exit_box[id] = box; if (out) st32(P(out), (u32)id);
    line_update(ts, [&](u8* l) { set_store(l + T_PENDING, set_load(l + T_PENDING) | bit_of((u32)id)); return true; }); kick(*in, 1); return OK;
}
HLE(cellSpursCreateTask) { RET(create_task(A32(0), A32(1), A32(2), A32(3), A32(4), A32(5), A32(6), 0)); } // (taskset, id*, elf, save area, its size, LS pattern*, argument*)
HLE(_cellSpursTaskAttributeInitialize) { // (attribute, revision, sdk, elf, save config*, argument*)
    u32 a = A32(0); NEED(a, 16, TASK_E); if (!A32(3)) RET(TASK_E | E_NULL); if (A32(4)) kz_fatal(&ctx, "SPURS task attribute with a context save configuration is not implemented");
    memset(P(a), 0, 256); st32(P(a), A32(3)); if (A32(5)) memcpy(P(a + 16), P(A(5)), 16); RET(OK);
}
// The game imports no function that reads an exit code, so {code, done} is a private layout.
HLE(cellSpursTaskExitCodeInitialize) { NEED(A(0), 8, TASK_E); st64(P(A(0)), 0); RET(OK); }
HLE(cellSpursTaskAttributeSetExitCodeContainer) { NEED(A(0), 16, TASK_E); st32(P(A(0) + 32), A32(1)); RET(OK); }
HLE(cellSpursCreateTaskWithAttribute) { u32 a = A32(2); NEED(a, 16, TASK_E); RET(create_task(A32(0), A32(1), ld32(P(a)), 0, 0, 0, a + 16, ld32(P(a + 32)))); } // (taskset, id*, attribute)
void signal_task(u32 ts, u32 id) {
    u32 wid; Inst* in = taskset_inst(ts, wid); if (!in) kz_fatal(nullptr, "signal to task %u of %08X, which is not a taskset", id, ts);
    line_update(ts, [&](u8* l) { set_store(l + T_SIGNALLED, set_load(l + T_SIGNALLED) | bit_of(id & 127)); return true; }); kick(*in, 1);
}
