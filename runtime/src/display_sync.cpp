// The monitor's refresh through the display driver's vertical blank event (D3DKMTWaitForVerticalBlankEvent in gdi32, the call DXGI's WaitForVBlank uses).
// The structures are those of the Windows driver kit header d3dkmthk.h; the functions are looked up, so a system without them keeps to the timer.
// A monitor with a variable refresh (G-SYNC, FreeSync, Windows' dynamic refresh) shows each frame when it is presented: its blanks follow the presents,
// so they are not followed. It is recognised by the time between blanks: with a fixed refresh it is a whole number of periods (more than one when a busy
// thread missed some), with a variable one anything.
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include "display_sync.h"
#include "runtime.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

namespace {
struct OpenFromHdc { HDC hdc; UINT adapter; LUID luid; UINT source; };
struct CloseAdapter { UINT adapter; };
struct WaitBlank { UINT adapter; UINT device; UINT source; };
LONG(APIENTRY* open_from_hdc)(OpenFromHdc*); LONG(APIENTRY* close_adapter)(const CloseAdapter*); LONG(APIENTRY* wait_blank)(const WaitBlank*);
std::atomic<HWND> game_window{ nullptr }; std::atomic<double> refresh{ 0 };
HMONITOR monitor; UINT adapter, source; bool open, variable, broken; u32 calls, waits, odd, failures; double last;

double now_s() { static const double f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return (double)q.QuadPart; }(); LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart / f; }
void shut() { if (open) { CloseAdapter c{ adapter }; close_adapter(&c); open = false; } }
bool blank() { WaitBlank w{ adapter, 0, source }; return wait_blank(&w) >= 0; }
bool uneven(double seconds, double hz) { const double q = seconds * hz, r = std::round(q); return r < 1 || std::fabs(q - r) > 0.2; }
// The refresh of the monitor's mode, exactly (59.94 is 60000/1001); for a variable refresh its highest
double mode_hz(const wchar_t* device) {
    UINT32 np = 0, nm = 0; if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> p(np); std::vector<DISPLAYCONFIG_MODE_INFO> m(nm); if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, p.data(), &nm, m.data(), nullptr) != ERROR_SUCCESS) return 0;
    for (u32 i = 0; i < np; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME s{}; s.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME; s.header.size = sizeof s; s.header.adapterId = p[i].sourceInfo.adapterId; s.header.id = p[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&s.header) != ERROR_SUCCESS || wcscmp(s.viewGdiDeviceName, device)) continue;
        const auto r = p[i].targetInfo.refreshRate; if (r.Denominator) return (double)r.Numerator / r.Denominator;
    }
    DEVMODEW d{}; d.dmSize = sizeof d; return EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &d) && d.dmDisplayFrequency > 1 ? d.dmDisplayFrequency : 0;
}
void reopen(HMONITOR m) {
    shut(); monitor = m; variable = false; odd = waits = 0; MONITORINFOEXW mi{}; mi.cbSize = sizeof mi; if (!GetMonitorInfoW(m, &mi)) return;
    char name[64]; WideCharToMultiByte(CP_UTF8, 0, mi.szDevice, -1, name, sizeof name, nullptr, nullptr);
    const double hz = mode_hz(mi.szDevice); if (!hz) return; refresh = hz;
    HDC dc = CreateDCW(nullptr, mi.szDevice, nullptr, nullptr); if (!dc) return;
    OpenFromHdc o{}; o.hdc = dc; const bool ok = open_from_hdc(&o) >= 0; DeleteDC(dc); if (!ok) return; adapter = o.adapter; source = o.source; open = true;
    if (!blank()) { shut(); return; } double t = now_s(); u32 odd = 0;        // two dozen blanks: whole periods apart?
    for (int i = 0; i < 24; i++) { if (!blank()) { shut(); return; } const double n = now_s(); odd += uneven(n - t, hz); t = n; }
    variable = odd >= 4; last = t;
    kz_log("display: %s, %.3f Hz%s", name, hz, variable ? ", a variable refresh: frames keep to an even timer" : ", a fixed refresh: frames follow it");
}
bool usable() {
    static const bool found = [] { HMODULE g = GetModuleHandleW(L"gdi32.dll"); if (!g) g = LoadLibraryW(L"gdi32.dll"); if (!g) return false;
        open_from_hdc = (decltype(open_from_hdc))GetProcAddress(g, "D3DKMTOpenAdapterFromHdc"); close_adapter = (decltype(close_adapter))GetProcAddress(g, "D3DKMTCloseAdapter");
        wait_blank = (decltype(wait_blank))GetProcAddress(g, "D3DKMTWaitForVerticalBlankEvent"); return open_from_hdc && close_adapter && wait_blank; }();
    return found && !broken;
}
}

