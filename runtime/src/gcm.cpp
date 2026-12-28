// cellGcm: graphics memory map, command queue reader, flips and vertical sync.
// The engine writes RSX methods into a ring in its own memory; fifo_main reads them on a host thread. Synchronisation
// methods act here. Everything else goes to rsx_method(), which is where the Vulkan renderer attaches.
#include "hle.h"
#include "gcm.h"
#include "cpus.h"
#include "gpu/post.h"
#include "rsx_backend.h"
#ifdef KZ_HEADLESS
#include <chrono>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif
#ifdef KZ_UPSTREAM_GPU
#include "port_settings.h"
#include "display_sync.h"
#include <pthread.h>
#endif
#else
#include "port_settings.h"
#include "display_sync.h"
#include "kbm.h"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#endif
#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>
#ifndef KZ_HEADLESS
#pragma comment(lib, "winmm.lib")
#endif

static constexpr u32 LOCAL = 0xC0000000, LOCAL_SIZE = 0x0F900000;       // 249 MB, what the retail driver exposes
static constexpr u32 DRV = 0xE0000000;                                  // driver-owned guest memory
static constexpr u32 CONTROL = DRV + 0x40, LABELS = DRV + 0x10000, REPORTS = LABELS + 0x1400;
static constexpr u32 IO_TABLE = DRV + 0x20000, EA_TABLE = DRV + 0x24000, DESC = DRV + 0x28000;
static constexpr u32 DRV_SIZE = 0x40000;
static constexpr u32 M_FLIP = 0xE944, M_USER = 0xE948;                  // private methods emitted below, outside the hardware range used by games

static u32 io_size, cmd_begin, cmd_size;
static std::mutex map_lock;
static std::atomic<bool> up{ false };
struct Buf { u32 offset, pitch, w, h; };
static Buf bufs[8];
static std::atomic<u32> h_vblank{ 0 }, h_flip{ 0 }, h_user{ 0 }, h_graphics{ 0 }, h_queue{ 0 };
static std::atomic<u32> flip_mode{ 2 };                                 // 1 = follow the display, 2 = immediately
static std::atomic<u64> vblanks{ 0 }, flips{ 0 };
#ifdef KZ_HEADLESS
static std::atomic<bool> vblank_event;
static void notify_interrupt() { vblank_event.store(true); vblank_event.notify_one(); }
#else
static HANDLE vblank_event;
static void notify_interrupt() { SetEvent(vblank_event); }
#endif

static std::atomic_ref<u32> ctl(u32 o) { return std::atomic_ref<u32>(*(u32*)P(CONTROL + o)); } // 0 put, 4 get, 8 reference

u32 gcm_io_to_ea(u32 io) { u16 e = ld16(P(EA_TABLE + (io >> 20) * 2)); return io >> 20 >= 512 || e == 0xFFFF ? 0 : (u32)e << 20 | (io & 0xFFFFF); }
u32 gcm_local(u32 off) { return LOCAL + off; }
// A mapping is undone as a whole, as libgcm does: by its first IO megabyte (cellGcmUnmapIoAddress) or its first main memory megabyte (cellGcmUnmapEaIoAddress).
// Undoing only the first megabyte leaked the rest: the game maps the same 54 MB again at every load, and after about nine loads the 512 MB of IO space were
// full, the next mapping failed, and from then on draws whose vertices lay there were left out (white ground under a window, 15 December).
static u32 map_runs[512];                                              // by first IO megabyte: megabytes in that mapping, 0 = no mapping starts there
static u32 map_io(u32 ea, u32 io, u32 size) {
    if ((ea | io | size) & 0xFFFFF || !size || (u64)io + size > 0x20000000) return 0x802100FF;
    std::lock_guard g(map_lock); map_runs[io >> 20] = size >> 20;
    for (u32 i = 0; i < size >> 20; i++) { st16(P(IO_TABLE + ((ea >> 20) + i) * 2), (u16)((io >> 20) + i)); st16(P(EA_TABLE + ((io >> 20) + i) * 2), (u16)((ea >> 20) + i)); }
    return OK;
}
static u32 unmap_io(u32 io) {
    const u32 first = io >> 20; if (io & 0xFFFFF || first >= 512 || ld16(P(EA_TABLE + first * 2)) == 0xFFFF) return 0x802100FF;
    std::lock_guard g(map_lock); const u32 n = std::max(map_runs[first], 1u); map_runs[first] = 0;
    for (u32 i = first; i < first + n && i < 512; i++) { const u16 e = ld16(P(EA_TABLE + i * 2)); if (e == 0xFFFF) continue; st16(P(EA_TABLE + i * 2), 0xFFFF); if (ld16(P(IO_TABLE + e * 2)) == i) st16(P(IO_TABLE + e * 2), 0xFFFF); }
    return OK;
}

// Native functions callable from guest code: descriptors point at unused words inside import stubs.
u32 native_descriptor(PPUFunc* f) {
    static std::mutex m; static u32 n; std::lock_guard g(m);
    if (n >= kz_import_count || n >= (DRV + DRV_SIZE - DESC) / 8) kz_fatal(nullptr, "out of native descriptors");
#ifdef KZ_HEADLESS
    // Decoder callbacks may be registered before GCM initializes driver memory.
    // mprotect on the later, overlapping driver commit preserves these bytes.
    if (!n) mem_commit(DESC, DRV + DRV_SIZE - DESC);
#endif
    u32 code = kz_imports[n].stub + 4, d = DESC + n++ * 8;
    if (code < kz_text_begin || code >= kz_text_end || (code & 3)) kz_fatal(nullptr, "invalid native descriptor slot");
    if (kz_func_table[(code - kz_text_begin) / 4]) kz_fatal(nullptr, "native descriptor slot %08X is taken", code);
    kz_func_table[(code - kz_text_begin) / 4] = f; st32(P(d), code); st32(P(d + 4), 0); return d;
}

