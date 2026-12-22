#pragma once
#include "pad_input.h"
@class GCExtendedGamepad;
@class NSEvent;

// Called only by AppKit's main thread, only for the guest window.
void mac_input_start();
void mac_input_focus(bool active);
void mac_input_stop();
bool mac_input_key(NSEvent* event);

// Main-thread adapter shared by the game window and the native profile tests.
PadState mac_gamepad_state(GCExtendedGamepad* pad);
