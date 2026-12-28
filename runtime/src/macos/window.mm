// Shared Cocoa shell for the MoltenVK runner and synthetic scene preview.
#include "window.h"
#include "gamepad.h"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#include <atomic>
#include <cstdlib>
#include <string>
#ifdef KZ_UPSTREAM_GPU
#include "../display_sync.h"
namespace rsx { void vk_metal_layer_resized(); }
static void notify_layer_changed() { rsx::vk_metal_layer_resized(); }
static void notify_window_screen(NSWindow* win) {
    NSScreen* screen = win.screen ?: NSScreen.mainScreen;
    NSNumber* num = screen.deviceDescription[@"NSScreenNumber"];
    display_window(reinterpret_cast<void*>(static_cast<uintptr_t>(num ? num.unsignedIntValue : 0u)));
}
#else
void mvk_layer_changed();
static void notify_layer_changed() { mvk_layer_changed(); }
static void notify_window_screen(NSWindow*) {}
#endif
static std::atomic<bool> closing{}, paused{};
bool window_closing() { return closing.load(); }
bool window_paused() { return paused.load(); }

// Only receive events addressed to the guest window. No global monitors.
@interface GuestWindow : NSWindow
@end
@implementation GuestWindow
- (void)sendEvent:(NSEvent*)event {
    if (!mac_input_key(event)) [super sendEvent:event];
}
@end