// ---- interrupt handlers run on one guest thread, like the console's
static void call1(PPUContext& c, u32 fn, u64 a) { if (fn) { c.r[3] = a; guest_call(c, fn); } }
static std::mutex intr_lock; static u32 pending_flips; static std::vector<u32> pending_user;
static std::atomic<u64> vblank_skip{ 0 }; void gcm_skip_vblanks() { vblank_skip = vblanks.load(); } // the game stood still (movie_pause.cpp): the blanks meanwhile are not its
static bool counts_two(int fps) { return fps == 30 || fps == 45; } // the engine's own count of two blanks a frame
// CUTSCENE FRAME RATE ORIGINAL (cut_fps 30): cut scenes, and 2 s after one ends, run at the console's 30 frames a second whatever FRAME RATE says. The game was
// only ever run so; faster, the Landing Bay scenes of The Cruiser freed something a character still held (docs/STATUS.md, 19 December 2026). The 2 s cover the
// moment between two cut scenes in which the game plays for a few frames. UNLOCKED (1): cut scenes at FRAME RATE.
static int game_fps() {
#if defined(KZ_HEADLESS) && !defined(KZ_UPSTREAM_GPU)
    return 30; // emulate the console clock without a window
#elif defined(KZ_HEADLESS)
    const PortSettings p = port_settings();
    const bool fmv = p.fps != 30 && movie_video_active();
    if (static std::atomic<bool> was_fmv{ false }; was_fmv.exchange(fmv) != fmv)
        kz_log("frame rate: %s", fmv ? "30 for FMV playback" : "as chosen again");
    return fmv ? 30 : p.fps;
#else
    const PortSettings p = port_settings(); static std::atomic<u64> last_cut{ 0 }; const u64 now = GetTickCount64(); if (p.cut_fps == 30 && p.fps != 30 && kbm_cut_scene()) last_cut = now;
    const bool cut = p.cut_fps == 30 && p.fps != 30 && now - last_cut < 2000; if (static std::atomic<bool> was{ false }; was.exchange(cut) != cut) kz_log("frame rate: %s", cut ? "30 for a cut scene" : "as chosen again"); return cut ? 30 : p.fps;
#endif
}
// ---- INPUT DELAY: REDUCED, input read just in time (Reflex-style frame pacing, K2XPC 1.0.4)
// The engine starts a frame when the GPU finishes the last one, reads input for its camera, and submits commands
// 1-2 ms later. Without JIT pacing, those commands sit waiting until the vertical blank releases the frame.
// input_soon() waits right before the camera reads input until just before that blank minus the 95th-percentile
// camera->flip work time and an adaptive safety margin. UNCAPPED, FMV playback, and KZ_JIT=0 skip the wait.
static std::atomic<u64> game_flip_n{ 0 }; static std::mutex jit_lock;
static double last_game_flip = 0, last_release = 0, period = 0, flip_gap = 0, camera_at = 0, margin = .6, work[30];
static u32 works, lates, jit_frames;
#ifdef __APPLE__
static void mac_wait_ns(u64 delta_ns) {
    if (!delta_ns) return;
    static const double ticks_per_ns = [] {
        mach_timebase_info_data_t tb{};
        mach_timebase_info(&tb);
        return (tb.numer && tb.denom) ? double(tb.denom) / double(tb.numer) : 1.0;
    }();
    mach_wait_until(mach_absolute_time() + u64(double(delta_ns) * ticks_per_ns));
}
#endif
static double mono_ms() {
#ifdef __APPLE__
    return gcm_time_ns() * 1e-6;
#else
    using Clock = std::chrono::steady_clock;
    static const auto t0 = Clock::now();
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
#endif
}
static bool jit_on() {
    static const bool off = [] { const char* e = getenv("KZ_JIT"); return e && *e == '0'; }();
#if defined(KZ_HEADLESS) && !defined(KZ_UPSTREAM_GPU)
    return false;
#else
    return !off && port_settings().direct_input && game_fps() != -1 && !movie_video_active();
#endif
}
static bool jit_log() { static const bool log = getenv("KZ_JIT_LOG") != nullptr; return log; }
static void jit_blank() {
    std::lock_guard g(jit_lock);
    const double now = mono_ms();
    if (last_release > 0) { const double gap = now - last_release; if (gap > 3 && gap < 60) period = period > 0 ? period * .9 + gap * .1 : gap; }
    last_release = now;
    if (camera_at == 0) return;
    const bool late = last_game_flip < camera_at;
    lates += late;
    if (++jit_frames == 60) {
        margin = lates > 3 ? std::min(margin + .3, 3.0) : lates == 0 ? std::max(margin - .05, .4) : margin;
        lates = jit_frames = 0;
    }
    if (jit_log()) kz_log("jit: %s %.2f ms before the blank, margin %.2f ms", late ? "late, camera" : "flip", now - (late ? camera_at : last_game_flip), margin);
    camera_at = 0;
}
static void jit_game_flip() {
    std::lock_guard g(jit_lock);
    const double now = mono_ms();
    if (last_game_flip > 0) {
        const double gap = now - last_game_flip;
        if (gap > 3 && gap < 100) flip_gap = flip_gap > 0 ? flip_gap * .8 + gap * .2 : gap;
    }
    last_game_flip = now;
    game_flip_n.fetch_add(1, std::memory_order_relaxed);
    if (camera_at > 0 && now - camera_at < 30) work[works++ % 30] = now - camera_at;
}
void input_soon() {
    static u64 done = ~0ull;
    const u64 k = game_flip_n.load(std::memory_order_relaxed);
    if (k == done) return;
    done = k;
    double until = 0;
    if (jit_on()) {
        std::lock_guard g(jit_lock);
        const double now = mono_ms();
        if (period > 0 && works >= 10 && now - last_release < 4 * period) {
            double w[30];
            const u32 m = std::min<u32>(works, 30);
            std::copy(work, work + m, w);
            std::sort(w, w + m);
            const double cpu_need = w[m * 95 / 100];
            const double gpu_ms = gcm_gpu_frame_us.load(std::memory_order_relaxed) * 1e-3;
            // Include GPU frame time so GPU-bound scenes (e.g. 1080p on Apple Silicon) don't
            // delay frame submission right up against VSync and miss the refresh.
            const double need = cpu_need + gpu_ms + margin;
            const bool behind = flip_gap > period * 1.12;
            double blank = last_release + period;
            while (blank < now) blank += period;
            if (!behind && need < period * .85 && blank - need > now + .2 && blank - need - now < period * .8)
                until = blank - need;
        }
    }
    if (until > 0) {
        const double d = until - mono_ms();
        timeline("input wait", (u32)(d * 1000));
#ifdef __APPLE__
        if (d > .15) mac_wait_ns(u64((d - .1) * 1000000.0));
#else
        if (d > .8) {
            const auto sleep_ns = std::chrono::nanoseconds(s64((d - .45) * 1000000.0));
            std::this_thread::sleep_for(sleep_ns);
        }
#endif
        while (mono_ms() < until) _mm_pause();
        if (jit_log()) kz_log("jit: input %.2f ms later", d);
    }
    std::lock_guard g(jit_lock);
    camera_at = mono_ms();
}

