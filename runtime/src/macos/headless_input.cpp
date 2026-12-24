// Port zero merges the game window's keyboard with one extended gamepad.
// AppKit publishes events on the main thread; the guest polls from FpPadThread.
#include "hle.h"
#include "pad_input.h"
#if defined(KZ_UPSTREAM_GPU) || !defined(KZ_HEADLESS)
#include "port_settings.h"
#endif
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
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
macpad::PadRemap active_remap{};

constexpr const char* kButtonTokens[macpad::kPadButtonCount] = {
    "select", "l3", "r3", "start", "up", "right", "down", "left",
    "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"
};

std::string_view trim_view(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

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
void controller(const PadState& raw_state) {
    std::lock_guard guard(lock);
    if (!input.focused) return;
    const PadState state = pad_remap_apply(raw_state, active_remap);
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
void set_remap(const PadRemap& remap) {
    std::lock_guard guard(lock);
    for (int i = 0; i < kPadButtonCount; ++i) {
        active_remap.map[i] = (remap.map[i] < kPadButtonCount || remap.map[i] == kPadButtonUnbound)
            ? remap.map[i] : uint8_t(i);
    }
}
PadRemap get_remap() {
    std::lock_guard guard(lock);
    return active_remap;
}

bool PadRemap::operator==(const PadRemap& o) const {
    return std::memcmp(map, o.map, sizeof(map)) == 0;
}

PadRemap pad_remap_preset(PadPreset preset) {
    PadRemap r;
    if (preset == PadPreset::ModernTriggers) {
        // Swap L2 <-> L1 and R2 <-> R1 (pair with in-game Alternate 2 for Hold-L2 Aim, R2 Fire).
        r.map[int(Key::L2)] = uint8_t(Key::L1);
        r.map[int(Key::R2)] = uint8_t(Key::R1);
        r.map[int(Key::L1)] = uint8_t(Key::L2);
        r.map[int(Key::R1)] = uint8_t(Key::R2);
    } else if (preset == PadPreset::ModernStandard1) {
        // Works immediately on default Standard 1: L2 Aim (R3), R2 Fire (R1), L1 Cover (L2), R1 Grenade (R2), R3 Melee (L1).
        r.map[int(Key::L2)] = uint8_t(Key::R3);
        r.map[int(Key::R2)] = uint8_t(Key::R1);
        r.map[int(Key::L1)] = uint8_t(Key::L2);
        r.map[int(Key::R1)] = uint8_t(Key::R2);
        r.map[int(Key::R3)] = uint8_t(Key::L1);
    }
    return r;
}

PadPreset pad_remap_detect_preset(const PadRemap& remap) {
    if (remap == pad_remap_preset(PadPreset::Original)) return PadPreset::Original;
    if (remap == pad_remap_preset(PadPreset::ModernTriggers)) return PadPreset::ModernTriggers;
    if (remap == pad_remap_preset(PadPreset::ModernStandard1)) return PadPreset::ModernStandard1;
    return PadPreset::Custom;
}

const char* pad_button_token(int idx) {
    if (idx == kPadButtonUnbound) return "none";
    if (idx >= 0 && idx < kPadButtonCount) return kButtonTokens[idx];
    return nullptr;
}

int pad_button_from_token(std::string_view token) {
    token = trim_view(token);
    if (iequals(token, "none") || iequals(token, "disabled") || iequals(token, "unbound")) {
        return kPadButtonUnbound;
    }
    for (int i = 0; i < kPadButtonCount; ++i) {
        if (iequals(token, kButtonTokens[i])) return i;
    }
    return -1;
}

std::string pad_remap_format(const PadRemap& remap) {
    std::string out;
    for (int i = 0; i < kPadButtonCount; ++i) {
        if (remap.map[i] == uint8_t(i)) continue;
        const char* dst = pad_button_token(remap.map[i]);
        if (!dst) continue;
        if (!out.empty()) out.push_back(',');
        out += kButtonTokens[i];
        out.push_back('=');
        out += dst;
    }
    return out.empty() ? "default" : out;
}

bool pad_remap_parse(std::string_view spec, PadRemap& out) {
    spec = trim_view(spec);
    if (spec.empty() || iequals(spec, "default") || iequals(spec, "original")) {
        out = pad_remap_preset(PadPreset::Original);
        return true;
    }
    if (iequals(spec, "modern_triggers") || iequals(spec, "modern_alt2") || iequals(spec, "modern")) {
        out = pad_remap_preset(PadPreset::ModernTriggers);
        return true;
    }
    if (iequals(spec, "modern_standard1") || iequals(spec, "modern_std1")) {
        out = pad_remap_preset(PadPreset::ModernStandard1);
        return true;
    }
    PadRemap result;
    size_t pos = 0;
    while (pos < spec.size()) {
        size_t comma = spec.find(',', pos);
        std::string_view part = trim_view(comma == std::string_view::npos
            ? spec.substr(pos) : spec.substr(pos, comma - pos));
        pos = (comma == std::string_view::npos) ? spec.size() : comma + 1;
        if (part.empty()) continue;
        const size_t eq = part.find('=');
        if (eq == std::string_view::npos) return false;
        const int src = pad_button_from_token(part.substr(0, eq));
        const int dst = pad_button_from_token(part.substr(eq + 1));
        if (src < 0 || src >= kPadButtonCount) return false;
        if (dst < 0 || (dst >= kPadButtonCount && dst != kPadButtonUnbound)) return false;
        result.map[src] = uint8_t(dst);
    }
    out = result;
    return true;
}

PadState pad_remap_apply(const PadState& raw, const PadRemap& remap) {
    PadState out = raw;
    out.d1 = 0;
    out.d2 = 0;
    out.l2 = 0;
    out.r2 = 0;
    for (int phys = 0; phys < kPadButtonCount; ++phys) {
        const uint8_t dst = remap.map[phys];
        if (dst >= kPadButtonCount) continue;
        const bool pressed = (phys < 8)
            ? ((raw.d1 & (1u << phys)) != 0)
            : ((raw.d2 & (1u << (phys - 8))) != 0);
        uint8_t pressure = 0;
        if (phys == int(Key::L2)) pressure = raw.l2 ? raw.l2 : (pressed ? 255 : 0);
        else if (phys == int(Key::R2)) pressure = raw.r2 ? raw.r2 : (pressed ? 255 : 0);
        else pressure = pressed ? 255 : 0;

        if (pressed) {
            if (dst < 8) out.d1 |= uint8_t(1u << dst);
            else out.d2 |= uint8_t(1u << (dst - 8));
        }
        if (dst == int(Key::L2)) out.l2 = std::max(out.l2, pressure);
        else if (dst == int(Key::R2)) out.r2 = std::max(out.r2, pressure);
    }
    return out;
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