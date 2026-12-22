// AppKit and Game Controller callbacks stay on the main thread; the game
// receives only the PS3-format snapshot, never a GCController object.
#import <Cocoa/Cocoa.h>
#import <GameController/GameController.h>
#import <Carbon/Carbon.h>
#include "gamepad.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
uint8_t stick(float v) {
    // Ignore centre drift, then rescale the usable range to reach both ends.
    constexpr float dead=.12f;
    if (!std::isfinite(v) || std::abs(v)<=dead) return 128;
    float scaled=std::clamp((std::abs(v)-dead)/(1-dead),0.f,1.f);
    return uint8_t(std::lround(128+(v>0 ? 127.f : -128.f)*scaled));
}
uint8_t pressure(float v) {
    return std::isfinite(v) ? uint8_t(std::lround(255*std::clamp(v,0.f,1.f))) : 0;
}
uint16_t sensor(double v) {
    return std::isfinite(v) ? uint16_t(std::lround(std::clamp(512.+v,0.,1023.))) : 512;
}
}

PadState mac_gamepad_state(GCExtendedGamepad* g) {
    PadState s;
    if (!g) return s;
    bool select=g.buttonOptions.isPressed;
    if ([g isKindOfClass:GCDualSenseGamepad.class]) select|=((GCDualSenseGamepad*)g).touchpadButton.isPressed;
    if ([g isKindOfClass:GCDualShockGamepad.class]) select|=((GCDualShockGamepad*)g).touchpadButton.isPressed;
    s.d1=select | g.leftThumbstickButton.isPressed<<1 | g.rightThumbstickButton.isPressed<<2 |
        g.buttonMenu.isPressed<<3 | g.dpad.up.isPressed<<4 | g.dpad.right.isPressed<<5 |
        g.dpad.down.isPressed<<6 | g.dpad.left.isPressed<<7;
    s.l2=pressure(g.leftTrigger.value); s.r2=pressure(g.rightTrigger.value);
    // Apple labels the bottom/right/left/top face positions A/B/X/Y.
    s.d2=(s.l2>30) | (s.r2>30)<<1 | g.leftShoulder.isPressed<<2 | g.rightShoulder.isPressed<<3 |
        g.buttonY.isPressed<<4 | g.buttonB.isPressed<<5 | g.buttonA.isPressed<<6 | g.buttonX.isPressed<<7;
    s.lx=stick(g.leftThumbstick.xAxis.value); s.ly=stick(-g.leftThumbstick.yAxis.value);
    s.rx=stick(g.rightThumbstick.xAxis.value); s.ry=stick(-g.rightThumbstick.yAxis.value);
    return s;
}

namespace {
GCController* current;
id connected,disconnected;
bool focused=false, motionReady=false;
void sample() {
    if (!focused || !current) return;
    auto s=mac_gamepad_state(current.extendedGamepad);
    GCMotion* m=current.motion;
    if (motionReady && m) {
        GCAcceleration a = m.hasGravityAndUserAcceleration
            ? GCAcceleration{ m.gravity.x + m.userAcceleration.x,
                              m.gravity.y + m.userAcceleration.y,
                              m.gravity.z + m.userAcceleration.z }
            : m.acceleration;
        // Apple +X right, +Y forward, +Z up; gravity at rest is (0, 0, -1).
        // Clockwise roll puts gravity along +X -> sx = 512 + 113, sy = 512.
        s.sx=sensor(113*a.x); s.sy=sensor(113*a.z); s.sz=sensor(-113*a.y);
        if (m.hasRotationRate) s.sg=sensor(-m.rotationRate.z*123/1.5707963267948966);
        s.motion=true;
    }
    macpad::controller(s);
}
void motionEnabled(bool enable) {
    GCMotion* m=current.motion;
    if (m) {
        m.sensorsActive=enable;
        if (enable && !m.sensorsRequireManualActivation) motionReady=true;
    }
    if (!enable) motionReady=false;
}
void detach() {
    current.extendedGamepad.valueChangedHandler=nil;
    current.motion.valueChangedHandler=nil;
    motionEnabled(false);
    current=nil;
    macpad::disconnect();
}
void attach(GCController* device) {
    if (current || !device.extendedGamepad) return;
    current=device;
    // Game Controller delivers changes on the main queue by default. Ignore
    // in-flight notifications from the previous controller after hot unplug.
    current.extendedGamepad.valueChangedHandler=^(GCExtendedGamepad* g,GCControllerElement*) {
        if (g==current.extendedGamepad) sample();
    };
    current.motion.valueChangedHandler=^(GCMotion* m) {
        if (m!=current.motion || !focused) return;
        motionReady=true;
        sample();
    };
    motionEnabled(focused);
    sample();
    std::fprintf(stderr,"controller: %s (%s) on port 0%s\n",device.vendorName.UTF8String ?: "gamepad",
                 device.productCategory.UTF8String ?: "extended",
                 device.motion ? " (motion sensors available)" : "");
}
}

