// cellSysutil callbacks and what reports through them: quit requests, the system menu, on-screen keyboard. Also libc heaps and cellRtc.
// The console queues events and delivers them when the game calls cellSysutilCheckCallback; so does this file.
// Statuses the engine handles (0x62D20, 0xB28678): 0x101 quit, 0x131/0x132 system menu opened/closed, 0x503..0x507 keyboard, 0x801/0x802 network dialog.
#include "services.h"
#include "sysutil.h"
#ifndef KZ_HEADLESS
#include "dialogs.h"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

// ---- guest memory owned by the services
static constexpr u32 SVC_LO = 0xE4000000, SVC_HI = 0xE8000000;
u32 svc_alloc(u32 n, u32 align) {
    static std::mutex m; static u32 top = SVC_LO; std::lock_guard g(m); if (align < 16) align = 16;
    u32 a = (top + align - 1) & ~(align - 1), e = (a + n + 0xFFFF) & ~0xFFFFu, c = (top + 0xFFFF) & ~0xFFFFu; if (n > SVC_HI - SVC_LO || e > SVC_HI) kz_fatal(nullptr, "services are out of guest memory");
    if (e > c) mem_commit(c, e - c); top = a + n; return a;
}

#ifndef KZ_HEADLESS
// ---- console id. The game mixes it into data for its online services; here it is a random number that never leaves the PC.
u32 system_psid(u32 out) {
    static std::mutex m; std::lock_guard g(m); std::vector<u8> d; auto p = fs_user_root() / "dev_hdd0/openpsid.bin";
    if (!read_file(p, d) || d.size() != 16) { d.resize(16); BCryptGenRandom(nullptr, d.data(), 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG); if (!replace_file(p, d.data(), 16)) kz_log("cannot write openpsid.bin"); }
    memcpy(P(out), d.data(), 16); return OK;
}
#endif
// ---- events
struct Pending { u64 status, param; };
static std::mutex lock; static struct { u32 fn, arg; } callbacks[4]; static std::deque<Pending> queue;
void sysutil_event(u64 status, u64 param) { std::lock_guard g(lock); queue.push_back({ status, param }); }
bool sysutil_request_exit() { static std::atomic<bool> asked; if (asked.exchange(true)) return false; kz_log("quit requested"); sysutil_event(0x0101, 0); return true; }
void sysutil_menu(bool open) { sysutil_event(open ? 0x0131 : 0x0132, 0); }

#ifndef KZ_HEADLESS
static BOOL WINAPI on_console(DWORD) { // Ctrl+C or closing the console: ask the engine first, end the process if it was already asked
    if (!sysutil_request_exit()) return FALSE; Sleep(5000); return TRUE;
}
#endif
HLE(cellSysutilRegisterCallback) { // (slot, function, argument)
#ifndef KZ_HEADLESS
    static std::once_flag once; std::call_once(once, [] { SetConsoleCtrlHandler(on_console, TRUE); });
#endif
    if (A32(0) > 3) RET(0x8002B102); std::lock_guard g(lock); callbacks[A32(0)] = { A32(1), A32(2) }; RET(OK);
}
HLE(cellSysutilUnregisterCallback) { if (A32(0) > 3) RET(0x8002B102); std::lock_guard g(lock); callbacks[A32(0)] = {}; RET(OK); }
HLE(cellSysutilCheckCallback) {
    for (;;) {
        Pending p; u32 fn[4], arg[4];
        { std::lock_guard g(lock); if (queue.empty()) break; p = queue.front(); queue.pop_front(); for (int i = 0; i < 4; i++) { fn[i] = callbacks[i].fn; arg[i] = callbacks[i].arg; } }
        GuestFrame f(ctx, 16); kz_log("system event %llX", p.status); for (int i = 0; i < 4; i++) if (fn[i]) guest_fn(ctx, fn[i], p.status, p.param, (u64)arg[i]);
    }
    RET(OK);
}
// Music from the console's own menu has no counterpart here: other Windows programs play next to the game whatever it asks for.
HLE(cellSysutilEnableBgmPlayback) { kz_log("the game allows system music"); RET(OK); }
HLE(cellSysutilDisableBgmPlayback) { kz_log("the game does not want system music"); RET(OK); }

