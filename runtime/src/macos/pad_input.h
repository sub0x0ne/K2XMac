#pragma once
#include "../pad.h"

// Window-owned input. No NSApplication or controller polling in headless runs.
namespace macpad {
enum class Key { Select, L3, R3, Start, Up, Right, Down, Left,
                 L2, R2, L1, R1, Triangle, Circle, Cross, Square,
                 WalkLeft, WalkRight, WalkUp, WalkDown,
                 LookLeft, LookRight, LookUp, LookDown, Count };
using RumbleSink = void(*)(uint8_t small_motor, uint8_t large_motor);
void window(bool open);
void focus(bool active);
void key(Key key, bool down);
void controller(const PadState& state);
void disconnect();
void rumble_sink(RumbleSink fn);
}