static PPU_FUNC(interrupt_main) {
    for (u64 seen = vblanks;;) {
        if (u64 s = vblank_skip.exchange(0); s > seen) seen = s;
#ifdef KZ_HEADLESS
        while (!vblank_event.exchange(false)) vblank_event.wait(false);
#else
        WaitForSingleObject(vblank_event, INFINITE);
#endif
        u32 f; std::vector<u32> us; { std::lock_guard g(intr_lock); f = pending_flips; pending_flips = 0; us.swap(pending_user); }
        while (f--) call1(ctx, h_flip, 1);
        for (u32 u : us) { timeline("user handler", u); call1(ctx, h_user, u); timeline("handler done", u); }
        // The engine shows a new frame at every second vertical blank: its handler (v1.00: 0x48F40) counts 0xED18CC down from 2 and lets the next frame go at 0.
        // 30 and 45 fps keep that (blanks at 60 and 90 Hz); otherwise every blank is the last one, and the blanks come as often as the frames should (vblank_main).
        for (u64 now = vblanks; seen < now; seen++) {
            if (h_vblank == 0xE78C70 && !counts_two(game_fps())) st32(P(0xED18CC), 1);
            const bool lets_go = h_vblank == 0xE78C70 && ld32(P(0xED18CC)) == 1;
            if (lets_go) timeline("lets a frame go", ld32(P(0xED18D0)));
            call1(ctx, h_vblank, 1);
            if (lets_go) jit_blank();
        }
    }
}
// The engine's vertical blank: 59.94 Hz (the console's) for 30 and 60 frames a second, 89.91 Hz for 45 and 90, 74.93 for 75, 119.88 Hz for 120, the monitor's refresh for DISPLAY (0), half of it for HALF DISPLAY (-2).
// UNCAPPED (-1): 1000 Hz from a timer alone, never followed nor spun for; the engine starts a frame as soon as it can, and the display takes the newest (MAILBOX).
// When the monitor has a fixed refresh at that rate or at a whole multiple of it, the blank follows the monitor's own (display_sync.cpp): every frame is
// then shown for the same number of refreshes. Otherwise (a variable refresh shows frames as they come), and for KZ_FPS=240 and runs without a window, an even timer.
static void vblank_main() {
#if defined(KZ_HEADLESS) && !defined(KZ_UPSTREAM_GPU)
    using Clock = std::chrono::steady_clock;
    const auto step = std::chrono::nanoseconds(1001000000000LL / 60000);
    auto next = Clock::now();
    for (;;) {
        next += step;
        std::this_thread::sleep_until(next);
        if (Clock::now() - next > step) next = Clock::now();
        vblanks++; vblanks.notify_all(); notify_interrupt();
    }
#elif defined(KZ_HEADLESS)
    pthread_setname_np("vertical blank");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    static const bool follow = [] { const char* e = getenv("KZ_DISPLAY_SYNC"); return e ? *e != '0' : !getenv("KZ_NO_WINDOW"); }();
    u64 next_ns = gcm_time_ns();
    int told_fps = -999;
    bool following = false;
    for (;;) {
        const int fps = game_fps();
        const bool uncapped = fps == -1;
        bool sync = false;
        const double hz = follow && !uncapped ? display_follow(&sync) : 0.0;
        const double want = uncapped ? 1000.0 : fps == 0 ? (hz > 1.0 ? hz : 60.0) : fps < 0 ? (hz > 1.0 ? hz / 2.0 : 30.0) : fps == 45 ? 90.0 : fps <= 60 ? 60.0 : double(fps);
        if (fps != told_fps) {
            told_fps = fps;
            kz_log("vblank: target %d fps (%.2f Hz blanks)", fps, fps <= 0 ? want : want * 1000.0 / 1001.0);
        }
        int every = 0;
        if (sync && hz > 1.0) {
            const double q = hz / want;
            const int r = (int)std::lround(q);
            if (r >= 1 && std::fabs(q - r) < 0.006 * r) every = r;
        }
        if (every) {
            bool ok = true;
            for (int i = 0; i < every && ok; i++) ok = display_wait();
            if (ok) {
                if (!following) kz_log("display: frames follow the monitor, one engine blank every %d refreshes", every);
                following = true;
                next_ns = gcm_time_ns();
                vblanks++; vblanks.notify_all(); notify_interrupt();
                continue;
            }
        }
        if (following) kz_log("display: frames keep to a timer at %.2f Hz", fps <= 0 ? want : want * 1000.0 / 1001.0);
        following = false;
        const double step_ns = fps <= 0 ? (1e9 / want) : (1001000000.0 / want);
        next_ns += static_cast<u64>(std::llround(step_ns));
        const u64 now_ns = gcm_time_ns();
        if (next_ns > now_ns) {
            const u64 rem = next_ns - now_ns;
#ifdef __APPLE__
            if (uncapped) {
                mac_wait_ns(rem);
            } else {
                constexpr u64 spin_ns = 50000ull; // 50 us final spin after mach_wait_until
                if (rem > spin_ns) mac_wait_ns(rem - spin_ns);
                while (gcm_time_ns() < next_ns) _mm_pause();
            }
#else
            if (uncapped) {
                std::this_thread::sleep_for(std::chrono::nanoseconds(rem));
            } else {
                constexpr u64 spin_ns = 500000ull;
                if (rem > spin_ns) std::this_thread::sleep_for(std::chrono::nanoseconds(rem - spin_ns));
                while (gcm_time_ns() < next_ns) _mm_pause();
            }
#endif
        } else if (now_ns - next_ns > 250000000ull) {
            next_ns = now_ns;
        }
        vblanks++; vblanks.notify_all(); notify_interrupt();
    }
#else
    SetThreadDescription(GetCurrentThread(), L"vertical blank"); timeBeginPeriod(1); static const bool follow = [] { const char* e = getenv("KZ_DISPLAY_SYNC"); return e ? *e != '0' : !getenv("KZ_NO_WINDOW"); }(); // KZ_DISPLAY_SYNC=1: the main monitor's, also without a window (measurements)
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER f, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t); const double ntsc = f.QuadPart * 1001.0 / 60000.0; double next = (double)t.QuadPart; bool following = false;
    for (;;) {
        const int fps = game_fps(); const bool uncapped = fps == -1; bool sync = false; const double hz = follow && !uncapped ? display_follow(&sync) : 0, want = uncapped ? 1000 : fps == 0 ? (hz ? hz : 60) : fps < 0 ? (hz ? hz / 2 : 30) : fps == 45 ? 90 : fps <= 60 ? 60 : fps; // blanks a second (the engine counts two of them at 30 and 45)
        int every = 0; if (sync) { const double q = hz / want; const int r = (int)std::lround(q); if (r >= 1 && std::fabs(q - r) < 0.006 * r) every = r; }
        if (every) { bool ok = true; for (int i = 0; i < every && ok; i++) ok = display_wait(); if (ok) { if (!following) kz_log("display: frames follow the monitor, one engine blank every %d refreshes", every); following = true; QueryPerformanceCounter(&t); next = (double)t.QuadPart; vblanks++; vblanks.notify_all(); notify_interrupt(); continue; } }
        if (following) kz_log("display: frames keep to a timer at %.2f Hz", fps <= 0 ? want : want * 1000.0 / 1001.0); following = false;
        next += fps <= 0 ? f.QuadPart / want : ntsc * 60.0 / want;
        for (bool slept = false;;) { // a high resolution timer ends at most 0.5 ms late: it takes all but the last 0.6 ms, which are spun
            QueryPerformanceCounter(&t); const double ms = (next - t.QuadPart) * 1000.0 / f.QuadPart; if (ms <= 0) break;
            if (uncapped) { if (timer) { LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(ms * 10000); if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE); } else Sleep(1); break; } // a few hundred us late do not matter here
            if (ms > 0.7 && !slept && timer) { LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((ms - 0.6) * 10000); if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE); slept = true; } else YieldProcessor();
        }
        if (t.QuadPart - next > f.QuadPart) next = (double)t.QuadPart;  // resumed after a long stall
        vblanks++; vblanks.notify_all(); notify_interrupt();
    }
