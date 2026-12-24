#pragma once
#include "../pad.h"
#include <cstdint>
#include <string>
#include <string_view>

// Window-owned input. No NSApplication or controller polling in headless runs.
namespace macpad {
enum class Key { Select, L3, R3, Start, Up, Right, Down, Left,
                 L2, R2, L1, R1, Triangle, Circle, Cross, Square,
                 WalkLeft, WalkRight, WalkUp, WalkDown,
                 LookLeft, LookRight, LookUp, LookDown, Count };

constexpr int kPadButtonCount = 16;
constexpr uint8_t kPadButtonUnbound = 0xFF;

enum class PadPreset {
    Original,        // 1:1 PS3 DualShock 3 layout
    ModernTriggers,  // Swaps L2 <-> L1 and R2 <-> R1 (pair with Alternate 2 in-game)
    ModernStandard1, // L2->R3 (Aim), R2->R1 (Fire), L1->L2 (Cover), R1->R2 (Grenade), R3->L1 (Melee)
    Custom
};

struct PadRemap {
    // map[physical_button_0_to_15] = target PS3 button (0..15) or kPadButtonUnbound.
    uint8_t map[kPadButtonCount] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    bool operator==(const PadRemap& o) const;
    bool operator!=(const PadRemap& o) const { return !(*this == o); }
};

PadRemap pad_remap_preset(PadPreset preset);
PadPreset pad_remap_detect_preset(const PadRemap& remap);
const char* pad_button_token(int idx);
int pad_button_from_token(std::string_view token);
std::string pad_remap_format(const PadRemap& remap);
bool pad_remap_parse(std::string_view spec, PadRemap& out);
PadState pad_remap_apply(const PadState& raw, const PadRemap& remap);

using RumbleSink = void(*)(uint8_t small_motor, uint8_t large_motor);
void window(bool open);
void focus(bool active);
void key(Key key, bool down);
void controller(const PadState& state);
void disconnect();
void rumble_sink(RumbleSink fn);
void set_remap(const PadRemap& remap);
PadRemap get_remap();
}
