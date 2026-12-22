#pragma once
#include "spurs.h"
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" void kz_swap_stack(void** previous, void* next);
extern "C" void kz_task_entry();

namespace spurs_host {
// Unlike PPU fibers, a suspended task can be resumed on a different worker.
// Keep its stack on the task, never in host thread-local storage.
struct Stack {
    static constexpr size_t size = 8 << 20;
    void* mapping;
    void* saved;
    Stack(Task* task, void (*entry)(void*)) {
        mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mapping == MAP_FAILED || mprotect(mapping, getpagesize(), PROT_NONE))
            kz_fatal(nullptr, "cannot create SPURS task stack");
        auto* frame = reinterpret_cast<u64*>(static_cast<u8*>(mapping) + size - 176);
        frame[0] = reinterpret_cast<u64>(task);   // x19
        frame[1] = reinterpret_cast<u64>(entry);  // x20
        frame[11] = reinterpret_cast<u64>(&kz_task_entry);
        frame[20] = kz::arm::fpcr();
        saved = frame;
    }
    ~Stack() { munmap(mapping, size); }
};
inline void destroy(void* stack) { delete static_cast<Stack*>(stack); }
inline void resume(Task& t) { kz_swap_stack(&t.on->fiber, static_cast<Stack*>(t.fiber)->saved); }
inline void suspend(Task& t) { kz_swap_stack(&static_cast<Stack*>(t.fiber)->saved, t.on->fiber); }
inline u32 worker_label(Worker& w) { return w.index; }
inline void join(Worker& w) {
    if (pthread_join(static_cast<pthread_t>(w.thread), nullptr)) kz_fatal(nullptr, "SPURS join failed");
}
} // namespace spurs_host