#endif
}

// ---- command queue
static u64 method_count[0x4000]; static std::atomic<u64> fifo_words{ 0 };
static u32 sem_dma = 0x66616661, sem_off, sem_off4097;
static std::atomic<u64> last_flip_us{ 0 };
u64 gcm_flips() { return flips; }

static u32 label_ea(u32 dma, u32 off) {
    if (dma == 0xFEED0001) { u32 e = gcm_io_to_ea(off); if (!e) kz_fatal(nullptr, "semaphore at unmapped IO offset %08X", off); return e; } // main memory
    if (dma == 0xFEED0000) return LOCAL + off;
    if (off >= 0x1000) kz_fatal(nullptr, "semaphore offset %X outside the label area (dma %08X)", off, dma);
    return LABELS + off;
}
u32 gcm_report_ea(u32 dma, u32 off) {
    if (dma == 0x66626660) { if (off >= 2048 * 16) kz_fatal(nullptr, "report offset %X outside the report area", off); return REPORTS + off; }
    if (dma == 0xBAD68000 || dma == 0xFEED0001) { u32 e = gcm_io_to_ea(off); if (!e) kz_fatal(nullptr, "report at unmapped IO offset %08X", off); return e; }
    kz_fatal(nullptr, "unknown report dma %08X", dma);
}
#ifndef KZ_HEADLESS
u64 gcm_time_ns() { LARGE_INTEGER f, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t); return (u64)(t.QuadPart / f.QuadPart) * 1000000000ull + (u64)(t.QuadPart % f.QuadPart) * 1000000000ull / f.QuadPart; }
void timeline(const char* what, u32 a, u32 b) { // kept in memory and written once the last frame is over, so that it disturbs little
    static std::atomic<u64> start{ ~0ull }; static const bool by_file = [] { const char* e = getenv("KZ_TIMELINE"); if (!e) return false; if (!strchr(e, '/')) { start = strtoull(e, nullptr, 10); return false; }
        std::thread([e] { while (GetFileAttributesA(e) == INVALID_FILE_ATTRIBUTES) Sleep(50); start = flips.load() + 2; }).detach(); return true; }(); // a path: starts when that file appears (sands.py)
    (void)by_file; const u64 from = start.load(std::memory_order_relaxed); static const u64 count = [] { const char* e = getenv("KZ_TIMELINE_FRAMES"); return e ? strtoull(e, nullptr, 10) : 6ull; }();
    if (from == ~0ull) return; u64 f = flips.load(std::memory_order_relaxed); struct E { u64 t; const char* what; u32 a, b; }; static constexpr u32 MAX = 1u << 20; static E* ev = new E[MAX]; static std::atomic<u32> n{ 0 }; static std::atomic<bool> done{ false };
    if (f >= from && f < from + count) { u32 k = n++; if (k < MAX) ev[k] = { gcm_time_ns(), what, a, b }; return; }
    if (f >= from + count + 2 && !done.exchange(true)) std::thread([] { u32 m = std::min(n.load(), MAX); std::sort(ev, ev + m, [](const E& x, const E& y) { return x.t < y.t; }); std::string o; for (u32 k = 0; k < m; k++) { char b[128]; snprintf(b, sizeof b, "timeline %7.3f ms  (+%6.3f) %-14s %08X %08X\n", (ev[k].t - ev[0].t) / 1e6, k ? (ev[k].t - ev[k - 1].t) / 1e6 : 0.0, ev[k].what, ev[k].a, ev[k].b); o += b; } fputs(o.c_str(), stderr); kz_log("timeline: %u events", m); }).detach();
}
#endif
static void store_label(u32 ea, u32 v) { std::atomic_ref<u32>(*(u32*)P(ea)).store(bs(v), std::memory_order_seq_cst); }
static void release(u32 ea, u32 v) { if (!rsx_release(ea, v)) store_label(ea, v); }
static std::atomic<u32> flip_now{ 0 };                                  // cellGcmSetFlipImmediate: buffer + 1, shown by the queue thread without waiting for queued commands
static void do_flip(u32 id) {
#ifndef KZ_HEADLESS
    if (static const bool lat = getenv("KZ_LATENCY") || getenv("KZ_PRESENT_LOG"); lat) { LARGE_INTEGER q; QueryPerformanceCounter(&q); kz_log("lat flip %lld", q.QuadPart); }
#endif
    timeline("flip", id); if (flip_mode == 1) { u64 v = vblanks; vblanks.wait(v); }
    rsx_flip(bufs[id & 7].offset, bufs[id & 7].pitch, bufs[id & 7].w, bufs[id & 7].h);
    release(LABELS + 0x10, 0);                                           // label 1: the driver clears it when a flip completes; the engine waits on it
    flips++; { std::lock_guard g(intr_lock); pending_flips++; } notify_interrupt();
    if (static const bool watch = getenv("KZ_IOWATCH") != nullptr; watch && flips % 300 == 0) { // temporary: does the table of mapped main memory change?
        static std::vector<u16> was; std::vector<u16> now(4096 + 512); for (u32 i = 0; i < 4096 + 512; i++) now[i] = ld16(P(IO_TABLE + (i < 4096 ? i * 2 : 0x4000 + (i - 4096) * 2)));
        if (!was.empty() && now != was) { std::string t; for (u32 i = 0; i < now.size(); i++) if (now[i] != was[i]) { char b[48]; snprintf(b, sizeof b, " %s%03X:%04X->%04X", i < 4096 ? "ea" : "io", i < 4096 ? i : i - 4096, was[i], now[i]); t += b; } kz_log("IOWATCH flip %llu:%s", (unsigned long long)flips.load(), t.c_str()); }
        was = now; }
}
static bool aside_held; // see "the end of a frame, set aside": a flip of its own comes first
static void immediate() { if (aside_held) return; if (u32 b = flip_now.load(std::memory_order_relaxed)) { flip_now = 0; do_flip(b - 1); } }
static void idle_tick() { rsx_tick(RSX_IDLE); immediate(); }
static void user_signal(u32 v) { timeline("user signal", v); { std::lock_guard g(intr_lock); pending_user.push_back(v); } notify_interrupt(); }
// The queue waits for SPU jobs several times per frame, and the frame waits for the queue: with processors to spare it stays awake for a few milliseconds.
static void queue_pause(u32 n, u64& since) {
#if defined(__APPLE__) && defined(__aarch64__)
    if (n <= 1) since = gcm_time_ns();
    const u64 elapsed = gcm_time_ns() - since;
    // ARM64 yield is ~1 cycle (not ~30 ns like x86 pause), so gate by wall time instead of
    // iteration count. Avoid dropping into a 400 us sleep on 8-10 core Macs (e.g. MacBook Air).
    if (elapsed < 50000ull) { for (int i = 0; i < 16; i++) _mm_pause(); return; }
    static const bool many_pcores = pcore_count() >= 8;
    if (many_pcores && elapsed < 6000000ull) { for (int i = 0; i < 32; i++) _mm_pause(); return; }
    if (cpu_count() >= 8 && elapsed < 1500000ull) { std::this_thread::yield(); return; }
    sleep_us(150);
#else
    static const bool spare = cpu_count() >= 12; if (n < 4000) { _mm_pause(); if (n == 1) since = gcm_time_ns(); return; }
    if (spare && gcm_time_ns() - since < 6000000) { for (int i = 0; i < 32; i++) _mm_pause(); return; }
    if (n < 8000) std::this_thread::yield(); else sleep_us(400);
#endif
}
static void poll_aside(); static void aside_stats();
static void method(u32 m, u32 v) {
    method_count[m >> 2 & 0x3FFF]++;
    switch (m) {
    case 0x0050: release(CONTROL + 8, v); return;                            // reference
    case 0x0060: sem_dma = v; return;
    case 0x0064: sem_off = v; return;
    case 0x0068: { // acquire: wait until the label holds v
        u32 ea = label_ea(sem_dma, sem_off); auto w = std::atomic_ref<u32>(*(u32*)P(ea));
        if (w.load() != bs(v)) timeline("wait label", ea, v);
        u64 since = 0; for (u32 i = 0; w.load(std::memory_order_acquire) != bs(v); i++) { poll_aside(); if (i >= 4000 || (i >= 256 && i % 64 == 0)) idle_tick(); queue_pause(i, since); if (static u64 told; i > 8000 && since != told && gcm_time_ns() - since > 10000000000ull) { told = since; kz_log("gpu: still waiting for label %08X to become %X (now %X)", ea, v, bs(w.load())); } }
        timeline("label held", ea, v); rsx_tick(RSX_ACQUIRED); return; }
    case 0x006C: timeline("release 6C", sem_off, v); release(label_ea(sem_dma, sem_off), v); return;
    case 0x1D6C: sem_off4097 = v; return;
    case 0x1D70: release(label_ea(0x66616661, sem_off4097), (v & 0xFF00FF00) | (v >> 16 & 0xFF) | (v & 0xFF) << 16); return; // colour pipe swaps red and blue
    case 0x1D74: timeline("release", sem_off4097, v); release(label_ea(0x66616661, sem_off4097), v); return;
    case M_FLIP: do_flip(v); aside_stats(); return;
    case 0xEB00: // cellGcmSetUserCommand, which the engine has inlined: calls the user handler with the value
    case M_USER: timeline("user command", v); { static const bool now = getenv("KZ_SIGNAL_NOW"); if (now || !rsx_release(RSX_USER_SIGNAL, v)) user_signal(v); } return; // the handler starts jobs that read what was drawn: never before it has arrived
    }
    rsx_method(m, v);
}
// ---- the end of a frame, set aside
// The last thing the queue waits for in a frame is the end of the post effects, SPU jobs. Behind it stand a draw that blends their result over the picture, and the flip; behind
// those, the whole next frame. These few commands are copied and set aside, and the next frame begins; they run as soon as the job is done. See state.cpp for what keeps the order.
// The game sees the read position where the wait is until then, so that it does not reuse the memory behind it.
static struct { bool on = false, playing = false; u32 at = 0; u64 packets = 0; std::vector<u32> mv; u32 dma = 0, off = 0, off4097 = 0; } aside;
static bool waits_here(u32 get) { u32 c = ld32(P(gcm_io_to_ea(get))); return c == (0x20000000 | get) || c == (get | 1); }
static u64 refused[8], aside_n; static bool no(int why) { refused[why]++; return false; }
static bool set_aside(u32& get, u32& ret, u32 put) { // at a wait for a job: true when get and ret now stand behind the flip
    static const bool allowed = [] { const char* e = getenv("KZ_OVERLAP"); return !e || *e != '0'; }(); if (!allowed || aside.on) return false;
    // The word that the last post-effect job replaces is followed by a return, to commands that are complete. Other jobs write what follows such a word themselves (geometry),
    // so until they are done it holds leftovers of an earlier frame.
    if (u32 e = gcm_io_to_ea(get + 4); ret == ~0u || !e || ld32(P(e)) != 0x00020000) return no(0);
    aside.mv.clear(); u32 p = get + 4, r = ret, off = sem_off, dma = sem_dma;
    static u32 tried_get = ~0u, tried_put = ~0u; if (get == tried_get && put == tried_put) return false; tried_get = get; tried_put = put; // the same answer as last time
    for (u32 k = 0; k < 6000; k++) {
        if (p == put) return no(1); u32 e = gcm_io_to_ea(p); if (!e) return no(2); u32 c = ld32(P(e)), n = c >> 18 & 0x7FF; if (c == (0x20000000 | p) || c == (p | 1)) return no(3);
        if ((c & 0xE0000003) == 0x20000000) p = c & 0x1FFFFFFC; else if ((c & 3) == 1) p = c & 0xFFFFFFFC; else if ((c & 3) == 2) { if (r != ~0u) return false; r = p + 4; p = c & 0xFFFFFFFC; }
        else if ((c & 0xFFFF0003) == 0x00020000) { if (r == ~0u) return false; p = r; r = ~0u; }
        else if ((c & 0xA0030003) == 0) {
            u32 m = c & 0xFFFC; bool inc = !(c & 0x40000000); if (n && m == M_FLIP) {
                std::vector<u32> here; for (size_t i = 0; i < aside.mv.size(); i += 2) if (u32 x = aside.mv[i]; x != 0x60 && x != 0x64 && x != 0x68) { here.push_back(x); here.push_back(aside.mv[i + 1]); }
                if (!rsx_aside_begin(here.data(), (u32)here.size() / 2)) return no(4);
                aside.mv.push_back(M_FLIP); aside.mv.push_back(ld32(P(gcm_io_to_ea(p + 4)))); aside.on = aside_held = true; aside.at = get; aside.packets += k; aside_n++; aside.dma = sem_dma; aside.off = sem_off; aside.off4097 = sem_off4097; sem_dma = dma; sem_off = off; get = p + 4 + n * 4; ret = r; timeline("set aside", aside.at, get); return true; }
            for (u32 i = 0; i < n; i++) {
                u32 x = inc ? m + i * 4 : m, v = ld32(P(gcm_io_to_ea(p + 4 + i * 4))); if (x == 0x60) dma = v; else if (x == 0x64) off = v; // what only draws, or waits
                else if (x != 0x68 && (x < 0x100 || x >= 0x2000 || x == 0x1800 || x == 0x1E98 || (x >= 0x1D6C && x <= 0x1D74))) return no(5); aside.mv.push_back(x); aside.mv.push_back(v);
            }
            p += 4 + n * 4;
        } else return no(6);
    }
    return no(7);
}
static void aside_stats() {
    if (flips % 600 == 0) { kz_log("gpu: %llu packets per end of frame set aside; not set aside: %llu not the post effects, %llu commands not there yet, %llu unmapped, %llu another wait, %llu renderer, %llu method, %llu command, %llu too long", aside.packets / std::max<u64>(1, aside_n), refused[0], refused[1], refused[2], refused[3], refused[4], refused[5], refused[6], refused[7]); }
}
static void play_aside() { // the job is done
    timeline("job done", aside.at); aside.playing = true; rsx_tick(RSX_ACQUIRED); rsx_aside_play(true); std::swap(aside.dma, sem_dma); std::swap(aside.off, sem_off); std::swap(aside.off4097, sem_off4097);
    for (size_t i = 0; i < aside.mv.size(); i += 2) method(aside.mv[i], aside.mv[i + 1]);
    std::swap(aside.dma, sem_dma); std::swap(aside.off, sem_off); std::swap(aside.off4097, sem_off4097); rsx_aside_play(false); aside.on = aside.playing = aside_held = false; aside_stats();
}
static void poll_aside() { if (aside.on && !aside.playing && !waits_here(aside.at)) play_aside(); }
static void need_aside() { // the next frame has come to something that must not happen before
    if (!aside.on || aside.playing) return; timeline("wait for job", aside.at); u64 since = 0;
    for (u32 n = 1; waits_here(aside.at); n++) { if (n == 1000) gcm_job_wait = true; if (n % 64 == 0 || n >= 8000) rsx_tick(RSX_IDLE); queue_pause(n, since); if (static u64 told; n > 8000 && since != told && gcm_time_ns() - since > 10000000000ull) { told = since; kz_log("gpu: waiting 10 s for the post effects at IO %08X", aside.at); } }
    gcm_job_wait = false; play_aside();
}
static void fifo_main() {
    // The engine and the GPU both wait for this thread, so it comes before the others.
#ifdef KZ_HEADLESS
    u32 ret = ~0u, get = 0, last_put = ~0u, wait = 0; u64 since = 0;
    thread_critical(); rsx_user_signal = user_signal; rsx_need_aside = need_aside;
#else
    u32 ret = ~0u, get = 0, last_put = ~0u, wait = 0; u64 since = 0; thread_critical(); { const char* e = getenv("KZ_QPRIO"); SetThreadPriority(GetCurrentThread(), e ? atoi(e) : THREAD_PRIORITY_HIGHEST); } rsx_user_signal = user_signal; rsx_need_aside = need_aside;
#endif
    auto rd = [](u32 io) { u32 e = gcm_io_to_ea(io); if (!e) kz_fatal(nullptr, "gpu: command fetch from unmapped IO offset %08X", io); return ld32(P(e)); };
    for (u32 idle = 0;;) {
        immediate(); poll_aside(); u32 put = bs(ctl(0).load(std::memory_order_acquire));
        if (get == put) { if (!idle) timeline("idle", get); if (!aside.on) ctl(4).store(bs(get), std::memory_order_release); if (++idle % 64 == 0 || idle >= 8000) idle_tick(); queue_pause(idle, since); continue; }
        if (idle) timeline("commands", get); idle = 0; if (put != last_put) { last_put = put; rsx_tick(RSX_NEW_COMMANDS); }
        u32 c = rd(get), n = c >> 18 & 0x7FF;
        if (c == (0x20000000 | get) || c == (get | 1)) { // a jump to itself: a job has not finished the commands that follow and will replace this word
            if (!wait) timeline("wait for job", get); if (!aside.on && wait % 64 == 0 && !rsx::post_on_gpu && set_aside(get, ret, put)) { wait = 0; gcm_job_wait = false; continue; } if (wait == 1000) gcm_job_wait = true; if (++wait % 64 == 0 || wait >= 8000) idle_tick(); queue_pause(wait, since);
            if (static u64 told; wait > 8000 && since != told && gcm_time_ns() - since > 10000000000ull && (told = since)) kz_log("gpu: waiting 10 s at IO %08X (%08X) for commands that a job should have written", get, gcm_io_to_ea(get)); continue; }
        if (wait) { timeline("job done", get); gcm_job_wait = false; wait = 0; rsx_tick(RSX_ACQUIRED); }
        if ((c & 0xE0000003) == 0x20000000) get = c & 0x1FFFFFFC;        // jump
        else if ((c & 3) == 1) get = c & 0xFFFFFFFC;                     // jump, long form
        else if ((c & 3) == 2) { if (ret != ~0u) kz_fatal(nullptr, "gpu: nested call at %08X", get); ret = get + 4; get = c & 0xFFFFFFFC; }
        else if ((c & 0xFFFF0003) == 0x00020000) { if (ret == ~0u) kz_fatal(nullptr, "gpu: return without call at %08X", get); get = ret; ret = ~0u; }
        else if ((c & 0xA0030003) == 0) {
            u32 m = c & 0xFFFC; bool inc = !(c & 0x40000000);
            const u32 last = inc ? m + n * 4 - 4 : m; // packets without anything that is handled above, and within one page of the address table
            if (n > 1 && m >= 0x100 && last < 0x2000 && (last < 0x1D6C || m > 0x1D74) && ((get + 4) >> 20) == ((get + n * 4) >> 20)) { u32 e = gcm_io_to_ea(get + 4); if (!e) kz_fatal(nullptr, "gpu: command fetch from unmapped IO offset %08X", get + 4); method_count[m >> 2]++; rsx_methods(m, (const u32*)P(e), n, !inc); }
            else for (u32 i = 0; i < n; i++) method(inc ? m + i * 4 : m, rd(get + 4 + i * 4));
            get += 4 + n * 4; fifo_words += n + 1;
        } else kz_fatal(nullptr, "gpu: command %08X at %08X is not valid", c, get);
        if (!aside.on) ctl(4).store(bs(get), std::memory_order_release);
    }
}
void gcm_report() {
    kz_log("gpu: %llu command words, %llu flips, %llu vblanks", fifo_words.load(), flips.load(), vblanks.load());
    std::vector<std::pair<u64, u32>> v; for (u32 i = 0; i < 0x4000; i++) if (method_count[i]) v.push_back({ method_count[i], i * 4 });
    std::sort(v.rbegin(), v.rend()); for (size_t i = 0; i < v.size(); i++) fprintf(stderr, "%04X:%llu%s", v[i].second, v[i].first, i % 12 == 11 ? "\n" : "  "); fprintf(stderr, "\n");
    rsx_report();
}