void display_window(void* w) { game_window = (HWND)w; }
void display_size(int& w, int& h) {
    static std::atomic<u64> size{ 0 }; static std::atomic<ULONGLONG> next{ 0 }; const ULONGLONG now = GetTickCount64(); ULONGLONG due = next.load(std::memory_order_relaxed);
    if (now >= due && next.compare_exchange_strong(due, now + 1000)) {
        const HWND win = game_window; MONITORINFOEXW mi{}; mi.cbSize = sizeof mi; DEVMODEW d{}; d.dmSize = sizeof d;
        if (GetMonitorInfoW(win ? MonitorFromWindow(win, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &d) && d.dmPelsWidth >= 320 && d.dmPelsHeight >= 200) size = (u64)d.dmPelsWidth << 32 | d.dmPelsHeight;
    }
    static const u64 told = [] { int a = 0, b = 0; const char* e = getenv("KZ_SCREEN"); return e && sscanf(e, "%dx%d", &a, &b) == 2 ? (u64)a << 32 | (u32)b : 0; }(); // tests: as if the screen were WxH
    const u64 s = told ? told : size.load(); w = (int)(s >> 32); h = (int)(u32)s;
}
double display_hz() { // before the vertical blank thread looked (or when it does not): the mode of the window's monitor
    if (const double r = refresh) return r; HWND w = game_window; HMONITOR m = w ? MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{}; mi.cbSize = sizeof mi; return GetMonitorInfoW(m, &mi) ? mode_hz(mi.szDevice) : 0;
}
double display_follow(bool* sync) {
    *sync = false; if (!usable()) return refresh;
    if (!monitor || (calls++ & 127) == 0) { // the window may have moved to another monitor
        HWND w = game_window; HMONITOR m = w ? MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        if (m != monitor || (!open && !variable && ++failures % 64 == 0)) { reopen(m); if (!open && failures > 3 * 64) { broken = true; kz_log("display: its refresh cannot be followed here; frames keep to a timer"); } }
    }
    *sync = open && !variable; return refresh;
}
bool display_wait() {
    if (!open || variable) return false;
    if (!blank()) { shut(); return false; }
    const double n = now_s(); odd += uneven(n - last, refresh); last = n;
    if (++waits == 256) { if (odd >= 26) { variable = true; kz_log("display: its refresh is variable (%u of 256 blanks were not whole periods apart): frames keep to an even timer", odd); } waits = odd = 0; }
    if (static const bool log = getenv("KZ_PRESENT_LOG") != nullptr; log) { LARGE_INTEGER q; QueryPerformanceCounter(&q); kz_log("refresh %lld", q.QuadPart); }
    return true;
}
#elif defined(__APPLE__)
#include "display_sync.h"
#include "gcm.h"
#include "runtime.h"
#include <CoreGraphics/CoreGraphics.h>
#include <CoreVideo/CoreVideo.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

namespace {
std::atomic<u32> game_display{ 0 };
std::atomic<double> cached_refresh{ 0.0 };

CGDirectDisplayID active_display() {
    const u32 d = game_display.load(std::memory_order_relaxed);
    return d ? CGDirectDisplayID(d) : CGMainDisplayID();
}

bool uneven(double seconds, double hz) {
    const double q = seconds * hz, r = std::round(q);
    return r < 1.0 || std::fabs(q - r) > 0.2;
}

double mode_hz_for(CGDirectDisplayID id, CVDisplayLinkRef link) {
    if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id)) {
        const double hz = CGDisplayModeGetRefreshRate(mode);
        CGDisplayModeRelease(mode);
        if (hz > 1.0) return hz;
    }
    auto from_link = [](CVDisplayLinkRef dl) -> double {
        const CVTime p = CVDisplayLinkGetNominalOutputVideoRefreshPeriod(dl);
        if (!(p.flags & kCVTimeIsIndefinite) && p.timeValue > 0 && p.timeScale > 0)
            return double(p.timeScale) / double(p.timeValue);
        return 0.0;
    };
    if (link) {
        const double hz = from_link(link);
        if (hz > 1.0) return hz;
    }
    CVDisplayLinkRef tmp = nullptr;
    if (CVDisplayLinkCreateWithCGDisplay(id, &tmp) == kCVReturnSuccess && tmp) {
        const double hz = from_link(tmp);
        CVDisplayLinkRelease(tmp);
        if (hz > 1.0) return hz;
    }
    return 0.0;
}

struct DisplayLinkState {
    CVDisplayLinkRef link = nullptr;
    CGDirectDisplayID cur_id = kCGNullDirectDisplay;
    std::mutex mu;
    std::condition_variable cv;
    u64 tick = 0;
    u64 seen = 0;
    bool open = false;
    bool variable = false;
    bool broken = false;
    u32 calls = 0;
    u32 waits = 0;
    u32 odd = 0;
    u32 failures = 0;
    double last = 0.0;

    static CVReturn callback(CVDisplayLinkRef, const CVTimeStamp*, const CVTimeStamp*,
                             CVOptionFlags, CVOptionFlags*, void* ctx) {
        auto* self = static_cast<DisplayLinkState*>(ctx);
        {
            std::lock_guard g(self->mu);
            self->tick++;
        }
        self->cv.notify_one();
        return kCVReturnSuccess;
    }

    void shut() {
        if (link) {
            CVDisplayLinkStop(link);
            CVDisplayLinkRelease(link);
            link = nullptr;
        }
        open = false;
    }