// ---- on-screen keyboard: a native text field. Order seen by the engine: 0x503 finished -> cellOskDialogUnloadAsync -> 0x504 unloaded.
static std::mutex osk_lock; static bool osk_open, osk_done; static std::u16string osk_text; static u32 osk_result; static size_t osk_limit;
static std::u16string guest_text(u32 a, size_t max) { std::u16string s; for (size_t i = 0; a && i < max; i++) { u16 c = ld16(P(a + (u32)i * 2)); if (!c) break; s += (char16_t)c; } return s; }
HLE(cellOskDialogAddSupportLanguage) { RET(OK); }          // Windows input methods cover every language at all times
HLE(cellOskDialogSetKeyLayoutOption) { RET(A32(0) & ~3u || !A32(0) ? 0x8002B105 : OK); }
HLE(cellOskDialogSetDeviceMask) { RET(OK); }               // which controllers drive the console's panel; the native dialog is driven by keyboard and mouse
HLE(cellOskDialogLoadAsync) { // (container, {panel flags, first panel, f32 x, y, prohibitions}*, {u16* message, u16* initial text, s32 limit}*)
    u32 q = A32(2); if (!A32(1) || !q) RET(0x8002B103); std::lock_guard g(osk_lock); if (osk_open) RET(0x8002B101);
    size_t lim = ld32(P(q + 8)); if (!lim || lim > 512) RET(0x8002B105); auto wide = [](const std::u16string& s) { return std::wstring(s.begin(), s.end()); };
    std::wstring msg = wide(guest_text(ld32(P(q)), 256)), init = wide(guest_text(ld32(P(q + 4)), lim)); osk_open = true; osk_done = false; osk_limit = lim; sysutil_event(0x0502, 0);
#ifdef KZ_HEADLESS
    // A headless process cannot collect text. Deliver a cancellation, not an
    // invented user response, through the ordinary sysutil event sequence.
    osk_text.clear(); osk_result = 1; osk_done = true;
    sysutil_event(0x0503, 0); RET(OK);
#else
    std::thread([msg, init, lim] {
        std::wstring t = init; TextResult r = dialog_text(msg.c_str(), t, lim);
        { std::lock_guard g(osk_lock); osk_text = r == TextResult::ok ? std::u16string(t.begin(), t.end()) : u""; osk_result = r == TextResult::ok ? (t.empty() ? 3 : 0) : r == TextResult::cancelled ? 1 : 2; osk_done = true; }
        sysutil_event(0x0503, 0);
     }).detach(); RET(OK);
#endif
}
HLE(cellOskDialogAbort) {
    { std::lock_guard g(osk_lock); if (!osk_open) RET(0x8002B102); }
#ifndef KZ_HEADLESS
    dialog_text_abort();
#endif
    RET(OK);
}
HLE(cellOskDialogUnloadAsync) { // ({s32 result: 0 entered, 1 cancelled, 2 aborted, 3 empty; s32 buffer size in characters; u16* buffer}*)
    std::lock_guard g(osk_lock); if (!osk_open) RET(0x8002B102); if (!osk_done) RET(0x8002B101); u32 o = A32(0);
    if (o) { u32 cap = ld32(P(o + 4)), b = ld32(P(o + 8)); st32(P(o), osk_result); size_t n = std::min<size_t>(osk_text.size(), cap); if (b) { for (size_t i = 0; i < n; i++) st16(P(b + (u32)i * 2), osk_text[i]); if (n < osk_limit) st16(P(b + (u32)n * 2), 0); } }
    osk_open = false; sysutil_event(0x0504, 0); RET(OK);
}

