// Small module runner, not a disc loader. Modules are native code.
#include "boot.h"
#include "hle.h"
#include "pad_input.h"
void spawn_guard_init();
#ifdef KZ_MOLTENVK
#ifdef KZ_UPSTREAM_GPU
#include "gpu/vk.h"
#include "gpu/pipeline.h"
#include "port_settings.h"
#else
#include "moltenvk.h"
#endif
#include "window.h"
#include "launcher.h"
#include "game_builder.h"
#endif
#include <chrono>
#include <cstdlib>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace {
std::atomic<uintptr_t> guest_base;
static_assert(decltype(guest_base)::is_always_lock_free);

// Only async-signal-safe operations here. A fault outside the reservation
// retries with the default disposition so the OS can report a host crash.
void fault(int, siginfo_t* info, void*) {
    const auto offset = reinterpret_cast<uintptr_t>(info->si_addr) - guest_base.load();
    if (offset >= (1ull << 32)) return;
    char line[] = "guest memory fault at 0x00000000\n";
    for (unsigned i = 0; i < 8; ++i)
        line[sizeof line - 3 - i] = "0123456789ABCDEF"[(offset >> (i * 4)) & 15];
    write(STDERR_FILENO, line, sizeof line - 1);
    _exit(3);
}

bool number(std::string_view s, u64& value) {
    const bool hex = s.starts_with("0x") || s.starts_with("0X");
    if (hex) s.remove_prefix(2);
    const auto end = s.data() + s.size();
    auto result = std::from_chars(s.data(), end, value, hex ? 16 : 10);
    return result.ec == std::errc{} && result.ptr == end;
}
}