// ---- initialisation and memory map
// Called by the engine when the current command segment is full: (context*, words needed)
static PPU_FUNC(segment_full) {
    u32 cx = A32(0), cur = ld32(P(cx + 8)), half = cmd_size / 2, seg = cur - cmd_begin >= half ? 1 : 0, next = cmd_begin + (seg ^ 1) * half;
    u32 io = ld16(P(IO_TABLE + (next >> 20) * 2)) << 20 | (next & 0xFFFFF);
    st32(P(cur), 0x20000000 | io); std::atomic_thread_fence(std::memory_order_seq_cst); ctl(0).store(bs(io));
    for (u32 i = 0;; i++) { u32 g = bs(ctl(4).load()), lo = io, hi = io + half; if (!(g > lo && g < hi)) break; if (i < 2000) _mm_pause(); else std::this_thread::yield(); }
    st32(P(cx), next); st32(P(cx + 4), next + half - 4); st32(P(cx + 8), next); ctx.r[3] = 0;
}
HLE(_cellGcmInitBody) { // (context**, command size, io size, io address)
    if (!A32(0) || A32(1) < 0x4000 || A32(1) > A32(2) || (A32(2) | A32(3)) & 0xfffff ||
        A32(2) > 0x20000000 || A(3) > (1ull << 32) - A32(2)) RET(0x802100FF);
    if (up.exchange(true)) kz_fatal(&ctx, "cellGcmInit called twice");
    mem_commit(LOCAL, LOCAL_SIZE); mem_commit(DRV, DRV_SIZE);
    memset(P(IO_TABLE), 0xFF, 0x4000 + 512 * 2);
    cmd_size = A32(1); io_size = A32(2); cmd_begin = A32(3);
    if (u32 e = map_io(cmd_begin, 0, io_size)) RET(e);
    for (u32 i = 0; i < 256; i++) for (u32 k = 0; k < 4; k++) st32(P(LABELS + i * 16 + k * 4), k & 1 ? 0x1337BABE : k ? 0x1337F001 : 0x1337C0D3); // pattern real hardware starts with
    ctl(0) = 0; ctl(4) = 0; ctl(8) = 0xFFFFFFFF;
    u32 cx = DRV + 0x100; st32(P(cx), cmd_begin + 0x1000); st32(P(cx + 4), cmd_begin + cmd_size / 2 - 4); st32(P(cx + 8), cmd_begin + 0x1000); st32(P(cx + 12), native_descriptor(segment_full));
    st32(P(cmd_begin), 0x20000000 | 0x1000); ctl(0).store(bs(0x1000u)); // the driver keeps the first 4 KB for its own setup
    st32(P(A(0)), cx);
#ifndef KZ_HEADLESS
    vblank_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
#endif
    rsx_init(); std::thread(fifo_main).detach(); std::thread(vblank_main).detach();
    thread_start(thread_new(native_descriptor(interrupt_main), 0, 1, 0x10000, "gcm interrupts", false));
    kz_log("gcm: command buffer %08X (%u KB), io %u MB, local %08X (%u MB)", cmd_begin, cmd_size >> 10, io_size >> 20, LOCAL, LOCAL_SIZE >> 20); RET(OK);
}
HLE(cellGcmGetConfiguration) { u32 o = A32(0); const u32 v[] = { LOCAL, cmd_begin, LOCAL_SIZE, io_size, 650000000, 500000000 }; for (u32 i = 0; i < 6; i++) st32(P(o + i * 4), v[i]); }
HLE(cellGcmGetControlRegister) { ctx.r[3] = CONTROL; }
HLE(cellGcmGetLabelAddress) { if (A32(0) > 255) kz_fatal(&ctx, "label %u", A32(0)); ctx.r[3] = LABELS + A32(0) * 16; }
HLE(cellGcmGetOffsetTable) { st32(P(A(0)), IO_TABLE); st32(P(A(0) + 4), EA_TABLE); RET(OK); }
HLE(cellGcmAddressToOffset) { // (address, offset*)
    u32 a = A32(0), o; if (a >= LOCAL && a < LOCAL + LOCAL_SIZE) o = a - LOCAL; else { u16 i = ld16(P(IO_TABLE + (a >> 20) * 2)); if (i == 0xFFFF) RET(0x802100FF); o = (u32)i << 20 | (a & 0xFFFFF); }
    st32(P(A(1)), o); RET(OK);
}
HLE(cellGcmMapMainMemory) { // (address, size, offset*): first free run of IO space
    u32 need = A32(1) >> 20, run = 0; if (!need || A32(1) & 0xFFFFF) RET(0x802100FF);
    for (u32 i = 0; i < 256; i++) { run = ld16(P(EA_TABLE + i * 2)) == 0xFFFF ? run + 1 : 0; if (run == need) { u32 io = (i + 1 - need) << 20, e = map_io(A32(0), io, A32(1)); if (!e) st32(P(A(2)), io); RET(e); } }
    RET(0x802100FB);
}
HLE(cellGcmUnmapIoAddress) { RET(unmap_io(A32(0))); }
HLE(cellGcmUnmapEaIoAddress) { u16 i = ld16(P(IO_TABLE + (A32(0) >> 20) * 2)); RET(i == 0xFFFF ? 0x802100FF : unmap_io((u32)i << 20)); }
#ifdef KZ_HEADLESS
static std::atomic<u32> debug_level{1};
HLE(cellGcmSetDebugOutputLevel) { if (A32(0) >= 1 && A32(0) <= 3) debug_level = A32(0); }
#else
HLE(cellGcmSetDebugOutputLevel) {}
#endif

