// No OS-wide input or accessibility privileges. Events go to this test window only.
#import <Cocoa/Cocoa.h>
#import <GameController/GameController.h>
#include "macos/gamepad.h"
#include <cstdio>
#include <cstdlib>
#include <thread>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"native input:%d: %s\n",__LINE__,#x); std::_Exit(1); } } while(0)
void check_input(unsigned,unsigned,int=128,int=128);
static void key(NSWindow* w,unsigned short code,bool down,NSEventModifierFlags flags=0) {
    NSEvent* event=[NSEvent keyEventWithType:down ? NSEventTypeKeyDown : NSEventTypeKeyUp
        location:NSZeroPoint modifierFlags:flags timestamp:NSProcessInfo.processInfo.systemUptime
        windowNumber:w.windowNumber context:nil characters:@" " charactersIgnoringModifiers:@" "
        isARepeat:NO keyCode:code];
    [w sendEvent:event];
}
void check_native(bool hardware) {
    if (hardware) std::this_thread::sleep_for(std::chrono::seconds(2));
    dispatch_sync(dispatch_get_main_queue(), ^{
        NSWindow* w=nil;
        for (NSWindow* candidate in NSApp.windows) if ([candidate.title hasPrefix:@"K2XMac"]) w=candidate;
        CHECK(w);
        if (hardware) {
            bool found=false;
            for (GCController* device in GCController.controllers) {
                auto* pad=device.extendedGamepad;
                if (!pad) continue;
                auto p=mac_gamepad_state(pad);
                std::fprintf(stderr,"hardware: %s %s, DualSense=%d, sticks %d,%d %d,%d triggers %d,%d\n",
                    device.productCategory.UTF8String,device.vendorName.UTF8String,
                    [pad isKindOfClass:GCDualSenseGamepad.class],p.lx,p.ly,p.rx,p.ry,p.l2,p.r2);
                found=true;
            }
            CHECK(found);
            return;
        }
        // Drive focus through this window's delegate. Do not activate the
        // application or send keystrokes to the system or another process.
        auto* event=[NSNotification notificationWithName:NSWindowDidBecomeKeyNotification object:w];
        [w.delegate windowDidBecomeKey:event];
        macpad::disconnect();
        key(w,49,true); check_input(0,0x40); key(w,49,false); check_input(0,0);
        key(w,36,true); key(w,125,true); check_input(0x48,0);
        key(w,36,false); key(w,125,false); check_input(0,0);
        key(w,13,true); key(w,2,true); key(w,53,true); check_input(0,0x20,255,0);
        [w.delegate windowDidResignKey:[NSNotification notificationWithName:NSWindowDidResignKeyNotification object:w]];
        check_input(0,0);
        [w.delegate windowDidBecomeKey:event];
        key(w,13,true,NSEventModifierFlagCommand); check_input(0,0);
        auto* gamepad=[GCController controllerWithExtendedGamepad];
        GCExtendedGamepad* g=gamepad.extendedGamepad;
        CHECK(g);
        [g.buttonA setValue:1]; [g.buttonY setValue:1]; [g.dpad setValueForXAxis:-1 yAxis:1];
        [g.leftThumbstick setValueForXAxis:1 yAxis:-1]; [g.rightThumbstick setValueForXAxis:0.05f yAxis:1];
        [g.leftShoulder setValue:1]; [g.rightTrigger setValue:.75f]; [g.buttonMenu setValue:1];
        auto state=mac_gamepad_state(g);
        CHECK(state.d1==0x98 && state.d2==0x56 && state.lx==255 && state.ly==255);
        CHECK(state.rx==128 && state.ry==0 && state.r2==191);
        macpad::controller(state); check_input(0x98,0x56,255,255);
        macpad::disconnect(); check_input(0,0);
        std::fprintf(stderr,"AppKit events, modifier handling, focus reset and GameController snapshot verified\n");
    });
}
