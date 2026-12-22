#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <chrono>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include "host.h"
#include "../../runtime/src/gcm.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
u8* g_mem; unsigned short host_io[512];
void kz_log(const char* f, ...) { static bool quiet = [] { const char* e = getenv("QUIET"); return e && *e == '1'; }(); if (quiet) return; va_list v; va_start(v, f); vfprintf(stderr, f, v); va_end(v); fputc('\n', stderr); }
[[noreturn]] void kz_fatal(PPUContext*, const char* f, ...) { va_list v; va_start(v, f); fputs("FATAL: ", stderr); vfprintf(stderr, f, v); va_end(v); fputc('\n', stderr); fflush(nullptr);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 3); for (;;);
#else
    _exit(3);
#endif
}
u32 gcm_io_to_ea(u32 io) { unsigned short e = io >> 20 < 512 ? host_io[io >> 20] : 0xFFFF; return e == 0xFFFF ? 0 : (u32)e << 20 | (io & 0xFFFFF); }
u32 gcm_local(u32 o) { return 0xC0000000 + o; }
u32 gcm_report_ea(u32 dma, u32 o) { if (dma == 0x66626660) return 0xE0001400 + o; return gcm_io_to_ea(o); }
u64 gcm_time_ns() {
#ifdef _WIN32
    LARGE_INTEGER f, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t); return (u64)(t.QuadPart * 1e9 / f.QuadPart);
#else
    using C = std::chrono::steady_clock; return (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(C::now().time_since_epoch()).count();
#endif
}
static std::pair<u32, u32> live[] = { { 0xC0000000, 0x0F900000 }, { 0x20000000, 64 << 20 }, { 0xE0000000, 0x40000 } };
void host_init() {
#ifdef _WIN32
    g_mem = (u8*)VirtualAlloc(nullptr, (1ull << 32) + 0x10000, MEM_RESERVE, PAGE_READWRITE); for (auto [a, n] : live) if (!VirtualAlloc(g_mem + a, n, MEM_COMMIT, PAGE_READWRITE)) kz_fatal(nullptr, "no memory");
#else
    void* p = mmap(nullptr, (1ull << 32) + 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0); if (p == MAP_FAILED) kz_fatal(nullptr, "no memory"); g_mem = (u8*)p;
    for (auto [a, n] : live) if (mprotect(g_mem + a, n, PROT_READ | PROT_WRITE)) kz_fatal(nullptr, "no memory");
#endif
    for (u32 i = 0; i < 512; i++) host_io[i] = i < 64 ? (unsigned short)(0x200 + i) : 0xFFFF;
}
#ifndef HOST_CAPTURE
bool rsx_capturing() { return false; }
void rsx_capture_memory(u32, u32) {}
#endif
void mem_commit(u32 a, u32 n) {
#ifdef _WIN32
    if (!VirtualAlloc(g_mem + a, n, MEM_COMMIT, PAGE_READWRITE)) kz_fatal(nullptr, "no memory at %08X", a);
#else
    const u32 ps = (u32)getpagesize(), s = a & ~(ps - 1); if (mprotect(g_mem + s, (u64)a + n - s, PROT_READ | PROT_WRITE)) kz_fatal(nullptr, "no memory at %08X", a);
#endif
}
#include "../../runtime/src/port_settings.h"
PortSettings port_settings() { return {}; }
float picture_shape() { return 16 / 9.f; }
void timeline(const char*, u32, u32) {}
void thread_critical() {}
bool pad_xbox_prompts() { return false; }
u64 gcm_flips() { return 0; }
void display_window(void*) {}
