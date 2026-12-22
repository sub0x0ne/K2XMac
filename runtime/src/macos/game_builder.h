#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <sys/types.h>

enum class MacBuildStage : int {
    idle = 0,
    checking,
    ppu,
    spu,
    compile,
    link,
    extract_shaders,
    precompile_shaders,
    done,
    failed,
    cancelled,
};

struct MacBuildSpec {
    std::string disc_dir;      // Disc root containing PS3_GAME/
    std::string update_dir;    // Optional update folder containing USRDIR/
    std::string eboot_path;    // Decrypted EBOOT.elf to recompile
    std::string title_id;      // e.g. BCUS98116
    std::string app_ver;       // e.g. 01.29 (empty for base disc)
    std::string output_root;   // ~/Library/Application Support/K2XMac/<title_id>
    bool force_rebuild = false;
};

struct MacBuildState {
    std::atomic<int> stage{ static_cast<int>(MacBuildStage::idle) };
    std::atomic<uint32_t> done_count{ 0 };
    std::atomic<uint32_t> total_count{ 0 };
    std::atomic<bool> cancel_requested{ false };
    std::atomic<bool> missing_clt{ false };
    std::mutex lock;
    std::string detail;
    std::string error;
    std::mutex pid_lock;
    std::set<pid_t> active_pids;

    void set_detail(const std::string& s) {
        std::lock_guard g(lock);
        detail = s;
    }
    std::string get_detail() {
        std::lock_guard g(lock);
        return detail;
    }
    void set_error(const std::string& s) {
        std::lock_guard g(lock);
        error = s;
    }
    std::string get_error() {
        std::lock_guard g(lock);
        return error;
    }
    void request_cancel();
};

// Returns true if libkz_module.dylib, programs.bin, or driver_cache.bin needs to be built.
bool mac_build_needed(const MacBuildSpec& spec);

// Runs the first-run build pipeline synchronously (call from a background thread).
// Returns true when all artifacts are ready in spec.output_root.
bool mac_build_run(const MacBuildSpec& spec, MacBuildState& state);