// ---- heaps of the system C library (sysPrxForUser), used by the mixer library
struct Heap { std::map<u32, u32> used, free; std::vector<u32> chunks; std::string name; };     // address -> size
static std::mutex heap_lock; static std::map<u32, Heap> heaps; static u32 heap_next = 0x7E000001;
static bool heap_grow(Heap& h, u32 need) { u32 sz = (need + 0xFFFF) & ~0xFFFFu, a = mem_alloc(sz, 0x10000); if (!a) return false; h.chunks.push_back(a); h.free[a] = sz; return true; }
static u32 heap_take(Heap& h, u32 align, u32 n) {
    if (align < 16) align = 16; if (align & (align - 1) || n > 0x10000000) return 0; n = std::max(16u, (n + 15) & ~15u);
    for (int round = 0; round < 2; round++) {
        for (auto i = h.free.begin(); i != h.free.end(); ++i) {
            u32 a = i->first, s = i->second, at = (a + align - 1) & ~(align - 1); if (at - a > s || s - (at - a) < n) continue;
            h.free.erase(i); if (at > a) h.free[a] = at - a; if (at + n < a + s) h.free[at + n] = a + s - at - n; h.used[at] = n; return at;
        }
        if (!round && !heap_grow(h, n + (align > 0x10000 ? align : 0))) return 0;
    }
    return 0;
}
static bool heap_give(Heap& h, u32 a) {
    auto i = h.used.find(a); if (i == h.used.end()) return false; u32 s = i->second; h.used.erase(i);
    auto n = h.free.lower_bound(a); bool chunk = false; for (u32 c : h.chunks) chunk |= c == a + s;
    if (n != h.free.end() && n->first == a + s && !chunk) { s += n->second; n = h.free.erase(n); }
    bool first = false; for (u32 c : h.chunks) first |= c == a;
    if (n != h.free.begin() && !first) { auto p = std::prev(n); if (p->first + p->second == a) { p->second += s; return true; } }
    h.free[a] = s; return true;
}
HLE(_sys_heap_create_heap) { // (name, size, flags, 0): the only caller passes flags 0x110000, whose meaning is not known; the heap grows when needed
    std::lock_guard g(heap_lock); Heap h; h.name = A32(0) ? (char*)P(A(0)) : ""; if (!heap_grow(h, std::max(A32(1), 16u))) RET(0);
    kz_log("heap %s: %u KB", h.name.c_str(), A32(1) >> 10); u32 id = heap_next++; heaps[id] = std::move(h); ctx.r[3] = id;
}
static void heap_alloc(PPUContext& ctx, u32 align, u32 n) { std::lock_guard g(heap_lock); auto i = heaps.find(A32(0)); if (i == heaps.end()) kz_fatal(&ctx, "allocation from unknown heap %08X", A32(0)); u32 a = heap_take(i->second, align, n); if (!a) kz_log("heap %s: no room for %u bytes", i->second.name.c_str(), n); ctx.r[3] = a; }
HLE(_sys_heap_malloc) { heap_alloc(ctx, 16, A32(1)); }
HLE(_sys_heap_memalign) { heap_alloc(ctx, A32(1), A32(2)); }
HLE(_sys_heap_free) { std::lock_guard g(heap_lock); auto i = heaps.find(A32(0)); if (A32(1) && (i == heaps.end() || !heap_give(i->second, A32(1)))) kz_fatal(&ctx, "free of %08X, which heap %08X does not own", A32(1), A32(0)); RET(OK); }
HLE(_sys_heap_delete_heap) { std::lock_guard g(heap_lock); auto i = heaps.find(A32(0)); if (i == heaps.end()) RET(EINVAL_); for (u32 c : i->second.chunks) mem_free(c); heaps.erase(i); RET(OK); }

// ---- cellRtc. Imported, but no code in this executable calls it. Ticks are microseconds since 0001-01-01 UTC.
static constexpr u64 RTC_1601 = 504911232000000ull * 100; // microseconds from year 1 to the Windows epoch
#ifdef KZ_HEADLESS
constexpr u64 unix_epoch_us = 62135596800000000ull;
static u64 rtc_now() {
    using namespace std::chrono;
    return unix_epoch_us + duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}
