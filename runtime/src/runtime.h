// Internal interface between the runtime's translation units.
#pragma once
#include <kz/ppu_ops.h>
#include <atomic>   // the runtime keeps what ppu_ops.h used to bring along (it now uses compiler built-ins only)
#include <bit>
#include <cmath>
#include <cstring>
#include <string>

extern u8* g_mem; // 4 GB guest address space

enum : u32 {
    OK = 0, EAGAIN_ = 0x80010001, EINVAL_ = 0x80010002, ENOSYS_ = 0x80010003, ENOMEM_ = 0x80010004, ESRCH_ = 0x80010005,
    ENOENT_ = 0x80010006, EDEADLK_ = 0x80010008, EPERM_ = 0x80010009, EBUSY_ = 0x8001000A, ETIMEDOUT_ = 0x8001000B,
    EFAULT_ = 0x8001000D, EALIGN_ = 0x80010010
};

struct GuestThread {
    PPUContext ctx{};
    u32 id = 0, stack = 0, stack_size = 0, opd = 0;
    u64 arg = 0;
#ifdef __APPLE__
    std::atomic<s32> prio{1000};
#else
    s32 prio = 1000;
#endif
    std::string name;
    void* handle = nullptr;
    u64 exit_code = 0;
    bool joinable = false;
};

[[noreturn]] void kz_fatal(PPUContext* ctx, const char* fmt, ...);
void kz_log(const char* fmt, ...);
const char* kz_game_attach(const wchar_t* module);   // game_link.cpp: links the game module (nullptr: linked in) and builds kz_func_table; an error, or nullptr
#ifdef __APPLE__
PPUFunc* kz_game_orig(const char* name);
PPUFunc* kz_game_sub(u32 addr);
#endif

// memory.  Guest allocations come back zeroed, as lv2 guarantees.
void mem_init();
void mem_commit(u32 addr, u32 size);
void mem_decommit(u32 addr, u32 size);
u32 mem_alloc(u32 size, u32 align);             // 0 when out of memory
bool mem_free(u32 addr);
void mem_info(u32& total, u32& available);
bool mem_charge(s64 bytes);                      // memory obtained outside mem_alloc; false when over budget
// shared memory objects in 0x30000000..0xC0000000, 64 KB granularity; one object may be mapped at several addresses
void* section_create(u32 size);
void section_close(void* s);
bool section_map(void* s, u32 addr, u32 size, bool readonly); // false when the range is taken or outside the area
void section_unmap(u32 addr, u32 size);

// threads
GuestThread* thread_self();
GuestThread* thread_find(u64 id);
GuestThread* thread_new(u32 opd, u64 arg, s32 prio, u32 stack_size, const char* name, bool joinable);
void thread_start(GuestThread* t);
#ifdef __APPLE__
u32 thread_join(GuestThread* t);
u32 thread_detach(GuestThread* t);
bool mem_readable(u32 addr);
#endif
[[noreturn]] void thread_exit(u64 code);
void profile_start();                           // profile.cpp: KZ_PROFILE
void tls_configure(u32 image, u32 filesz, u32 memsz);
u32 tls_create();                               // guest r13 for a new thread

// Waits for a short time with far better precision than Sleep(), whose 1 us lasts 1 to 2 ms. The engine's physics code polls with sleeps of 1 us.
void thread_critical();                                                // the calling thread decides the frame rate: it should run on the fastest cores
void sleep_us(u64 us); void game_sleep(PPUContext& ctx);

// Calls a guest function through its descriptor on the current thread.
void guest_call(PPUContext& ctx, u32 opd);

using ImportFn = void (*)(PPUContext& ctx, u8* base);
ImportFn import_lookup(const char* name);       // nullptr when not implemented
const char* import_name(u32 nid);               // nullptr when unidentified
void movie_pause_start();                               // movie_pause.cpp
bool movie_paused();
bool syscall_dispatch(PPUContext& ctx, u8* base, u32 num); // false when not implemented
