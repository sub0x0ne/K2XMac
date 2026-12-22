// Port zero merges the game window's keyboard with one extended gamepad.
// AppKit publishes events on the main thread; the guest polls from FpPadThread.
#include "hle.h"
#include "pad_input.h"
#if defined(KZ_UPSTREAM_GPU) || !defined(KZ_HEADLESS)
#include "port_settings.h"
#endif
#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>

namespace {
using macpad::Key;
constexpr u32 uninitialized=0x80121103, bad_parameter=0x80121104, no_device=0x80121107;
std::mutex lock;
u32 ports=0, settings[7]{};
constexpr u32 bit(Key k) { return 1u<<unsigned(k); }
struct Sources {
    bool open=false, focused=false;
    u32 held=0, tapped=0;
    PadState pad{}, pending{};
    macpad::RumbleSink rumble=nullptr;
} input;

void rumble_off(macpad::RumbleSink fn) {
    if (fn) fn(0, 0);
}

// Keyboard axes override only the axis currently being driven. Opposite
// directions cancel. Controller values resume when both keys are released.
u8 axis(Key low,Key high,u8 normal) {
    bool a=input.held&bit(low),b=input.held&bit(high);
    if (a && b) return 128;
    return a ? 0 : b ? 255 : normal;
}
PadState poll() {
    auto s=input.pad;
    u32 keys=input.held|input.tapped;
    s.d1|=u8(keys)|input.pending.d1;
    s.d2|=u8(keys>>8)|input.pending.d2;
    if (keys&bit(Key::L2)) s.l2=255;
    else if (!s.l2) s.l2=input.pending.l2;
    if (keys&bit(Key::R2)) s.r2=255;
    else if (!s.r2) s.r2=input.pending.r2;
    s.lx=axis(Key::WalkLeft,Key::WalkRight,s.lx);
    s.ly=axis(Key::WalkUp,Key::WalkDown,s.ly);
    s.rx=axis(Key::LookLeft,Key::LookRight,s.rx);
    s.ry=axis(Key::LookUp,Key::LookDown,s.ry);
    // Fallback for controllers without hardware motion sensors (Xbox, 8BitDo, keyboard):
    // holding L1+R1 and steering left stick X tilts the virtual Sixaxis roll (-90..+90 deg).
    if (!s.motion && (s.d2 & 0x0C) == 0x0C) {
        const float turn = std::clamp((int(s.lx) - 128) / 127.0f, -1.0f, 1.0f);
        const float a = turn * 1.5707963f;
        auto axis10 = [](float v) -> u16 { return u16(std::clamp(int(std::lround(512.0f + v)), 0, 1023)); };
        s.sx = axis10(113.0f * std::sin(a));
        s.sy = axis10(-113.0f * std::cos(a));
    }
    input.tapped=0; input.pending={};
    return s;
}
}
namespace macpad {
void window(bool open) {
    RumbleSink fn = nullptr;
    {
        std::lock_guard guard(lock);
        fn = input.rumble;
        input={}; input.open=open; input.rumble=fn;
    }
    if (!open) rumble_off(fn);
}
void focus(bool active) {
    RumbleSink fn = nullptr;
    bool stop = false;
    {
        std::lock_guard guard(lock);
        input.focused=active && input.open;
        if (!input.focused) {
            input.held=input.tapped=0;
            input.pad={}; input.pending={};
            fn = input.rumble;
            stop = true;
        }
    }
    if (stop) rumble_off(fn);
}
void key(Key k,bool down) {
    std::lock_guard guard(lock);
    if (!input.focused || k>=Key::Count) return;
    if (down) {
        if (!(input.held&bit(k))) input.tapped|=bit(k);
        input.held|=bit(k);
    } else input.held&=~bit(k);
}
void controller(const PadState& state) {
    std::lock_guard guard(lock);
    if (!input.focused) return;
    // Preserve a short press until a successful GetData, not GetInfo2.
    input.pending.d1|=state.d1&~input.pad.d1;
    input.pending.d2|=state.d2&~input.pad.d2;
    if (state.d2&1) input.pending.l2=state.l2;
    if (state.d2&2) input.pending.r2=state.r2;
    input.pad=state;
}
void disconnect() {
    RumbleSink fn = nullptr;
    {
        std::lock_guard guard(lock);
        input.pad={}; input.pending={};
        fn = input.rumble;
    }
    rumble_off(fn);
}
void rumble_sink(RumbleSink fn) {
    std::lock_guard guard(lock);
    input.rumble = fn;
}
}
HLE(cellPadInit) {
    std::lock_guard guard(lock);
    if (!A32(0) || A32(0)>7) RET(bad_parameter);
    if (ports) RET(0x80121101);
    ports=A32(0);
    kz_log("%s",input.open ? "cellPad: port 0 keyboard + gamepad" : "headless input: no controllers connected");
    RET(OK);
}
HLE(cellPadEnd) {
    macpad::RumbleSink fn = nullptr;
    {
        std::lock_guard guard(lock);
        ports=0; input.tapped=0; input.pending={};
        for (auto& setting : settings) setting=0;
        fn = input.rumble;
    }
    rumble_off(fn);
    RET(OK);
}
HLE(cellPadSetPortSetting) {
    std::lock_guard guard(lock);
    if (!ports) RET(uninitialized);
    if (A32(0)>=7) RET(bad_parameter);
    settings[A32(0)]=A32(1);
    RET(OK);
}
HLE(cellPadGetInfo2) {
    std::lock_guard guard(lock);
    if (!ports) RET(uninitialized);
    const u32 o=A32(0);
    if (!o) RET(bad_parameter);
    std::memset(P(o),0,124);
    st32(P(o),ports);
    for (u32 i=0;i<7;++i) st32(P(o+40+4*i),settings[i]);
    if (input.open) {
        st32(P(o+4),1); st32(P(o+12),1);
        // Standard PS3 pad with pressure data, sensor mode (Sixaxis),
        // high-precision sticks, and actuator/rumble support. Always advertise
        // sensor mode (bit 2 = 0x04) and actuator (bit 4 = 0x10) on connect
        // because Killzone 2 caches device_capability once when port 0 connects.
        st32(P(o+68),0x1f);
    }
    RET(OK);
}
HLE(cellPadGetData) {
    std::lock_guard guard(lock);
    if (!ports) RET(uninitialized);
    const u32 port=A32(0), o=A32(1);
    if (port>=ports || !o) RET(bad_parameter);
    if (port || !input.open) { st32(P(o),0); RET(no_device); }
    const PadState s=poll();
    u16 b[24] = { 0, 0, s.d1, s.d2, s.rx, s.ry, s.lx, s.ly }; auto full = [](int v) { return (u16)(v ? 255 : 0); };
    b[8] = full(s.d1 & 0x20); b[9] = full(s.d1 & 0x80); b[10] = full(s.d1 & 0x10); b[11] = full(s.d1 & 0x40);                  // right, left, up, down
    b[12] = full(s.d2 & 0x10); b[13] = full(s.d2 & 0x20); b[14] = full(s.d2 & 0x40); b[15] = full(s.d2 & 0x80);                // triangle, circle, cross, square
    b[16] = full(s.d2 & 4); b[17] = full(s.d2 & 8); b[18] = s.d2 & 1 ? s.l2 : 0; b[19] = s.d2 & 2 ? s.r2 : 0;                  // L1, R1, L2, R2
    b[20] = s.sx; b[21] = s.sy; b[22] = s.sz; b[23] = s.sg;
    st32(P(o), 24); for (int i = 0; i < 24; i++) st16(P(o + 4 + i * 2), b[i]); RET(OK);
}
HLE(cellPadSetActDirect) {
    u8 small_motor = 0, large_motor = 0;
    macpad::RumbleSink fn = nullptr;
    {
        std::lock_guard guard(lock);
        if (!ports) RET(uninitialized);
        const u32 port = A32(0), param = A32(1);
        if (port >= ports || !param) RET(bad_parameter);
        if (port || !input.open) RET(no_device);
        const u8* p = P(param);
#if defined(KZ_UPSTREAM_GPU) || !defined(KZ_HEADLESS)
        const bool enabled = input.focused && port_settings().vibration;
#else
        const bool enabled = input.focused;
#endif
        if (enabled) {
            small_motor = p[0] ? 1 : 0;
            large_motor = p[1];
        }
        fn = input.rumble;
    }
    if (fn) fn(small_motor, large_motor);
    RET(OK);
}
HLE(cellKbInit) { RET(OK); }
HLE(cellKbEnd) { RET(OK); }
HLE(cellKbGetInfo) { u32 o = A32(0); memset(P(o), 0, 12 + 127); st32(P(o), 127); RET(OK); }
HLE(cellMouseInit) { RET(OK); }
HLE(cellMouseEnd) { RET(OK); }
HLE(cellMouseGetInfo) { u32 o = A32(0); memset(P(o), 0, 12 + 127 * 5); st32(P(o), 127); RET(OK); }
bool pad_xbox_prompts() { return false; }
void pad_rumble_stop() {
    macpad::RumbleSink fn = nullptr;
    {
        std::lock_guard guard(lock);
        fn = input.rumble;
    }
    rumble_off(fn);
}