// ---- display
HLE(cellGcmSetDisplayBuffer) { // (id, offset, pitch, width, height)
    if (A32(0) > 7) RET(0x802100FF); bufs[A32(0)] = { A32(1), A32(2), A32(3), A32(4) };
    kz_log("display buffer %u: offset %08X pitch %u %ux%u", A32(0), A32(1), A32(2), A32(3), A32(4)); RET(OK);
}
HLE(cellGcmSetFlipImmediate) { if (A32(0) > 7) RET(0x802100FF); flip_now = A32(0) + 1; RET(OK); }
HLE(cellGcmSetFlipMode) { if (A32(0) != 1 && A32(0) != 2) kz_fatal(&ctx, "flip mode %u", A32(0)); flip_mode = A32(0); }
HLE(cellGcmSetFlipHandler) { h_flip = A32(0); }
HLE(cellGcmSetVBlankHandler) { h_vblank = A32(0); }
HLE(cellGcmSetUserHandler) { h_user = A32(0); }
HLE(cellGcmSetGraphicsHandler) { h_graphics = A32(0); }                 // GPU exceptions: none are generated
HLE(cellGcmSetQueueHandler) { h_queue = A32(0); }
HLE(_cellGcmSetFlipCommand) { // (context*, id)
    u32 cx = A32(0), id = A32(1), cur = ld32(P(cx + 8)); if (id > 7) RET(0x802100FF);
    if (cur + 8 > ld32(P(cx + 4))) { u32 cb = ld32(P(cx + 12)); ctx.r[3] = cx; ctx.r[4] = 2; guest_call(ctx, cb); if ((s32)A32(0)) RET(A32(0)); cur = ld32(P(cx + 8)); }
    timeline("game flip", id); jit_game_flip();
    st32(P(cur), 1 << 18 | M_FLIP); st32(P(cur + 4), id); st32(P(cx + 8), cur + 8); RET(OK);
}
// Tiling and depth-culling hints describe how the RSX stores surfaces. The renderer keeps surfaces as images, so they are only recorded.
#ifdef KZ_HEADLESS
// Keep the console's binding state separate from the untiled host attachment.
namespace {
struct Tile { u32 location, offset, size, pitch, compression, base, bank; bool bound; };
struct Zcull { u32 offset, width, height, start; bool bound; };
Tile tiles[15]{};
Zcull zculls[8]{};
std::mutex binding_lock;
constexpr u32 invalid_value = 0x80210003;
}
HLE(cellGcmSetTileInfo) {
    if (A32(0) >= std::size(tiles) || A32(6) >= 2048 || A32(7) >= 4) RET(invalid_value);
    if (((A32(2) | A32(3)) & 0xffff) || (A32(4) & 255)) RET(0x80210004);
    if (A32(1) > 1 || (A32(5) && (A32(5) < 7 || A32(5) > 12))) RET(0x80210002);
    std::lock_guard guard(binding_lock);
    auto& tile = tiles[A32(0)];
    tile = {A32(1),A32(2),A32(3),A32(4),A32(5),A32(6),A32(7),tile.bound};
    if (debug_level > 1) kz_log("tile %u: offset %08X size %08X", A32(0),tile.offset,tile.size);
    RET(OK);
}
static u32 bind_tile(u32 i, bool on) {
    if (i >= std::size(tiles)) return invalid_value;
    std::lock_guard guard(binding_lock); tiles[i].bound = on; return OK;
}
HLE(cellGcmBindTile) { RET(bind_tile(A32(0),true)); }
HLE(cellGcmUnbindTile) { RET(bind_tile(A32(0),false)); }
HLE(cellGcmBindZcull) {
    if (A32(0) >= std::size(zculls)) RET(invalid_value);
    std::lock_guard guard(binding_lock);
    zculls[A32(0)] = {A32(1),A32(2),A32(3),A32(4),true}; RET(OK);
}
HLE(cellGcmUnbindZcull) {
    if (A32(0) >= std::size(zculls)) RET(invalid_value);
    std::lock_guard guard(binding_lock); zculls[A32(0)].bound = false; RET(OK);
}
#else
HLE(cellGcmSetTileInfo) { kz_log("tile %u: location %u offset %08X size %08X pitch %u comp %u", A32(0), A32(1), A32(2), A32(3), A32(4), A32(5)); RET(OK); }
HLE(cellGcmBindTile) { RET(OK); }
HLE(cellGcmUnbindTile) { RET(OK); }
HLE(cellGcmBindZcull) {}
HLE(cellGcmUnbindZcull) {}
#endif
// Reads how many pixels of an object were visible (1.29: sub_4FAA0, object and number of the query). The engine relies on the GPU's work on a frame being complete when its label is
#if !defined(KZ_HEADLESS) || defined(KZ_UPSTREAM_GPU)
// there; as the label now comes earlier (gpu/state.cpp, "Labels that only say ..."), this waits for the one result it wants.
#ifdef KZ_HEADLESS
static void call_orig_0004FAA0(PPUContext& ctx, u8* base) { static PPUFunc* f = kz_game_orig("orig_0004FAA0"); if (f) f(ctx, base); else kz_fatal(&ctx, "missing orig_0004FAA0"); }
#else
PPU_FUNC(orig_0004FAA0);
#define call_orig_0004FAA0 orig_0004FAA0
#endif
PPU_FUNC(sub_0004FAA0) {
    if (A32(1) != 2055) { const u32 o = ld32(P(A32(0) + 960)), p = ld32(P(o + 80)) & 1; rsx_report_wait(ld32(P(o + 108)) + (A32(1) + 1027 * p) * 16); }
    call_orig_0004FAA0(ctx, base);
}
#endif
