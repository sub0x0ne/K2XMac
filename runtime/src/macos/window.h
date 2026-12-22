#pragma once
#include <functional>

// Call once on the main thread. Work runs off-main with a live CAMetalLayer;
// returning closes the window and stops AppKit. The preview polls for close.
// A boot has no cooperative cancellation: manually closing ends the process.
void run_metal_window(std::function<void(void*)> work, bool boot);
bool window_closing();
bool window_paused();
void resize_metal_window(unsigned width, unsigned height);
void set_metal_window_title(const char* title);
