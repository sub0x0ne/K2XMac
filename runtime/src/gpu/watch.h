// Tracks who holds the newest copy of guest memory, with page protection. Checks on the draw path cost a few compares; only a write
// to memory that the renderer has cached, or any access to memory whose newest content is on the GPU, costs a fault.
#pragma once
#include "shader.h"
#include <atomic>
#include <functional>

namespace rsx {
#if defined(__APPLE__) && defined(__aarch64__)
constexpr u32 WATCH_PAGE_SHIFT = 14;                                   // Apple Silicon host page size is 16 KB
#else
constexpr u32 WATCH_PAGE_SHIFT = 12;                                   // 4 KB host pages
#endif
constexpr u32 WATCH_PAGE_SIZE = 1u << WATCH_PAGE_SHIFT;
constexpr u32 WATCH_PAGE_MASK = WATCH_PAGE_SIZE - 1;
extern std::atomic<u32> watch_epoch;                                   // changes whenever any page generation changes
void watch_init(void (*flush_page)(u32 ea), bool (*holds)(u32 ea));  // holds: is this address a texel of a surface whose newest content is on the GPU?
                                                                                                 // flush_page runs on the queue thread: bring this GPU-owned page back to guest memory
// Generation sum of a range. With arm, pages become write-protected first, so every later change is seen. Pages that change all the
// time are left unprotected; hot reports them, and their content has to be compared instead.
u64 watch_sum(u32 ea, u32 size, bool arm, bool& hot);
bool watch_arm(u32 ea, u32 size);                                       // write-protects the range; false when part of it changes all the time
void watch_wake();                                                     // threads that wait for pages look again
void watch_cool(u32 ea, u32 size);                                     // forget that these pages were written often: they may be protected again
u32 watch_gen(u32 ea);                                                 // generation of one page
void watch_gpu_owned(u32 ea, u32 size);                                // newest content is on the GPU: guest access faults until watch_guest_owned
void watch_guest_owned(u32 ea, u32 size, bool readonly);               // the renderer has put the content back (readonly: the GPU copy is still equal)
bool watch_is_gpu_owned(u32 ea, u32 size);
void watch_write_begin(u32 ea, u32 size);                              // the renderer itself is about to write guest memory
void watch_peek(u32 ea, u32 size, const std::function<void()>& f);     // f may read the range, also what the GPU owns: old bytes there. Nothing changes hands
void watch_discard(u32 ea, u32 size);                                  // any thread: memory was released or replaced
void watch_reclose();                                                  // queue thread: protects pages again that it had to open for itself
void watch_service();                                                  // queue thread: answer waiting guest threads
extern std::atomic<u32> watch_waiting;                                 // guest threads waiting for watch_service
extern std::atomic<u64> stat_write_faults, stat_read_faults;
u64 hash_bytes(const void* p, size_t n);
}
