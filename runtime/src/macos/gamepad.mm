// AppKit and Game Controller callbacks stay on the main thread; the game
// receives only the PS3-format snapshot, never a GCController object.
#import <Cocoa/Cocoa.h>
#import <GameController/GameController.h>
#import <CoreHaptics/CoreHaptics.h>
#import <Carbon/Carbon.h>
#include "gamepad.h"
#include <algorithm>
#include <atomic>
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

// Dual-motor CoreHaptics state driven on a dedicated serial queue so PPU
// cellPadSetActDirect calls never block on CoreHaptics IPC or AppKit.
struct HapticMotor {
    CHHapticEngine* engine = nil;
    id<CHHapticPatternPlayer> player = nil;
    bool started = false;
    bool playing = false;
    float lastIntensity = 0.f;
    float baseSharpness = 0.5f;
    float lastSharpnessDelta = 0.f;
};
HapticMotor largeMotor, smallMotor;
bool dualMotor = false;
std::atomic<uint64_t> hapticsGen{0};
std::atomic<uint16_t> desiredRumble{0};
std::atomic<bool> rumbleScheduled{false};

dispatch_queue_t hapticsQueue() {
    static dispatch_queue_t q = dispatch_queue_create("com.k2xmac.haptics", DISPATCH_QUEUE_SERIAL);
    return q;
}
void shutdownMotor(HapticMotor& m) {
    if (m.playing && m.player) [m.player stopAtTime:CHHapticTimeImmediate error:nil];
    m.player = nil;
    m.playing = false;
    m.lastIntensity = 0.f;
    m.lastSharpnessDelta = 0.f;
    if (m.engine) {
        [m.engine stopWithCompletionHandler:nil];
        m.engine = nil;
    }
    m.started = false;
}
bool ensureMotorPlayer(HapticMotor& m) {
    if (m.player) return true;
    if (!m.engine) return false;
    CHHapticEventParameter* pInt = [[CHHapticEventParameter alloc]
        initWithParameterID:CHHapticEventParameterIDHapticIntensity value:1.0f];
    CHHapticEventParameter* pSharp = [[CHHapticEventParameter alloc]
        initWithParameterID:CHHapticEventParameterIDHapticSharpness value:m.baseSharpness];
    CHHapticEvent* ev = [[CHHapticEvent alloc]
        initWithEventType:CHHapticEventTypeHapticContinuous
        parameters:@[pInt, pSharp]
        relativeTime:0.0
        duration:GCHapticDurationInfinite];
    NSError* err = nil;
    CHHapticPattern* pat = [[CHHapticPattern alloc] initWithEvents:@[ev] parameters:@[] error:&err];
    if (!pat) return false;
    m.player = [m.engine createPlayerWithPattern:pat error:&err];
    return m.player != nil;
}
bool configureMotor(HapticMotor& m, GCDeviceHaptics* haptics, GCHapticsLocality locality, float sharpness, uint64_t gen) {
    shutdownMotor(m);
    CHHapticEngine* eng = [haptics createEngineWithLocality:locality];
    if (!eng) return false;
    eng.playsHapticsOnly = YES;
    eng.autoShutdownEnabled = NO;
    HapticMotor* ptr = &m;
    eng.stoppedHandler = ^(CHHapticEngineStoppedReason) {
        dispatch_async(hapticsQueue(), ^{
            if (hapticsGen.load(std::memory_order_acquire) != gen) return;
            ptr->started = false;
            ptr->playing = false;
            ptr->lastIntensity = 0.f;
        });
    };
    eng.resetHandler = ^{
        dispatch_async(hapticsQueue(), ^{
            if (hapticsGen.load(std::memory_order_acquire) != gen) return;
            ptr->started = false;
            ptr->playing = false;
            ptr->player = nil;
            ptr->lastIntensity = 0.f;
        });
    };
    m.engine = eng;
    m.baseSharpness = sharpness;
    NSError* err = nil;
    if ([eng startAndReturnError:&err]) {
        m.started = true;
        ensureMotorPlayer(m);
    }
    return true;
}
void driveMotor(HapticMotor& m, float intensity, bool sendSharpness, float sharpnessDelta) {
    if (!m.engine) return;
    intensity = std::clamp(intensity, 0.f, 1.f);
    if (intensity <= 0.001f) {
        if (m.playing && m.player) [m.player stopAtTime:CHHapticTimeImmediate error:nil];
        m.playing = false;
        m.lastIntensity = 0.f;
        return;
    }
    NSError* err = nil;
    if (!m.started) {
        if (![m.engine startAndReturnError:&err]) return;
        m.started = true;
    }
    if (!ensureMotorPlayer(m)) return;
    CHHapticDynamicParameter* pInt = [[CHHapticDynamicParameter alloc]
        initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl
        value:intensity relativeTime:0.0];
    NSArray<CHHapticDynamicParameter*>* params = sendSharpness
        ? @[pInt, [[CHHapticDynamicParameter alloc]
            initWithParameterID:CHHapticDynamicParameterIDHapticSharpnessControl
            value:std::clamp(sharpnessDelta, -1.f, 1.f) relativeTime:0.0]]
        : @[pInt];
    if (!m.playing) {
        [m.player sendParameters:params atTime:CHHapticTimeImmediate error:nil];
        if (![m.player startAtTime:CHHapticTimeImmediate error:&err]) {
            m.started = false;
            m.player = nil;
            if (![m.engine startAndReturnError:&err]) return;
            m.started = true;
            if (!ensureMotorPlayer(m)) return;
            [m.player sendParameters:params atTime:CHHapticTimeImmediate error:nil];
            if (![m.player startAtTime:CHHapticTimeImmediate error:&err]) return;
        }
        [m.player sendParameters:params atTime:CHHapticTimeImmediate error:nil];
        m.playing = true;
        m.lastIntensity = intensity;
        m.lastSharpnessDelta = sharpnessDelta;
    } else if (std::abs(intensity - m.lastIntensity) > 0.004f ||
               (sendSharpness && std::abs(sharpnessDelta - m.lastSharpnessDelta) > 0.05f)) {
        if (![m.player sendParameters:params atTime:CHHapticTimeImmediate error:&err]) {
            m.playing = false;
        } else {
            m.lastIntensity = intensity;
            m.lastSharpnessDelta = sharpnessDelta;
        }
    }
}
void applyRumbleNow() {
    rumbleScheduled.store(false, std::memory_order_release);
    const uint16_t packed = desiredRumble.load(std::memory_order_acquire);
    const uint8_t small = uint8_t(packed & 0xff);
    const uint8_t large = uint8_t(packed >> 8);
    if (dualMotor) {
        driveMotor(largeMotor, large / 255.f, false, 0.f);
        driveMotor(smallMotor, small ? 1.f : 0.f, false, 0.f);
    } else {
        const float li = large / 255.f;
        const float si = small ? 0.75f : 0.f;
        const float combined = std::max(li, si);
        const float delta = (small && li < 0.5f) ? 0.40f : -0.25f;
        driveMotor(largeMotor, combined, true, delta);
    }
}
void mac_input_rumble(uint8_t small_motor, uint8_t large_motor) {
    const uint16_t packed = uint16_t(small_motor ? 1 : 0) | (uint16_t(large_motor) << 8);
    desiredRumble.store(packed, std::memory_order_release);
    if (!rumbleScheduled.exchange(true, std::memory_order_acq_rel)) {
        dispatch_async(hapticsQueue(), ^{ applyRumbleNow(); });
    }
}
void setupHaptics(GCDeviceHaptics* haptics) {
    const uint64_t gen = hapticsGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    desiredRumble.store(0, std::memory_order_release);
    dispatch_async(hapticsQueue(), ^{
        if (hapticsGen.load(std::memory_order_acquire) != gen) return;
        shutdownMotor(largeMotor);
        shutdownMotor(smallMotor);
        dualMotor = false;
        if (!haptics) return;
        NSSet<GCHapticsLocality>* locs = haptics.supportedLocalities;
        if ([locs containsObject:GCHapticsLocalityLeftHandle] &&
            [locs containsObject:GCHapticsLocalityRightHandle]) {
            const bool okL = configureMotor(largeMotor, haptics, GCHapticsLocalityLeftHandle, 0.15f, gen);
            const bool okR = configureMotor(smallMotor, haptics, GCHapticsLocalityRightHandle, 0.85f, gen);
            if (okL && okR) {
                dualMotor = true;
                return;
            }
            shutdownMotor(largeMotor);
            shutdownMotor(smallMotor);
        }
        configureMotor(largeMotor, haptics, GCHapticsLocalityDefault, 0.45f, gen);
    });
}
void teardownHaptics() {
    hapticsGen.fetch_add(1, std::memory_order_acq_rel);
    desiredRumble.store(0, std::memory_order_release);
    dispatch_sync(hapticsQueue(), ^{
        shutdownMotor(largeMotor);
        shutdownMotor(smallMotor);
        dualMotor = false;
    });
}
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
    teardownHaptics();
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
    setupHaptics(device.haptics);
    motionEnabled(focused);
    sample();
    const char* caps = (device.motion && device.haptics) ? " (motion + haptics available)"
                     : device.motion ? " (motion sensors available)"
                     : device.haptics ? " (haptics available)"
                     : "";
    std::fprintf(stderr,"controller: %s (%s) on port 0%s\n",device.vendorName.UTF8String ?: "gamepad",
                 device.productCategory.UTF8String ?: "extended", caps);
}
}

void mac_input_start() {
    macpad::window(true);
    macpad::rumble_sink(mac_input_rumble);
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
    macpad::rumble_sink(nullptr);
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