void mac_input_start() {
    macpad::window(true);
    NSNotificationCenter* center=NSNotificationCenter.defaultCenter;
    connected=[center addObserverForName:GCControllerDidConnectNotification object:nil queue:NSOperationQueue.mainQueue
        usingBlock:^(NSNotification* note) { attach(note.object); }];
    disconnected=[center addObserverForName:GCControllerDidDisconnectNotification object:nil queue:NSOperationQueue.mainQueue
        usingBlock:^(NSNotification* note) {
            if (note.object!=current) return;
            detach();
            std::fprintf(stderr,"controller: disconnected; keyboard remains on port 0\n");
            for (GCController* pad in GCController.controllers) if (pad!=note.object) attach(pad);
        }];
    for (GCController* pad in GCController.controllers) attach(pad);
}
void mac_input_focus(bool active) {
    focused=active;
    macpad::focus(active);
    motionEnabled(active);
    if (active) sample();
}
void mac_input_stop() {
    auto* center=NSNotificationCenter.defaultCenter;
    if (connected) [center removeObserver:connected];
    if (disconnected) [center removeObserver:disconnected];
    connected=disconnected=nil;
    detach(); focused=false; macpad::window(false);
}

bool mac_input_key(NSEvent* e) {
    using macpad::Key;
    if (!focused) return false;
    const bool down=e.type==NSEventTypeKeyDown;
    if (e.type==NSEventTypeFlagsChanged) {
        if (e.keyCode!=kVK_Shift && e.keyCode!=kVK_RightShift) return false;
        macpad::key(Key::L3,(e.modifierFlags&NSEventModifierFlagShift)!=0);
        return true;
    }
    if (!down && e.type!=NSEventTypeKeyUp) return false;
    // Keep Command shortcuts in AppKit. A release still clears a game key
    // if Command was pressed after that key went down.
    if (down && (e.modifierFlags&NSEventModifierFlagCommand)) return false;
    Key k;
    switch (e.keyCode) {
    case kVK_UpArrow: k=Key::Up; break;
    case kVK_RightArrow: k=Key::Right; break;
    case kVK_DownArrow: k=Key::Down; break;
    case kVK_LeftArrow: k=Key::Left; break;
    case kVK_Return: case kVK_ANSI_KeypadEnter: k=Key::Start; break;
    case kVK_Tab: k=Key::Select; break;
    case kVK_Space: k=Key::Cross; break;
    case kVK_Escape: k=Key::Circle; break;
    case kVK_ANSI_R: k=Key::Square; break;
    case kVK_ANSI_F: k=Key::Triangle; break;
    case kVK_ANSI_Q: k=Key::L1; break;
    case kVK_ANSI_E: k=Key::R1; break;
    case kVK_ANSI_Z: k=Key::L2; break;
    case kVK_ANSI_C: k=Key::R2; break;
    case kVK_ANSI_V: k=Key::R3; break;
    case kVK_ANSI_W: k=Key::WalkUp; break;
    case kVK_ANSI_A: k=Key::WalkLeft; break;
    case kVK_ANSI_S: k=Key::WalkDown; break;
    case kVK_ANSI_D: k=Key::WalkRight; break;
    case kVK_ANSI_I: k=Key::LookUp; break;
    case kVK_ANSI_J: k=Key::LookLeft; break;
    case kVK_ANSI_K: k=Key::LookDown; break;
    case kVK_ANSI_L: k=Key::LookRight; break;
    default: return false;
    }
    if (!down || !e.isARepeat) macpad::key(k,down);
    return true;
}
