// Chooses the renderer, and captures the command stream for tools/rsxreplay.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#pragma comment(lib, "dbghelp.lib")
#elif defined(__APPLE__)
#include <pthread.h>
#endif
#include "rsx_backend.h"
#include "gcm.h"
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <ctime>
#include <filesystem>
#include <string>
#include <algorithm>
#include <vector>
#include <chrono>
#include <thread>
#include <unordered_map>

static const RsxBackend* be = &rsx_vulkan;

// ---- capture: records {u32 type, u32 a, u32 b, u32 bytes, data}, host byte order. Memory goes before the method that reads it.
enum : u32 { REC_METHOD = 1, REC_MEMORY = 2, REC_FLIP = 3, REC_SYNC = 4, REC_IO = 5, REC_TICK = 6, REC_REG = 7 };
static FILE* cap; static const char* cap_path; static u32 cap_from, cap_flips = 1, flips_seen; static u32 shadow[0x4000]; static bool shadow_set[0x4000];
static u32 vp_code[2048], vp_at, vp_const[2048], const_at;              // uploads go through moving windows, so they are tracked apart
static std::unordered_map<u32, u64> cap_pages; static u16 cap_io[512];
bool rsx_capturing() { return cap != nullptr; }
static void rec(u32 type, u32 a, u32 b, const void* d = nullptr, u32 n = 0) { u32 h[4] = { type, a, b, n }; fwrite(h, 4, 4, cap); if (n) fwrite(d, 1, n, cap); }
static void cap_map() { for (u32 i = 0; i < 512; i++) { u16 e = (u16)(gcm_io_to_ea(i << 20) >> 20); if (e != cap_io[i]) rec(REC_IO, i, cap_io[i] = e); } }
void rsx_capture_memory(u32 ea, u32 size) {
    if (!cap) return;
    cap_map();
    for (u32 p = ea & ~0xFFFu; p < ea + size && p >= (ea & ~0xFFFu); p += 4096) {
        u64 h = 0x9E3779B97F4A7C15ull, w; for (u32 i = 0; i < 4096; i += 8) { memcpy(&w, g_mem + p + i, 8); h = (h ^ w) * 0xFF51AFD7ED558CCDull; h ^= h >> 32; }
        auto [it, fresh] = cap_pages.emplace(p, h); if (fresh || it->second != h) { it->second = h; rec(REC_MEMORY, p, 4096, g_mem + p, 4096); }
    }
}
static void shadow_method(u32 m, u32 v) {
    shadow[m >> 2 & 0x3FFF] = v; shadow_set[m >> 2 & 0x3FFF] = true;
    if (m == 0x1E9C) vp_at = v * 4; else if (m >= 0xB80 && m < 0xC00) vp_code[vp_at++ & 2047] = v;
    else if (m == 0x1EFC) const_at = v * 4; else if (m >= 0x1F00 && m < 0x1F80) vp_const[const_at++ & 2047] = v;
}
static void cap_start() {
    cap = fopen(cap_path, "wb"); if (!cap) kz_fatal(nullptr, "cannot write the capture %s", cap_path);
    fwrite("KZC1", 1, 4, cap); cap_pages.clear(); memset(cap_io, 0, sizeof cap_io); cap_map();
    for (u32 i = 0; i < 0x4000; i++) if (shadow_set[i]) rec(REC_REG, i * 4, shadow[i]); // state set before the capture began
    rec(REC_METHOD, 0x1E9C, 0); for (u32 w : vp_code) rec(REC_METHOD, 0xB80, w);
    rec(REC_METHOD, 0x1EFC, 0); for (u32 w : vp_const) rec(REC_METHOD, 0x1F00, w);
    rec(REC_METHOD, 0x1E9C, vp_at / 4); rec(REC_METHOD, 0x1EFC, const_at / 4);
    kz_log("gpu: capturing %u flips to %s", cap_flips, cap_path);
}
// KZ_BUGS=dir: F9 writes a picture of the next frame and a capture of two frames there.
namespace rsx { extern std::atomic<bool> kz_bug_key; extern std::string kz_shot_now; extern bool kz_shot_more; }
static const char* bug_dir; static void cap_start();
static void bug_key() {
    static std::string file; if (!bug_dir || cap || !rsx::kz_bug_key.exchange(false)) return; time_t t = time(nullptr); tm b{};
#ifdef _WIN32
    localtime_s(&b, &t);
#else
    localtime_r(&t, &b);
#endif
    char n[64]; strftime(n, sizeof n, "/bug_%Y%m%d_%H%M%S", &b);
    file = std::string(bug_dir) + n; rsx::kz_shot_now = file + ".bmp"; rsx::kz_shot_more = true; file += ".kzc"; cap_path = file.c_str(); cap_from = flips_seen; cap_flips = 2; cap_start();
}
static void cap_stop() { if (cap) { fclose(cap); cap = nullptr; kz_log("gpu: capture finished"); } }