int main(int argc, char** argv) {
#ifdef KZ_UPSTREAM_GPU
    if (argc >= 4 && argc <= 5 && std::string_view(argv[1]) == "--prepare-shaders") {
        std::filesystem::create_directories(argv[2]);
        const u32 threads = argc == 5 ? (u32)std::max(0, std::atoi(argv[4])) : 0;
        const int total = rsx::prepare_pipelines(argv[2], argv[3], threads, [](u32 done, u32 total) {
            static u32 last = ~0u;
            if (done != last && (done == total || done - last >= 100 || last == ~0u)) {
                last = done;
                std::fprintf(stderr, "prepare-shaders: %u / %u\n", done, total);
                std::fflush(stderr);
            }
        });
        std::fprintf(stderr, "prepare-shaders: finished %d pipelines\n", total);
        return 0;
    }
    if (argc >= 4 && argc <= 5 && std::string_view(argv[1]) == "--build-game") {
        // CLI entry point for testing/automating the first-run builder:
        //   K2XMac --build-game <disc_dir> <out_dir> [update_dir]
        MacBuildSpec spec;
        spec.disc_dir = argv[2];
        spec.output_root = argv[3];
        if (argc == 5 && argv[4][0]) {
            spec.update_dir = argv[4];
            spec.eboot_path = (std::filesystem::path(spec.update_dir) / "USRDIR/EBOOT.elf").string();
            spec.app_ver = "01.29";
        } else {
            spec.eboot_path = (std::filesystem::path(spec.disc_dir) / "PS3_GAME/USRDIR/EBOOT.elf").string();
        }
        spec.title_id = "BCUS98116";
        MacBuildState st;
        std::atomic<bool> finished{ false };
        std::thread mon([&] {
            int last_s = -1;
            uint32_t last_d = ~0u;
            while (!finished.load()) {
                int s = st.stage.load();
                uint32_t d = st.done_count.load(), t = st.total_count.load();
                if (s != last_s || (t > 0 && d != last_d && (d == t || d - last_d >= 50 || last_d == ~0u))) {
                    last_s = s; last_d = d;
                    if (t > 0) std::fprintf(stderr, "build-game [stage %d]: %s (%u / %u)\n", s, st.get_detail().c_str(), d, t);
                    else std::fprintf(stderr, "build-game [stage %d]: %s\n", s, st.get_detail().c_str());
                    std::fflush(stderr);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
        });
        const bool ok = mac_build_run(spec, st);
        finished.store(true);
        mon.join();
        if (!ok) {
            std::fprintf(stderr, "build-game failed: %s\n", st.get_error().c_str());
            return 1;
        }
        std::fprintf(stderr, "build-game: complete in %s\n", spec.output_root.c_str());
        return 0;
    }
#endif
    bool check = argc > 1 && std::string_view(argv[1]) == "--check";
    bool boot = check || (argc > 1 && std::string_view(argv[1]) == "--boot");
    std::string eboot_arg, module_arg;
    u64 entry = 0, argument = 0;
#ifdef KZ_MOLTENVK
    if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "--launcher")) {
        MacLauncherChoice choice = run_mac_launcher();
        if (!choice.launch) return 0;
        setenv("KZ_WINDOW", "1", 1);
        setenv("KZ_HEIGHT", std::to_string(choice.height).c_str(), 1);
        setenv("KZ_FPS", std::to_string(choice.fps).c_str(), 1);
        setenv("KZ_VSYNC", choice.vsync ? "1" : "0", 1);
        setenv("KZ_COUNTER", choice.perf_monitor ? "2" : "0", 1);
        setenv("KZ_DISC", choice.disc_dir.c_str(), 1);
        if (!choice.user_dir.empty()) setenv("KZ_USER", choice.user_dir.c_str(), 1);
        if (!choice.gpu_cache_dir.empty()) setenv("KZ_GPU_CACHE", choice.gpu_cache_dir.c_str(), 1);
        if (!choice.programs_path.empty()) setenv("KZ_PROGRAMS", choice.programs_path.c_str(), 1);
        macpad::set_remap(choice.pad_remap);
        boot = true;
        eboot_arg = choice.eboot_path;
        module_arg = choice.module_path;
    } else
#endif
    if (boot ? argc != 4 : (argc < 3 || argc > 4 || !number(argv[2], entry) ||
        (argc == 4 && !number(argv[3], argument)))) {
        std::fprintf(stderr, "usage: kz_headless [--launcher]\n"
                             "       kz_headless <trusted-module.dylib> <entry-pc> [r3]\n"
                             "       kz_headless --check|--boot <image.elf> <trusted-module.dylib>\n");
#ifdef KZ_MOLTENVK
        std::fprintf(stderr, "KZ_WINDOW=1: --boot opens a Metal window until guest exit; closing it stops the process immediately.\n"
                             "KZ_CAPTURE_DIR: save up to eight guest framebuffer PNGs, with or without a window.\n");
#endif
        return 2;
    } else {
        if (boot) { eboot_arg = argv[2]; module_arg = argv[3]; }
        else { module_arg = argv[1]; }
        if (const char* env_remap = std::getenv("KZ_PAD_REMAP"); env_remap && *env_remap) {
            macpad::PadRemap remap;
            if (macpad::pad_remap_parse(env_remap, remap)) macpad::set_remap(remap);
            else std::fprintf(stderr, "warning: ignoring invalid KZ_PAD_REMAP='%s'\n", env_remap);
        }
    }
    mem_init();
    guest_base.store(reinterpret_cast<uintptr_t>(g_mem));
    struct sigaction action{};
    action.sa_sigaction = fault;
    action.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGBUS, &action, nullptr) || sigaction(SIGSEGV, &action, nullptr)) {
        std::perror("sigaction");
        return 2;
    }
    BootImage image;
    if (boot) {
        if (auto error = load_image(eboot_arg.c_str(), image)) {
            std::fprintf(stderr, "%s\n", error);
            return 2;
        }
        entry = image.entry;
    }
    const auto module = std::filesystem::absolute(module_arg).wstring();
    if (const auto* error = kz_game_attach(module.c_str())) {
        std::fprintf(stderr, "module load failed: %s\n", error);
        return 2;
    }
    if (entry < kz_text_begin || entry >= kz_text_end || (entry & 3) || !kz_func_table[(entry - kz_text_begin) / 4]) {
        std::fprintf(stderr, "invalid entry: 0x%08llX\n", entry);
        return 2;
    }
    if (boot) {
        const auto missing = report_imports();
        if (check) return missing ? 1 : 0;
        fs_init(eboot_arg.c_str(), std::getenv("KZ_USER"));
#ifdef KZ_UPSTREAM_GPU
        if (std::getenv("KZ_USER")) port_settings_load();
#endif
        spawn_guard_init();
    } else {
        image.opd = mem_alloc(8, 0x10000);
        if (!image.opd) return 2;
        st32(g_mem + image.opd, u32(entry));
        st32(g_mem + image.opd + 4, 0);
    }
    auto* main_thread = thread_new(image.opd, argument, 1001, 0x100000, "main", true);
    if (boot) boot_args(*main_thread, image);
    auto run = [main_thread] {
        thread_start(main_thread);
        if (thread_join(main_thread) != OK) kz_fatal(nullptr, "cannot join main thread");
    };
#ifdef KZ_MOLTENVK
    const char* window = std::getenv("KZ_WINDOW");
    if (boot && window && std::string_view(window) == "1") {
        run_metal_window([run](void* layer) {
#ifdef KZ_UPSTREAM_GPU
            rsx::vk_set_metal_layer(layer, set_metal_window_title);
#else
            mvk_set_layer(layer); // before the guest can start the FIFO; keep guest readback enabled
#endif
            kz_log("Metal window: closes on guest exit; manual close stops the process immediately");
            run();
        }, true);
    } else
#endif
    {
        run();
    }
    std::printf("entry=0x%08X exit=%llu\n", u32(entry), main_thread->exit_code);
    if (!boot) mem_free(image.opd);
    return 0;
}