@interface SceneWindow : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(strong) NSWindow* window;
@property(nonatomic,copy) void (^render)(void*);
@property BOOL boot;
@property BOOL opened;
@property BOOL inFullscreen;
@property BOOL cursorHidden;
- (void)openWindow;
- (void)updateCursorVisibility;
@end
@implementation SceneWindow
- (void)applicationDidFinishLaunching:(NSNotification*)note {
    [self openWindow];
}
- (void)openWindow {
    if (self.opened) return;
    self.opened = YES;
    NSRect bounds = NSMakeRect(0,0,960,540);
    if (self.boot) mac_input_start();
    Class windowClass=self.boot ? GuestWindow.class : NSWindow.class;
    self.window = [[windowClass alloc] initWithContentRect:bounds
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    self.window.contentAspectRatio = NSMakeSize(16,9);
    self.window.contentMinSize = NSMakeSize(384,216);
    self.window.title = self.boot ? @"K2XMac · MoltenVK" : @"Afterglow — K2XMac · MoltenVK";
    self.window.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
    self.window.releasedWhenClosed = NO;
    self.window.delegate = self;
    NSView* view = self.window.contentView;
    CAMetalLayer* layer = [CAMetalLayer layer];
    layer.device = MTLCreateSystemDefaultDevice();
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    const char* vsync_env = std::getenv("KZ_VSYNC");
    if (vsync_env) layer.displaySyncEnabled = (*vsync_env != '0');
    layer.contentsScale = self.window.backingScaleFactor;
    view.layer = layer;
    view.wantsLayer = YES;
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    notify_window_screen(self.window);
    [NSApp activateIgnoringOtherApps:YES];
    if (self.boot && self.window.isKeyWindow) mac_input_focus(true);
    layer.drawableSize = [view convertRectToBacking:view.bounds].size;
    // Leave AppKit's main thread free while the FIFO negotiates a drawable.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{
        @autoreleasepool { self.render((__bridge void*)layer); }
        dispatch_async(dispatch_get_main_queue(),^{ [self.window close]; });
    });
}
- (void)updateCursorVisibility {
    const BOOL wantHidden = self.boot && self.inFullscreen && self.window.isKeyWindow && NSApp.isActive;
    if (wantHidden == self.cursorHidden) return;
    self.cursorHidden = wantHidden;
    if (wantHidden) [NSCursor hide];
    else [NSCursor unhide];
}
- (void)applicationDidBecomeActive:(NSNotification*)note { [self updateCursorVisibility]; }
- (void)applicationDidResignActive:(NSNotification*)note { [self updateCursorVisibility]; }
- (void)windowDidBecomeKey:(NSNotification*)note {
    if (self.boot) mac_input_focus(true);
    [self updateCursorVisibility];
}
- (void)windowDidResignKey:(NSNotification*)note {
    if (self.boot) mac_input_focus(false);
    [self updateCursorVisibility];
}
- (void)windowWillEnterFullScreen:(NSNotification*)note {
    self.inFullscreen = YES;
    [self updateCursorVisibility];
}
- (void)windowDidEnterFullScreen:(NSNotification*)note {
    self.inFullscreen = YES;
    notify_window_screen(self.window);
    [self updateCursorVisibility];
}
- (void)windowWillExitFullScreen:(NSNotification*)note {
    self.inFullscreen = NO;
    [self updateCursorVisibility];
}
- (void)windowDidExitFullScreen:(NSNotification*)note {
    self.inFullscreen = NO;
    notify_window_screen(self.window);
    [self updateCursorVisibility];
}
- (void)windowDidResize:(NSNotification*)note {
    NSView* view=self.window.contentView;
    CAMetalLayer* layer=(CAMetalLayer*)view.layer;
    if (![layer isKindOfClass:CAMetalLayer.class]) return;
    CGSize size=[view convertRectToBacking:view.bounds].size;
    if (size.width<1 || size.height<1) return;
    layer.contentsScale=self.window.backingScaleFactor;
    layer.drawableSize=size;
    notify_layer_changed();
}
- (void)windowDidChangeBackingProperties:(NSNotification*)note { notify_window_screen(self.window); [self windowDidResize:note]; }
- (void)windowDidChangeScreen:(NSNotification*)note { notify_window_screen(self.window); }
- (void)windowDidMiniaturize:(NSNotification*)note { paused.store(true); [self updateCursorVisibility]; }
- (void)windowDidDeminiaturize:(NSNotification*)note { paused.store(false); [self updateCursorVisibility]; }
- (BOOL)windowShouldClose:(NSWindow*)window {
    // A guest can block indefinitely without flipping. Don't join it on the
    // UI thread or tear down the layer underneath an active FIFO. Automatic
    // completion uses -close, which bypasses this user-close callback.
    if (self.cursorHidden) { self.cursorHidden = NO; [NSCursor unhide]; }
    if (self.boot) { mac_input_stop(); std::_Exit(0); }
    // Preview: let its loop finish the in-flight drawable before releasing the layer.
    closing.store(true);
    return NO;
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    [self.window performClose:nil];
    return NSTerminateCancel;
}
- (void)windowWillClose:(NSNotification*)note {
    if (self.cursorHidden) { self.cursorHidden = NO; [NSCursor unhide]; }
    if (self.boot) mac_input_stop();
    [NSApp stop:nil];
    // A timer-driven close can happen inside nextEventMatchingMask:. Wake
    // that wait so -run observes stop even with no keyboard/mouse input.
    [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
        location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
        context:nil subtype:0 data1:0 data2:0] atStart:YES];
}
@end

void resize_metal_window(unsigned width, unsigned height) {
    dispatch_sync(dispatch_get_main_queue(),^{
        SceneWindow* delegate=(SceneWindow*)NSApp.delegate;
        [delegate.window setContentSize:NSMakeSize(width,height)];
    });
}
void set_metal_window_title(const char* title) {
    if (!title) return;
    std::string copy(title);
    dispatch_async(dispatch_get_main_queue(), ^{
        SceneWindow* delegate = (SceneWindow*)NSApp.delegate;
        if (delegate.window) delegate.window.title = [NSString stringWithUTF8String:copy.c_str()];
    });
}

void run_metal_window(std::function<void(void*)> work, bool boot) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        __attribute__((objc_precise_lifetime)) SceneWindow* delegate = [SceneWindow new];
        delegate.render = ^(void* layer) { work(layer); };
        delegate.boot = boot;
        NSApp.delegate = delegate;
        // If NSApp already finished launching (e.g. after the modal launcher dialog),
        // applicationDidFinishLaunching: will not fire again; schedule openWindow directly.
        dispatch_async(dispatch_get_main_queue(), ^{ [delegate openWindow]; });
        [NSApp run];
        NSApp.delegate = nil;
    }
}