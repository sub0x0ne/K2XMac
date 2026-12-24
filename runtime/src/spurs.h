// State of the native cellSpurs, shared by spurs.cpp (kernel, tasksets) and spurs_sync.cpp (event flags, queues). See docs/SPURS.md.
#pragma once
#include "spu.h"
#include <bit>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>

// ---- result codes
enum : u32 { CORE_E = 0x80410700, POLICY_E = 0x80410800, TASK_E = 0x80410900,
             E_AGAIN = 1, E_INVAL = 2, E_NOMEM = 4, E_SRCH = 5, E_NOEXEC = 7, E_PERM = 9, E_BUSY = 10, E_STAT = 15, E_ALIGN = 16, E_NULL = 17 };

// ---- guest layouts, as far as SPU programs or engine code depend on them
enum : u32 {
    // CellSpurs
    S_READY = 0x00, S_SIGNAL = 0x70, S_MESSAGE = 0x72, S_NSPUS = 0x76, S_STATE = 0x80, S_ENABLED = 0xB0, S_WKLINFO = 0xB00, S_SIZE = 0x1000,
    // CellSpursTaskset: six 128-bit sets (task 0 is the most significant bit), then fields, then 128 task descriptions
    T_RUNNING = 0x00, T_READY = 0x10, T_PENDING = 0x20, T_ENABLED = 0x30, T_SIGNALLED = 0x40, T_WAITING = 0x50,
    T_SPURS = 0x60, T_ARGS = 0x68, T_WID = 0x74, T_INFO = 0x80, T_INFO_SIZE = 0x30,
    // local store areas filled in by the kernel
    LS_SPURS = 0x1C0, LS_WKL = 0x1D0, LS_CALLS = 0x1E0, LS_POLICY = 0xA00, LS_TASKSET = 0x2700, LS_EXIT_CODE = 0x2FD0, LS_IMAGE = 0x3000,
    // addresses of native routines; no program is ever loaded there
    KERNEL_EXIT = 0x808, KERNEL_SELECT = 0x290, TASK_SYSCALL = 0xA70, TASK_RETURN = 0xA78,
    KERNEL_TAG = 31, WKL_MAX = 16, WKL_SYSTEM = 32
};
enum WklState : u8 { ST_NONE, ST_PREPARING, ST_RUNNABLE, ST_SHUTTING_DOWN, ST_REMOVABLE };

// ---- 128-bit task sets in guest order
struct Set { u64 hi = 0, lo = 0; };
inline Set set_load(const u8* p) { return { ld64((u8*)p), ld64((u8*)p + 8) }; }
inline void set_store(u8* p, Set s) { st64(p, s.hi); st64(p + 8, s.lo); }
inline Set operator&(Set a, Set b) { return { a.hi & b.hi, a.lo & b.lo }; }
inline Set operator|(Set a, Set b) { return { a.hi | b.hi, a.lo | b.lo }; }
inline Set operator~(Set a) { return { ~a.hi, ~a.lo }; }
inline bool any(Set a) { return a.hi | a.lo; }
inline u32 count(Set a) { return (u32)(std::popcount(a.hi) + std::popcount(a.lo)); }
inline Set bit_of(u32 n) { return n < 64 ? Set{ 1ull << (63 - n), 0 } : Set{ 0, 1ull << (127 - n) }; }
inline int first(Set a) { return a.hi ? std::countl_zero(a.hi) : a.lo ? 64 + std::countl_zero(a.lo) : -1; }
inline Set after(u32 n) { Set b = bit_of(n); return n < 64 ? Set{ b.hi - 1, ~0ull } : Set{ 0, b.lo - 1 }; } // all tasks behind n

