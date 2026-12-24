#pragma once
#include "pad_input.h"
#include <string>

struct MacLauncherChoice {
    bool launch = false;
    int height = 1080;         // 720, 1080, 1440, 2160
    int fps = 60;              // 30, 60, 120, -1 (unlocked)
    bool vsync = true;
    bool perf_monitor = true;
    macpad::PadRemap pad_remap;
    std::string disc_dir;      // folder containing PS3_GAME/
    std::string update_dir;    // optional folder containing USRDIR/EBOOT.elf
    std::string eboot_path;    // resolved EBOOT.elf to boot
    std::string module_path;   // resolved libkz_module.dylib
    std::string user_dir;      // resolved KZ_USER directory
    std::string gpu_cache_dir; // resolved KZ_GPU_CACHE directory
    std::string programs_path; // resolved KZ_PROGRAMS file (optional)
};

// Opens a modal native macOS launcher window. Returns choice.launch == true
// when the user clicks Launch with valid paths, or false on Exit/close.
MacLauncherChoice run_mac_launcher();