// Says where the queue thread is when it stops making progress.
static std::atomic<u64> beat{ 0 }; static std::atomic<u32> now_m{ 0 }, now_v{ 0 };
#ifdef _WIN32
static void gpu_stacks() { // host stacks of the threads named "gpu ..."; names need a build with debug information
    HANDLE p = GetCurrentProcess(), snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 e{ sizeof e }; SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); SymInitialize(p, nullptr, TRUE);
    for (BOOL ok = Thread32First(snap, &e); ok; ok = Thread32Next(snap, &e)) {
        if (e.th32OwnerProcessID != GetCurrentProcessId() || e.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE t = OpenThread(THREAD_ALL_ACCESS, FALSE, e.th32ThreadID); PWSTR name = nullptr; if (!t) continue;
        if (SUCCEEDED(GetThreadDescription(t, &name)) && name && !wcsncmp(name, L"gpu", 3)) {
            u64 pc[24]; int n = 0; SuspendThread(t); CONTEXT c{}; c.ContextFlags = CONTEXT_FULL; GetThreadContext(t, &c); STACKFRAME64 f{}; f.AddrPC = { c.Rip, 0, AddrModeFlat }; f.AddrFrame = { c.Rbp, 0, AddrModeFlat }; f.AddrStack = { c.Rsp, 0, AddrModeFlat };
            while (n < 24 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, p, t, &f, &c, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) && f.AddrPC.Offset) pc[n++] = f.AddrPC.Offset;
            ResumeThread(t); fprintf(stderr, "%ls:", name);
            for (int i = 0; i < n; i++) { alignas(SYMBOL_INFO) char b[sizeof(SYMBOL_INFO) + 256]; auto* s = (SYMBOL_INFO*)b; s->SizeOfStruct = sizeof *s; s->MaxNameLen = 255; DWORD64 d = 0; IMAGEHLP_LINE64 l{ sizeof l }; DWORD ld; bool line = SymGetLineFromAddr64(p, pc[i], &ld, &l); fprintf(stderr, " %s%s%s%s", SymFromAddr(p, pc[i], &d, s) ? s->Name : "?", line ? ":" : "", line ? std::to_string(l.LineNumber).c_str() : "", i + 1 < n ? " <" : "\n"); }
        }
        LocalFree(name); CloseHandle(t);
    }
    CloseHandle(snap); fflush(stderr);
}
// KZ_GPU_PROFILE=seconds: after that time, samples the queue thread for 10 seconds and prints where it was, by source line of the renderer.
static void profile(double after) {
    std::this_thread::sleep_for(std::chrono::duration<double>(after)); HANDLE p = GetCurrentProcess(), snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0), t = nullptr; THREADENTRY32 e{ sizeof e }; SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); SymInitialize(p, nullptr, TRUE);
    for (BOOL ok = Thread32First(snap, &e); ok && !t; ok = Thread32Next(snap, &e)) { if (e.th32OwnerProcessID != GetCurrentProcessId()) continue; HANDLE h = OpenThread(THREAD_ALL_ACCESS, FALSE, e.th32ThreadID); PWSTR n = nullptr; if (h && SUCCEEDED(GetThreadDescription(h, &n)) && n && !wcscmp(n, L"gpu queue")) t = h; LocalFree(n); }
    if (!t) return; std::unordered_map<std::string, int> hits; int total = 0; alignas(SYMBOL_INFO) static char b[sizeof(SYMBOL_INFO) + 256]; auto* s = (SYMBOL_INFO*)b; s->SizeOfStruct = sizeof *s; s->MaxNameLen = 255;
    for (auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10); std::chrono::steady_clock::now() < end; std::this_thread::sleep_for(std::chrono::milliseconds(2))) {
        u64 pc[12]; int n = 0; SuspendThread(t); CONTEXT c{}; c.ContextFlags = CONTEXT_FULL; GetThreadContext(t, &c); STACKFRAME64 f{}; f.AddrPC = { c.Rip, 0, AddrModeFlat }; f.AddrFrame = { c.Rbp, 0, AddrModeFlat }; f.AddrStack = { c.Rsp, 0, AddrModeFlat };
        while (n < 12 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, p, t, &f, &c, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) && f.AddrPC.Offset) pc[n++] = f.AddrPC.Offset;
        ResumeThread(t); std::string key; int kept = 0; for (int i = 0; i < n && kept < 3; i++) { DWORD64 d; DWORD ld; IMAGEHLP_LINE64 l{ sizeof l }; bool line = SymGetLineFromAddr64(p, pc[i], &ld, &l); const char* name = SymFromAddr(p, pc[i], &d, s) ? s->Name : "?"; if (i && !strstr(name, "rsx")) continue; key += (key.empty() ? "" : " < ") + std::string(name) + (line ? ":" + std::to_string(l.LineNumber) : ""); kept++; }
        hits[key]++; total++;
    }
    std::vector<std::pair<int, std::string>> v; for (auto& [k, n] : hits) v.push_back({ n, k }); std::sort(v.rbegin(), v.rend()); fprintf(stderr, "gpu queue profile, %d samples\n", total); for (size_t i = 0; i < v.size() && i < 45; i++) fprintf(stderr, "%5.1f%% %s\n", 100.0 * v[i].first / total, v[i].second.c_str()); fflush(stderr);
}
#else
static void gpu_stacks() {}
static void profile(double) {}
#endif
static void watchdog() { for (u64 last = 0;;) { std::this_thread::sleep_for(std::chrono::seconds(10)); u64 b = beat; if (b == last && b) kz_log("gpu: the queue thread has been inside one command for 10 seconds (method %04X = %08X, flip %u)", now_m.load(), now_v.load(), flips_seen), gpu_stacks(); last = b; } }
void rsx_init() {
    std::thread(watchdog).detach(); if (const char* e = getenv("KZ_GPU_PROFILE")) std::thread(profile, atof(e)).detach();
    const char* e = getenv("KZ_GPU"); if (e && *e) { if (!strcmp(e, "null")) be = &rsx_null; else if (!strcmp(e, "vulkan")) be = &rsx_vulkan; else kz_fatal(nullptr, "KZ_GPU=%s: expected vulkan or null", e); }
    cap_path = getenv("KZ_CAPTURE"); if (const char* f = getenv("KZ_CAPTURE_FROM")) cap_from = atoi(f); if (const char* f = getenv("KZ_CAPTURE_FLIPS")) cap_flips = atoi(f);
    if ((bug_dir = getenv("KZ_BUGS")) && !cap_path) { std::error_code ec; std::filesystem::create_directories(bug_dir, ec); cap_path = ""; cap_from = ~0u; } else bug_dir = nullptr;
    be->init(); if (cap_path && !cap_from) cap_start();
}
static bool replaying; // commands that were set aside have been noted already
void rsx_method(u32 m, u32 v) {
    now_m.store(m, std::memory_order_relaxed); now_v.store(v, std::memory_order_relaxed); beat.store(beat.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    if (cap_path) {
        if (!replaying) shadow_method(m, v); be->method(m, v); if (cap) rec(REC_METHOD, m, v); // after the call: memory it read is already in the file
    } else be->method(m, v);
}
void rsx_methods(u32 m, const u32* w, u32 n, bool same) {
    if (cap) { for (u32 i = 0; i < n; i++) rsx_method(same ? m : m + i * 4, __builtin_bswap32(w[i])); return; }
    now_m.store(m, std::memory_order_relaxed); beat.store(beat.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); if (cap_path && !replaying) for (u32 i = 0; i < n; i++) shadow_method(same ? m : m + i * 4, __builtin_bswap32(w[i]));
    be->methods(m, w, n, same);
}
bool rsx_aside_begin(const u32* mv, u32 n) {
    if (!be->aside_begin || cap || (cap_path && !bug_dir) || rsx::kz_bug_key) return false; if (!be->aside_begin(mv, n)) return false;
    if (cap_path) for (u32 i = 0; i < n; i++) shadow_method(mv[i * 2], mv[i * 2 + 1]); return true;
}
void rsx_aside_play(bool begin) { replaying = begin; be->aside_play(begin); }
void rsx_sync() { be->sync(); if (cap) rec(REC_SYNC, 0, 0); }
static void frame_time() { // the same measure for every renderer
    static u64 last; static std::vector<float> times; u64 now = gcm_time_ns(); if (last) times.push_back((now - last) / 1e6f); last = now; if (times.size() < 300) return;
    std::sort(times.begin(), times.end()); double sum = 0; for (float x : times) sum += x;
    kz_log("gpu: last 300 frames: %.2f ms on average (%.1f fps), median %.2f, 95%% %.2f, 99%% %.2f, longest %.1f; flip %u", sum / 300, 300000 / sum, times[150], times[285], times[297], times[299], flips_seen); times.clear();
}
void rsx_flip(u32 offset, u32 pitch, u32 w, u32 h) {
    frame_time();
    now_m = 0xE944; beat++; flips_seen++; be->flip(offset, pitch, w, h); if (!cap_path) return;
    if (cap) { u32 d[2] = { w, h }; rec(REC_FLIP, offset, pitch, d, 8); }
    if (cap && flips_seen >= cap_from + cap_flips) cap_stop(); else if (!cap && flips_seen == cap_from && !bug_dir) cap_start(); if (!replaying) bug_key(); // a capture starts where the commands run in order
}
void rsx_tick(int why) {
    static bool named;
    if (!named) {
        named = true;
#ifdef _WIN32
        SetThreadDescription(GetCurrentThread(), L"gpu queue");
#elif defined(__APPLE__)
        pthread_setname_np("gpu queue");
#endif
    }
    now_m = 0xFFFF0000 + why; beat++; be->tick(why); if (cap && why != RSX_IDLE) rec(REC_TICK, why, 0);
}
void rsx_report() { cap_stop(); be->report(); }
bool rsx_release(u32 ea, u32 v) { bool later = be->release(ea, v); if (cap) rec(REC_SYNC, 0, 0); return later; }
void rsx_discard(u32 ea, u32 size) { be->discard(ea, size); }