// ---- native state
struct Inst; struct Worker;
struct Task {                        // a task with a context save area: it can wait, so it owns a local store and a host stack
    SpuThread* spu = nullptr; void* fiber = nullptr; Worker* on = nullptr; u32 entry = 0; const kz::SpuProgram* program = nullptr;
};
struct Taskset { u32 ea = 0; Task* tasks[128] = {}; u32 exit_box[128] = {}; u32 last = 127; };
struct Workload {
    WklState state = ST_NONE; u8 prio[8] = {}; u32 max_cont = 8; u32 group = 0; /* the workers that take it: G_SPU, G_TASKS */ u32 module = 0, size = 0; u64 arg = 0; u32 unique = 0;
    std::unique_ptr<Taskset> ts;     // null for a policy module workload
    u32 cont = 0;                    // SPUs running it or about to
    u32 claiming = 0;                // tasksets: workers on their way that have not taken a task yet
    u32 idle_request = 0, name_ea = 0, cls_ea = 0;
    u64 open_since = 0;              // since when somebody waits for feeder workloads (ms)
};
struct PortSem { std::mutex m; std::condition_variable cv; u64 n = 0; };
struct Port { u32 queue = 0; std::shared_ptr<PortSem> sem; bool used = false; };
enum After { A_EXIT, A_YIELD, A_WAIT };
enum Group : u32 { G_SPU, G_TASKS, GROUPS }; // the SPUs the engine asked for; tasks, and the jobs that are set aside
struct Worker {                      // one virtual SPU
    Inst* in = nullptr; u32 index = 0, id = 0; u32 group = G_SPU, num = 0; /* num: the SPU number programs see, unique within the group, below 6 */ SpuThread* spu = nullptr; std::atomic<SpuThread*> active{ nullptr }; void* thread = nullptr; void* fiber = nullptr; u32 tid = 0; // Windows' thread id
    int wid = -1, next = -1;         // workload it runs; workload a poll has decided on
    After after = A_EXIT; const kz::SpuProgram* policy = nullptr; const kz::SpuProgram* job = nullptr; u32 job_base = 0, rotate = 0;
    struct Plugin { const kz::SpuProgram* p = nullptr; u32 base = 0; } plugins[4]; u32 plugin_next = 0; // modules that a job has loaded beside itself
};
struct Inst {
    u32 ea = 0, nspus = 0, task_workers = 0; s32 spu_prio = 0, ppu_prio = 0; bool exit_if_no_work = false; std::string prefix;
    std::mutex m; std::condition_variable changed;          // m guards workloads and scheduling decisions
    Workload w[WKL_MAX]; u32 unique = 0;
    std::atomic<u32> fed_by[WKL_MAX] = {};                    // for each workload, the job lists and tasksets whose programs have added jobs to it (a bit for each)
    std::atomic<u64> feeders[16] = {};                        // the tasks among them: workload fed << 32 | address of the task's program
    std::vector<std::unique_ptr<Worker>> workers;
    struct Bell { alignas(64) std::atomic<u32> epoch{ 0 }; std::atomic<u32> sleepers{ 0 }; } bells[GROUPS]; // one per group: work for one does not wake the others
    std::atomic<bool> quit{ false };
    std::atomic<u64> jobs{ 0 }, tasks_run{ 0 };
    std::mutex port_lock; Port ports[64];
};
Inst* find_inst(u32 ea);
Inst* taskset_inst(u32 taskset, u32& wid);      // nullptr if it is not an attached taskset
void kick(Inst& in, u32 workers, u32 groups = ~0u); // something became runnable for these groups (a bit for each)
void signal_task(u32 taskset, u32 id);

// ---- argument checks of library functions
#define NEED(p, al, base) do { if (!(u32)(p)) RET((base) | E_NULL); if ((u32)(p) & ((al) - 1)) RET((base) | E_ALIGN); } while (0)
#define INST(var, a) NEED(a, 128, CORE_E); Inst* var = find_inst((u32)(a)); if (!var) RET(CORE_E | E_STAT)
#define TASKSET(var, wid, a) NEED(a, 128, TASK_E); u32 wid = 0; Inst* var = taskset_inst((u32)(a), wid); if (!var) RET(TASK_E | E_STAT)
#define WKL(in, n) if ((n) >= WKL_MAX) RET(POLICY_E | E_INVAL); std::unique_lock lock((in)->m); Workload& w = (in)->w[n]; if (w.state == ST_NONE) RET(POLICY_E | E_SRCH)