    bool wait_tick() {
        std::unique_lock g(mu);
        const u64 target = seen;
        if (!cv.wait_for(g, std::chrono::milliseconds(250), [&] { return tick != target; }))
            return false;
        seen = tick;
        return true;
    }

    void reopen(CGDirectDisplayID id) {
        shut();
        cur_id = id;
        variable = false;
        odd = waits = 0;
        if (CVDisplayLinkCreateWithCGDisplay(id, &link) != kCVReturnSuccess || !link) {
            link = nullptr;
            return;
        }
        const double hz = mode_hz_for(id, link);
        if (hz <= 1.0) { shut(); return; }
        cached_refresh.store(hz, std::memory_order_relaxed);
        {
            std::lock_guard g(mu);
            seen = tick;
        }
        if (CVDisplayLinkSetOutputCallback(link, callback, this) != kCVReturnSuccess ||
            CVDisplayLinkStart(link) != kCVReturnSuccess) {
            shut();
            return;
        }
        open = true;
        if (!wait_tick()) { shut(); return; }
        double t = gcm_time_ns() * 1e-9;
        u32 probe_odd = 0;
        for (int i = 0; i < 16; ++i) {
            if (!wait_tick()) { shut(); return; }
            const double n = gcm_time_ns() * 1e-9;
            probe_odd += uneven(n - t, hz);
            t = n;
        }
        variable = probe_odd >= 4;
        last = t;
        kz_log("display: macOS display %u, %.3f Hz%s", (unsigned)id, hz,
               variable ? ", a variable refresh: frames keep to an even timer"
                        : ", a fixed refresh: frames follow it");
    }

    ~DisplayLinkState() { shut(); }
};

DisplayLinkState& dl_state() {
    static DisplayLinkState st;
    return st;
}
} // namespace

void display_window(void* w) {
    game_display.store((u32)(uintptr_t)w, std::memory_order_relaxed);
}

void display_size(int& w, int& h) {
    static const u64 told = [] { int a = 0, b = 0; const char* e = getenv("KZ_SCREEN"); return e && sscanf(e, "%dx%d", &a, &b) == 2 ? (u64)a << 32 | (u32)b : 0; }();
    if (told) { w = (int)(told >> 32); h = (int)(u32)told; return; }
    CGDirectDisplayID id = active_display();
    if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id)) {
        w = (int)CGDisplayModeGetPixelWidth(mode);
        h = (int)CGDisplayModeGetPixelHeight(mode);
        CGDisplayModeRelease(mode);
        if (w >= 320 && h >= 200) return;
    }
    w = 1920; h = 1080;
}

double display_hz() {
    if (const double r = cached_refresh.load(std::memory_order_relaxed); r > 1.0) return r;
    const double hz = mode_hz_for(active_display(), nullptr);
    return hz > 1.0 ? hz : 60.0;
}

double display_follow(bool* sync) {
    auto& st = dl_state();
    if (sync) *sync = false;
    if (st.broken) return display_hz();
    if (!st.cur_id || (st.calls++ & 127) == 0) {
        const CGDirectDisplayID id = active_display();
        if (id != st.cur_id || (!st.open && !st.variable && ++st.failures % 64 == 0)) {
            st.reopen(id);
            if (!st.open && st.failures > 3 * 64) {
                st.broken = true;
                kz_log("display: its refresh cannot be followed here; frames keep to a timer");
            }
        }
    }
    if (sync) *sync = st.open && !st.variable;
    return display_hz();
}

bool display_wait() {
    auto& st = dl_state();
    if (!st.open || st.variable) return false;
    if (!st.wait_tick()) { st.shut(); return false; }
    const double hz = cached_refresh.load(std::memory_order_relaxed);
    const double n = gcm_time_ns() * 1e-9;
    st.odd += uneven(n - st.last, hz > 1.0 ? hz : 60.0);
    st.last = n;
    if (++st.waits == 256) {
        if (st.odd >= 26) {
            st.variable = true;
            kz_log("display: its refresh is variable (%u of 256 blanks were not whole periods apart): frames keep to an even timer", st.odd);
        }
        st.waits = st.odd = 0;
    }
    if (static const bool log = getenv("KZ_PRESENT_LOG") != nullptr; log)
        kz_log("refresh %llu", (unsigned long long)gcm_time_ns());
    return true;
}

#pragma clang diagnostic pop
#else
#include "display_sync.h"
#include "runtime.h"
#include <cstdio>
#include <cstdlib>

void display_window(void*) {}
void display_size(int& w, int& h) {
    static const u64 told = [] { int a = 0, b = 0; const char* e = getenv("KZ_SCREEN"); return e && sscanf(e, "%dx%d", &a, &b) == 2 ? (u64)a << 32 | (u32)b : 0; }();
    if (told) { w = (int)(told >> 32); h = (int)(u32)told; return; }
    w = 1920; h = 1080;
}
double display_hz() { return 60.0; }
double display_follow(bool* sync) { if (sync) *sync = false; return display_hz(); }
bool display_wait() { return false; }
#endif