static bool local_clock(u64 tick, std::tm& t) {
    const time_t seconds = time_t(tick / 1000000) - time_t(unix_epoch_us / 1000000);
    return localtime_r(&seconds, &t) != nullptr && t.tm_year >= -1899 && t.tm_year <= 8099;
}
HLE(cellRtcGetCurrentClockLocalTime) {
    const u32 o = A32(0); if (!o) RET(0x80010601);
    const auto tick = rtc_now(); std::tm t{};
    if (!local_clock(tick, t)) RET(0x80010602);
    const int fields[] = {t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec};
    for (unsigned i=0; i<6; ++i) st16(P(o+2*i), u16(fields[i]));
    st32(P(o+12), tick % 1000000); RET(OK);
}
HLE(cellRtcFormatRfc2822LocalTime) {
    if (!A32(0) || !A32(1)) RET(0x80010601);
    std::tm t{};
    if (!local_clock(ld64(P(A32(1))), t)) RET(0x80010602);
    static const char* days[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    static const char* months[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
    const int off = int(t.tm_gmtoff/60);
    snprintf((char*)P(A32(0)),32,"%s, %02d %s %04d %02d:%02d:%02d %c%02d%02d", days[t.tm_wday], t.tm_mday,
        months[t.tm_mon], t.tm_year+1900, t.tm_hour, t.tm_min, t.tm_sec, off<0 ? '-' : '+', std::abs(off)/60, std::abs(off)%60);
    RET(OK);
}
#else
static u64 rtc_now() { FILETIME f; GetSystemTimePreciseAsFileTime(&f); return RTC_1601 + ((u64)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10; }
HLE(cellRtcGetCurrentClockLocalTime) { SYSTEMTIME t; GetLocalTime(&t); u32 o = A32(0); if (!o) RET(0x80010601); const WORD v[] = { t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond }; for (int i = 0; i < 6; i++) st16(P(o + i * 2), v[i]); st32(P(o + 12), t.wMilliseconds * 1000u); RET(OK); }
HLE(cellRtcFormatRfc2822LocalTime) { // (text[32], tick*): "Fri, 27 Feb 2009 13:05:09 +0100"
    if (!A32(0) || !A32(1)) RET(0x80010601); u64 t = ld64(P(A(1))); if (t < RTC_1601) RET(0x80010602); u64 w = (t - RTC_1601) * 10; FILETIME u{ (DWORD)w, (DWORD)(w >> 32) }, l; SYSTEMTIME us, s; FileTimeToSystemTime(&u, &us); SystemTimeToTzSpecificLocalTime(nullptr, &us, &s); SystemTimeToFileTime(&s, &l);
    s64 off = ((s64)((u64)l.dwHighDateTime << 32 | l.dwLowDateTime) - (s64)((u64)u.dwHighDateTime << 32 | u.dwLowDateTime)) / 600000000; static const char* d[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" }, *m[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    off = (off + (off < 0 ? -1 : 1)) / 5 * 5; snprintf((char*)P(A(0)), 32, "%s, %02d %s %04d %02d:%02d:%02d %c%02d%02d", d[s.wDayOfWeek], s.wDay, m[s.wMonth - 1], s.wYear, s.wHour, s.wMinute, s.wSecond, off < 0 ? '-' : '+', (int)(std::abs(off) / 60), (int)(std::abs(off) % 60)); RET(OK); // offsets are whole multiples of five minutes; the division evens out the lost milliseconds
}
#endif
HLE(cellRtcGetCurrentTick) { if (!A32(0)) RET(0x80010601); st64(P(A(0)), rtc_now()); RET(OK); }
HLE(cellRtcGetWin32FileTime) { if (!A32(0) || !A32(1)) RET(0x80010601); u64 t = ld64(P(A(0))); if (t < RTC_1601) RET(0x80010602); st64(P(A(1)), (t - RTC_1601) * 10); RET(OK); }
HLE(cellRtcGetDayOfWeek) { s32 y = (s32)A32(0), m = (s32)A32(1), d = (s32)A32(2); if (y < 1 || m < 1 || m > 12 || d < 1 || d > 31) RET(0x80010602); static const int k[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 }; if (m < 3) y--; RET((y + y / 4 - y / 100 + y / 400 + k[m - 1] + d) % 7); }

// ---- brightness setting: the game passes 0.8 to 1.2 from its slider (0xA47BA0)
static std::atomic<float> gamma_value{ 1.0f };
float video_gamma() { return gamma_value; }
HLE(cellVideoOutSetGamma) { float g = (float)ctx.f[1].d; if (A32(0) || !(g >= 0.8f && g <= 1.2f)) RET(0x8002B222); gamma_value = g; kz_log("display gamma %.2f", g); RET(OK); }

#ifndef KZ_HEADLESS
namespace rsx { extern bool (*kz_window_close)(); }             // gpu/vk.cpp
static const bool close_hook = [] { rsx::kz_window_close = sysutil_request_exit; return true; }();
#endif
