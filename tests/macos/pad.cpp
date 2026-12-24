// Test the public guest ABI, including button ordering and big-endian fields.
#include "runtime.h"
#include "macos/pad_input.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <thread>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"pad:%d: %s\n",__LINE__,#x); return 1; } } while(0)

int main() {
    using namespace macpad;
    mem_init(); mem_commit(0x20000,0x10000);
    constexpr u32 info=0x20000, data=0x21000;
    auto call=[](const char* name,std::initializer_list<u64> args) {
        PPUContext c{};
        std::copy(args.begin(),args.end(),c.r+3);
        auto f=import_lookup(name); if (!f) std::abort();
        f(c,g_mem); return u32(c.r[3]);
    };
    auto update=[&]{return call("cellPadGetData",{0,data});};
    auto button=[&](int i){return ld16(g_mem+data+4+2*i);};
    auto status=[&](int i){return ld32(g_mem+info+i);};
    CHECK(call("cellPadInit",{7})==0);
    CHECK(update()==0x80121107);
    window(true); focus(true);
    CHECK(call("cellPadGetInfo2",{info})==0 && status(4)==1 && status(12)==1);
    CHECK(status(16)==0 && (status(68)&0x10)==0x10 && (status(68)&4)==4);
    CHECK(call("cellPadSetPortSetting",{0,6})==0);
    CHECK(call("cellPadGetInfo2",{info})==0 && status(40)==6);
    CHECK(call("cellPadGetData",{1,data})==0x80121107);
    CHECK(update()==0 && ld32(g_mem+data)==24);
    CHECK(!button(2) && !button(3) && button(4)==128 && button(7)==128 && button(21)==399);
    for (int i=0;i<16;++i) {
        const auto k=Key(i);
        key(k,true);
        CHECK(update()==0 && button(2)==((1<<i)&255) && button(3)==(1<<i)/256);
        key(k,false);
        CHECK(update()==0 && !button(2) && !button(3));
    }
    key(Key::Cross,true); key(Key::Cross,false); // tap entirely between two polls
    CHECK(call("cellPadGetInfo2",{info})==0);
    CHECK(update()==0 && button(3)==64 && button(14)==255);
    CHECK(update()==0 && !button(3));
    key(Key::Up,true); key(Key::WalkUp,true); key(Key::LookRight,true); key(Key::L2,true);
    CHECK(update()==0 && button(2)==16 && button(10)==255 && button(7)==0 && button(4)==255 && button(18)==255);
    key(Key::WalkDown,true);
    CHECK(update()==0 && button(7)==128);
    focus(false); key(Key::Cross,true);
    CHECK(update()==0 && !button(2) && !button(3) && button(7)==128 && button(4)==128);
    focus(true);
    CHECK(update()==0 && !button(3));
    PadState p; p.d1=0x28; p.d2=0x42; p.rx=245; p.ly=73; p.r2=180;
    p.motion=true; p.sx=410; p.sg=699;
    controller(p); key(Key::WalkRight,true); key(Key::Square,true);
    CHECK(call("cellPadGetInfo2",{info})==0 && status(4)==1 && (status(68)&4));
    CHECK(update()==0 && button(2)==0x28 && button(3)==0xc2 && button(8)==255);
    CHECK(button(4)==245 && button(5)==128 && button(6)==255 && button(7)==73);
    CHECK(button(14)==255 && button(15)==255 && button(19)==180 && button(20)==410 && button(23)==699);
    // Hardware motion overrides the L1+R1 left-stick tilt fallback.
    p.d2=0x0c; p.lx=255; p.motion=true; p.sx=420; p.sy=410;
    controller(p);
    CHECK(update()==0 && button(20)==420 && button(21)==410);
    // Without hardware motion, holding L1+R1 tilts virtual Sixaxis from left stick X.
    key(Key::WalkRight,false); key(Key::Square,false);
    p.motion=false; p.sx=512; p.sy=399; p.lx=255;
    controller(p);
    CHECK(update()==0 && button(20)==625 && button(21)==512);
    p.lx=0;
    controller(p);
    CHECK(update()==0 && button(20)==399 && button(21)==512);
    key(Key::WalkRight,true); key(Key::Square,true);
    disconnect();
    CHECK(update()==0 && !button(2) && button(3)==128 && button(6)==255 && button(7)==128 && button(19)==0);
    // Rumble / actuator routing (cellPadSetActDirect + stop on blur/disconnect/end).
    static uint8_t last_small = 0, last_large = 0;
    static int rumble_calls = 0;
    rumble_sink([](uint8_t s, uint8_t l) { last_small = s; last_large = l; ++rumble_calls; });
    constexpr u32 act = 0x22000;
    g_mem[act] = 1; g_mem[act + 1] = 200;
    CHECK(call("cellPadSetActDirect", {0, act}) == 0 && last_small == 1 && last_large == 200);
    g_mem[act] = 5; g_mem[act + 1] = 0; // small motor normalizes nonzero to 1
    CHECK(call("cellPadSetActDirect", {0, act}) == 0 && last_small == 1 && last_large == 0);
    CHECK(call("cellPadSetActDirect", {1, act}) == 0x80121107); // port 1 disconnected
    CHECK(call("cellPadSetActDirect", {7, act}) == 0x80121104); // out of range
    CHECK(call("cellPadSetActDirect", {0, 0}) == 0x80121104);   // null param
    focus(false);
    CHECK(last_small == 0 && last_large == 0);
    g_mem[act] = 1; g_mem[act + 1] = 180;
    CHECK(call("cellPadSetActDirect", {0, act}) == 0 && last_small == 0 && last_large == 0); // unfocused stays silent
    focus(true);
    CHECK(call("cellPadSetActDirect", {0, act}) == 0 && last_small == 1 && last_large == 180);
    disconnect();
    CHECK(last_small == 0 && last_large == 0);
    CHECK(call("cellPadSetActDirect", {0, act}) == 0 && last_small == 1 && last_large == 180);
    rumble_sink(nullptr);
    focus(false); focus(true);
    // Controller button remapping presets, custom mappings, analog trigger handling, and serialization.
    {
        const PadRemap orig = pad_remap_preset(PadPreset::Original);
        const PadRemap alt2 = pad_remap_preset(PadPreset::ModernTriggers);
        const PadRemap std1 = pad_remap_preset(PadPreset::ModernStandard1);
        CHECK(pad_remap_detect_preset(orig) == PadPreset::Original);
        CHECK(pad_remap_detect_preset(alt2) == PadPreset::ModernTriggers);
        CHECK(pad_remap_detect_preset(std1) == PadPreset::ModernStandard1);
        CHECK(pad_remap_format(orig) == "default");

        PadRemap parsed;
        CHECK(pad_remap_parse(pad_remap_format(alt2), parsed) && parsed == alt2);
        CHECK(pad_remap_parse(pad_remap_format(std1), parsed) && parsed == std1);
        CHECK(pad_remap_parse("modern_triggers", parsed) && parsed == alt2);
        CHECK(pad_remap_parse("modern_standard1", parsed) && parsed == std1);
        CHECK(pad_remap_parse("cross=circle,circle=cross,select=none", parsed));
        CHECK(pad_remap_detect_preset(parsed) == PadPreset::Custom);
        CHECK(parsed.map[int(Key::Cross)] == uint8_t(Key::Circle));
        CHECK(parsed.map[int(Key::Circle)] == uint8_t(Key::Cross));
        CHECK(parsed.map[int(Key::Select)] == kPadButtonUnbound);
        CHECK(!pad_remap_parse("bogus=cross", parsed));
        CHECK(!pad_remap_parse("cross=bogus", parsed));
        CHECK(!pad_remap_parse("missing_equals", parsed));

        // ModernTriggers (Alternate 2): physical L2/R2 trigger PS3 L1/R1; physical L1/R1 supply full L2/R2 pressure.
        set_remap(alt2);
        CHECK(get_remap() == alt2);
        PadState raw;
        raw.d2 = 0x03; // physical L2 + R2
        raw.l2 = 190;
        raw.r2 = 210;
        controller(raw);
        CHECK(update() == 0 && button(3) == 0x0C && button(16) == 255 && button(17) == 255 && button(18) == 0 && button(19) == 0);
        raw = {};
        raw.d2 = 0x0C; // physical L1 + R1
        controller(raw);
        CHECK(update() == 0 && button(3) == 0x03 && button(18) == 255 && button(19) == 255 && button(16) == 0 && button(17) == 0);

        // ModernStandard1: physical L2 -> R3, R2 -> R1, L1 -> L2 (255), R1 -> R2 (255), R3 -> L1.
        set_remap(std1);
        raw = {};
        raw.d1 = 0x04; // physical R3
        raw.d2 = 0x07; // physical L2 + R2 + L1
        raw.l2 = 160;
        raw.r2 = 220;
        controller(raw);
        // Expected PS3 output: d1 = R3 (0x04), d2 = L2 (0x01) | L1 (0x04) | R1 (0x08) = 0x0D, l2 = 255, r2 = 0
        CHECK(update() == 0 && button(2) == 0x04 && button(3) == 0x0D && button(16) == 255 && button(17) == 255 && button(18) == 255 && button(19) == 0);

        // Unbound button is suppressed; keyboard input remains unremapped.
        PadRemap custom = orig;
        custom.map[int(Key::Cross)] = kPadButtonUnbound;
        set_remap(custom);
        raw = {}; raw.d2 = 0x40; // physical Cross
        controller(raw);
        CHECK(update() == 0 && button(3) == 0);
        key(Key::Cross, true);
        CHECK(update() == 0 && button(3) == 0x40);
        key(Key::Cross, false);

        // Reset back to Original for subsequent tests.
        set_remap(orig);
        disconnect();
        CHECK(update() == 0 && !button(2) && !button(3));
    }
    // The guest polls from another thread. Never see a torn pair of stick samples.
    std::thread writer([]{
        for (int i=0;i<20000;++i) {
            PadState s; s.rx=s.ly=(i&1) ? 0 : 255; controller(s);
        }
    });
    bool coherent=true;
    for (int i=0;i<20000;++i) coherent &= update()==0 && button(4)==button(7);
    writer.join(); CHECK(coherent);
    window(false);
    CHECK(update()==0x80121107 && !ld32(g_mem+data));
    CHECK(call("cellPadEnd",{})==0 && update()==0x80121103);
    std::puts("pad: 16 buttons, axes, pressure, sensors, rumble, remap, tap, blur, disconnect and concurrent guest reads passed");
}
