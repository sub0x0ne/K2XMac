// First-run native module compiler and Metal shader cache builder for K2XMac.app.
#include "game_builder.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mach-o/dyld.h>
#include <mutex>
#include <set>
#include <spawn.h>
#include <sstream>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;
namespace fs = std::filesystem;

namespace {

constexpr int kBuildStampVersion = 2;
constexpr int kShaderStampVersion = 3;

fs::path self_executable_path() {
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
    std::error_code ec;
    fs::path p = fs::weakly_canonical(fs::path(buf.c_str()), ec);
    return ec ? fs::path(buf.c_str()) : p;
}

struct SdkPaths {
    fs::path self_exe;
    fs::path ppurecomp;
    fs::path include_dir;
    fs::path simde_dir;
    fs::path game_module_cpp;
    fs::path hooks_mac;
    fs::path pipelines_k2x;
    fs::path spurecomp_py;
    fs::path prepare_py;
    bool valid = false;
};

SdkPaths locate_sdk() {
    SdkPaths s;
    s.self_exe = self_executable_path();
    const fs::path exe_dir = s.self_exe.parent_path();
    s.ppurecomp = exe_dir / "ppurecomp";
    std::error_code ec;

    // 1. Bundled inside K2XMac.app/Contents/Resources/sdk
    const fs::path bundle_sdk = exe_dir.parent_path() / "Resources/sdk";
    if (fs::exists(bundle_sdk / "game_module.cpp", ec)) {
        s.include_dir = bundle_sdk / "include";
        s.simde_dir = bundle_sdk / "simde";
        s.game_module_cpp = bundle_sdk / "game_module.cpp";
        s.hooks_mac = bundle_sdk / "tools/ppurecomp/hooks_mac.txt";
        s.pipelines_k2x = bundle_sdk / "pipelines.k2x";
        s.spurecomp_py = bundle_sdk / "tools/spurecomp/spurecomp.py";
        s.prepare_py = bundle_sdk / "tools/shaders/prepare.py";
        s.valid = fs::exists(s.ppurecomp, ec) && fs::exists(s.include_dir / "kz/base.h", ec) &&
                  fs::exists(s.simde_dir / "simde", ec) && fs::exists(s.spurecomp_py, ec) &&
                  fs::exists(s.prepare_py, ec) && fs::exists(s.pipelines_k2x, ec);
        return s;
    }

    // 2. Development checkout (build/gpu-arm64/kz_headless -> repo root)
    const fs::path repo = exe_dir.parent_path().parent_path();
    if (fs::exists(repo / "runtime/game/game_module.cpp", ec)) {
        s.include_dir = repo / "runtime/include";
        s.simde_dir = repo / "build/simde";
        if (!fs::exists(s.simde_dir / "simde", ec)) {
            s.simde_dir = exe_dir / "_deps/simde-src";
        }
        s.game_module_cpp = repo / "runtime/game/game_module.cpp";
        s.hooks_mac = repo / "tools/ppurecomp/hooks_mac.txt";
        s.pipelines_k2x = repo / "runtime/game/shaders/pipelines.k2x";
        s.spurecomp_py = repo / "tools/spurecomp/spurecomp.py";
        s.prepare_py = repo / "tools/shaders/prepare.py";
        s.valid = fs::exists(s.ppurecomp, ec) && fs::exists(s.include_dir / "kz/base.h", ec) &&
                  fs::exists(s.simde_dir / "simde", ec) && fs::exists(s.spurecomp_py, ec) &&
                  fs::exists(s.prepare_py, ec) && fs::exists(s.pipelines_k2x, ec);
        return s;
    }
    return s;
}

std::string expected_stamp(const MacBuildSpec& spec) {
    std::error_code ec;
    const auto sz = fs::file_size(spec.eboot_path, ec);
    if (ec) return {};
    const auto mt = std::chrono::duration_cast<std::chrono::seconds>(
        fs::last_write_time(spec.eboot_path, ec).time_since_epoch()).count();
    const bool hooked = (spec.app_ver == "01.29");
    std::ostringstream oss;
    oss << "v=" << kBuildStampVersion
        << ";size=" << sz
        << ";mtime=" << static_cast<long long>(mt)
        << ";hooks=" << (hooked ? 1 : 0) << "\n";
    return oss.str();
}

bool module_is_ready(const MacBuildSpec& spec) {
    if (spec.force_rebuild) return false;
    std::error_code ec;
    const fs::path root(spec.output_root);
    if (!fs::exists(root / "libkz_module.dylib", ec)) return false;
    const std::string want = expected_stamp(spec);
    if (want.empty()) return false;
    std::ifstream f(root / "build_stamp.txt");
    if (!f) return false;
    std::ostringstream got;
    got << f.rdbuf();
    return got.str() == want;
}

bool programs_are_ready(const MacBuildSpec& spec) {
    if (spec.force_rebuild) return false;
    std::error_code ec;
    const fs::path root(spec.output_root);
    return fs::exists(root / "shaders/programs.bin", ec) &&
           fs::file_size(root / "shaders/programs.bin", ec) > 0 &&
           fs::exists(root / "gpu-cache/pipelines.bin", ec) &&
           fs::file_size(root / "gpu-cache/pipelines.bin", ec) > 0;
}

std::string expected_shader_stamp(const MacBuildSpec& spec) {
    std::error_code ec;
    const auto sz = fs::file_size(fs::path(spec.output_root) / "gpu-cache/pipelines.bin", ec);
    if (ec || sz == 0) return {};
    std::ostringstream oss;
    oss << "v=" << kShaderStampVersion << ";pipelines=" << sz << "\n";
    return oss.str();
}

bool driver_cache_is_ready(const MacBuildSpec& spec) {
    if (spec.force_rebuild) return false;
    std::error_code ec;
    const fs::path root(spec.output_root);
    const fs::path cache = root / "gpu-cache/driver_cache.bin";
    if (!fs::exists(cache, ec) || fs::file_size(cache, ec) <= 1024) return false;
    const std::string want = expected_shader_stamp(spec);
    if (want.empty()) return false;
    std::ifstream f(root / "shader_stamp.txt");
    if (!f) return false;
    std::ostringstream got;
    got << f.rdbuf();
    return got.str() == want;
}

struct ChildTracker {
    MacBuildState& state;
    explicit ChildTracker(MacBuildState& s) : state(s) {}
    void add(pid_t p) { std::lock_guard g(state.pid_lock); state.active_pids.insert(p); }
    void remove(pid_t p) { std::lock_guard g(state.pid_lock); state.active_pids.erase(p); }
    void kill_all() {
        std::lock_guard g(state.pid_lock);
        for (pid_t p : state.active_pids) ::kill(p, SIGTERM);
    }
};

struct ProcResult {
    int exit_code = -1;
    std::string tail;
};

ProcResult run_process(const std::vector<std::string>& args,
                       ChildTracker& tracker,
                       MacBuildState& state,
                       const std::function<void(const std::string&)>& on_line = nullptr) {
    ProcResult res;
    if (args.empty() || state.cancel_requested.load()) return res;

    int pipefd[2];
    if (::pipe(pipefd) != 0) {
        res.tail = std::string("pipe() failed: ") + std::strerror(errno);
        return res;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipefd[1]);

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = -1;
    const int sp = ::posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(pipefd[1]);

    if (sp != 0) {
        ::close(pipefd[0]);
        res.tail = std::string("failed to launch ") + args[0] + ": " + std::strerror(sp);
        return res;
    }

    tracker.add(pid);
    std::deque<std::string> last_lines;
    std::string partial;
    char buf[4096];
    for (;;) {
        if (state.cancel_requested.load()) {
            ::kill(pid, SIGTERM);
        }
        const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
            partial.append(buf, static_cast<size_t>(n));
            size_t pos;
            while ((pos = partial.find('\n')) != std::string::npos) {
                std::string line = partial.substr(0, pos);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                partial.erase(0, pos + 1);
                if (on_line) on_line(line);
                if (!line.empty()) {
                    last_lines.push_back(std::move(line));
                    if (last_lines.size() > 16) last_lines.pop_front();
                }
            }
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    ::close(pipefd[0]);
    if (!partial.empty()) {
        if (on_line) on_line(partial);
        last_lines.push_back(std::move(partial));
        if (last_lines.size() > 16) last_lines.pop_front();
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    tracker.remove(pid);

    if (WIFEXITED(status)) res.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) res.exit_code = 128 + WTERMSIG(status);

    std::ostringstream oss;
    for (const auto& l : last_lines) oss << l << "\n";
    res.tail = oss.str();
    return res;
}

std::string find_tool(const char* name, const std::vector<std::string>& extra_paths) {
    std::error_code ec;
    for (const auto& p : extra_paths) {
        if (fs::exists(p, ec)) return p;
    }
    return name;
}

bool check_clt(const std::string& clangxx, const std::string& py3, ChildTracker& tracker, MacBuildState& state) {
    // Check xcode-select -p first so /usr/bin/clang++ doesn't trigger an interactive macOS CLT popup silently.
    auto xs = run_process({ "/usr/bin/xcode-select", "-p" }, tracker, state);
    if (xs.exit_code != 0) return false;
    auto cc = run_process({ clangxx, "--version" }, tracker, state);
    if (cc.exit_code != 0) return false;
    auto py = run_process({ py3, "--version" }, tracker, state);
    return py.exit_code == 0;
}

} // namespace

void MacBuildState::request_cancel() {
    cancel_requested.store(true);
    std::lock_guard g(pid_lock);
    for (pid_t p : active_pids) ::kill(p, SIGTERM);
}

bool mac_build_needed(const MacBuildSpec& spec) {
    return !module_is_ready(spec) || !programs_are_ready(spec) || !driver_cache_is_ready(spec);
}

bool mac_build_run(const MacBuildSpec& spec, MacBuildState& state) {
    ChildTracker tracker(state);
    auto fail = [&](const std::string& msg) -> bool {
        tracker.kill_all();
        if (state.cancel_requested.load()) {
            state.stage.store(static_cast<int>(MacBuildStage::cancelled));
        } else {
            state.set_error(msg);
            state.stage.store(static_cast<int>(MacBuildStage::failed));
        }
        return false;
    };

    state.stage.store(static_cast<int>(MacBuildStage::checking));
    state.done_count.store(0);
    state.total_count.store(0);
    state.set_detail("Checking toolchain and build SDK…");

    const SdkPaths sdk = locate_sdk();
    if (!sdk.valid) {
        return fail("K2XMac SDK resources are missing from this app bundle.\n\n"
                    "Re-package K2XMac.app with tools/macos/package_app.sh or run from a full source checkout.");
    }

    const fs::path out_root(spec.output_root);
    std::error_code ec;
    fs::create_directories(out_root / "shaders", ec);
    fs::create_directories(out_root / "gpu-cache", ec);
    fs::create_directories(out_root / "user", ec);
    if (ec) {
        return fail("Cannot create Application Support directory:\n" + out_root.string() + "\n" + ec.message());
    }

    const std::string clangxx = find_tool("clang++", { "/usr/bin/clang++" });
    const std::string py3 = find_tool("python3", { "/usr/bin/python3", "/opt/homebrew/bin/python3", "/usr/local/bin/python3" });

    const bool need_module = !module_is_ready(spec);
    const bool need_programs = !programs_are_ready(spec);
    const bool need_precompile = spec.force_rebuild || need_programs || !driver_cache_is_ready(spec);

    if ((need_module || need_programs) && !check_clt(clangxx, py3, tracker, state)) {
        state.missing_clt.store(true);
        return fail("Apple Command Line Tools (clang++ and python3) are required for the one-time first-run build.\n\n"
                    "Install them by running:\n  xcode-select --install\n\nThen relaunch K2XMac.");
    }

    // ---- Step 1: Build libkz_module.dylib ----
    if (need_module) {
        const fs::path tmp = out_root / ".build_tmp";
        const fs::path ppu_dir = tmp / "ppu";
        const fs::path spu_dir = tmp / "spu";
        const fs::path obj_dir = tmp / "obj";
        fs::remove_all(tmp, ec);
        fs::create_directories(ppu_dir, ec);
        fs::create_directories(spu_dir, ec);
        fs::create_directories(obj_dir, ec);

        // 1a. PPU recompilation
        state.stage.store(static_cast<int>(MacBuildStage::ppu));
        state.done_count.store(0);
        state.total_count.store(0);
        state.set_detail("Recompiling PowerPC (PPU) code from EBOOT.elf…");
        std::vector<std::string> ppu_cmd = {
            sdk.ppurecomp.string(),
            spec.eboot_path,
            ppu_dir.string()
        };
        if (spec.app_ver == "01.29" && fs::exists(sdk.hooks_mac, ec)) {
            ppu_cmd.push_back(sdk.hooks_mac.string());
        }
        auto ppu_res = run_process(ppu_cmd, tracker, state);
        if (state.cancel_requested.load()) { fs::remove_all(tmp, ec); return fail(""); }
        if (ppu_res.exit_code != 0) {
            fs::remove_all(tmp, ec);
            return fail("PPU recompilation failed:\n" + ppu_res.tail);
        }

        // 1b. SPU recompilation
        state.stage.store(static_cast<int>(MacBuildStage::spu));
        state.set_detail("Recompiling SPU programs from EBOOT.elf…");
        auto spu_res = run_process({
            py3,
            sdk.spurecomp_py.string(),
            spec.eboot_path,
            spu_dir.string()
        }, tracker, state);
        if (state.cancel_requested.load()) { fs::remove_all(tmp, ec); return fail(""); }
        if (spu_res.exit_code != 0) {
            fs::remove_all(tmp, ec);
            return fail("SPU recompilation failed:\n" + spu_res.tail);
        }

        // 1c. Parallel clang++ compilation
        std::vector<fs::path> sources;
        sources.push_back(sdk.game_module_cpp);
        for (const auto& entry : fs::directory_iterator(ppu_dir, ec)) {
            if (entry.is_regular_file() && entry.path().extension() == ".cpp") {
                sources.push_back(entry.path());
            }
        }
        for (const auto& entry : fs::directory_iterator(spu_dir, ec)) {
            if (entry.is_regular_file() && entry.path().extension() == ".cpp") {
                sources.push_back(entry.path());
            }
        }
        std::sort(sources.begin() + 1, sources.end());
        if (sources.size() < 2) {
            fs::remove_all(tmp, ec);
            return fail("No generated C++ files found after recompilation.");
        }

        state.stage.store(static_cast<int>(MacBuildStage::compile));
        state.done_count.store(0);
        state.total_count.store(static_cast<uint32_t>(sources.size()));
        state.set_detail("Compiling native ARM64 game module…");

        std::vector<fs::path> objects(sources.size());
        std::atomic<size_t> next_idx{ 0 };
        std::atomic<bool> had_error{ false };
        std::mutex err_lock;
        std::string first_error;

        const unsigned jobs = std::max(1u, std::thread::hardware_concurrency());
        std::vector<std::thread> workers;
        workers.reserve(jobs);
        for (unsigned w = 0; w < jobs; ++w) {
            workers.emplace_back([&] {
                for (;;) {
                    if (had_error.load() || state.cancel_requested.load()) return;
                    const size_t i = next_idx.fetch_add(1);
                    if (i >= sources.size()) return;
                    const fs::path obj = obj_dir / ("obj_" + std::to_string(i) + ".o");
                    objects[i] = obj;
                    auto r = run_process({
                        clangxx,
                        "-std=c++20",
                        "-O3",
                        "-DNDEBUG",
                        "-arch", "arm64",
                        "-fms-extensions",
                        "-frounding-math",
                        "-ffp-contract=off",
                        "-fno-strict-aliasing",
                        "-fvisibility=hidden",
                        "-Wno-pass-failed",
                        "-DKZ_GAME_DLL",
                        "-I" + sdk.include_dir.string(),
                        "-isystem", sdk.simde_dir.string(),
                        "-c", sources[i].string(),
                        "-o", obj.string()
                    }, tracker, state);
                    if (r.exit_code != 0) {
                        if (!had_error.exchange(true)) {
                            std::lock_guard g(err_lock);
                            first_error = "Failed compiling " + sources[i].filename().string() + ":\n" + r.tail;
                            tracker.kill_all();
                        }
                        return;
                    }
                    state.done_count.fetch_add(1);
                }
            });
        }
        for (auto& t : workers) t.join();
        if (state.cancel_requested.load()) { fs::remove_all(tmp, ec); return fail(""); }
        if (had_error.load()) { fs::remove_all(tmp, ec); return fail(first_error); }

        // 1d. Link libkz_module.dylib
        state.stage.store(static_cast<int>(MacBuildStage::link));
        state.done_count.store(0);
        state.total_count.store(0);
        state.set_detail("Linking libkz_module.dylib…");

        const fs::path rsp = tmp / "objs.rsp";
        {
            std::ofstream rf(rsp, std::ios::trunc);
            for (const auto& o : objects) rf << "\"" << o.string() << "\"\n";
        }
        const fs::path dylib_tmp = out_root / "libkz_module.dylib.tmp";
        const fs::path dylib_dst = out_root / "libkz_module.dylib";
        auto link_res = run_process({
            clangxx,
            "-dynamiclib",
            "-arch", "arm64",
            "-Wl,-undefined,dynamic_lookup",
            "-o", dylib_tmp.string(),
            "@" + rsp.string()
        }, tracker, state);
        if (state.cancel_requested.load()) { fs::remove(dylib_tmp, ec); fs::remove_all(tmp, ec); return fail(""); }
        if (link_res.exit_code != 0) {
            fs::remove(dylib_tmp, ec);
            fs::remove_all(tmp, ec);
            return fail("Linking libkz_module.dylib failed:\n" + link_res.tail);
        }
        fs::rename(dylib_tmp, dylib_dst, ec);
        if (ec) {
            fs::remove_all(tmp, ec);
            return fail("Cannot move libkz_module.dylib into place: " + ec.message());
        }
        {
            std::ofstream sf(out_root / "build_stamp.txt", std::ios::trunc);
            sf << expected_stamp(spec);
        }
        fs::remove_all(tmp, ec);
    }

    // ---- Step 2: Extract shader programs & campaign pipeline list ----
    if (need_programs) {
        const fs::path psarc = fs::path(spec.disc_dir) / "PS3_GAME/USRDIR/data_ps3.psarc";
        if (!fs::exists(psarc, ec)) {
            return fail("Could not find game archive:\n" + psarc.string());
        }
        state.stage.store(static_cast<int>(MacBuildStage::extract_shaders));
        state.done_count.store(0);
        state.total_count.store(0);
        state.set_detail("Extracting shader programs from game disc…");

        std::vector<std::string> prep_cmd = {
            py3,
            sdk.prepare_py.string(),
            psarc.string(),
            spec.eboot_path,
            sdk.pipelines_k2x.string(),
            (out_root / "shaders/programs.bin").string(),
            (out_root / "gpu-cache").string()
        };
        if (!spec.update_dir.empty()) {
            const fs::path patches = fs::path(spec.update_dir) / "USRDIR/patch_data_ps3";
            if (fs::exists(patches, ec)) {
                prep_cmd.push_back("--patches");
                prep_cmd.push_back(patches.string());
            }
        }
        auto prep_res = run_process(prep_cmd, tracker, state, [&](const std::string& line) {
            unsigned d = 0, t = 0;
            if (std::sscanf(line.c_str(), "reading %u of %u", &d, &t) == 2 && t > 0) {
                state.total_count.store(t);
                state.done_count.store(std::min(d, t));
            }
        });
        if (state.cancel_requested.load()) return fail("");
        if (prep_res.exit_code != 0) {
            return fail("Shader extraction failed:\n" + prep_res.tail);
        }
    }

    // ---- Step 3: Precompile Metal pipeline cache ----
    if (need_precompile) {
        state.stage.store(static_cast<int>(MacBuildStage::precompile_shaders));
        state.done_count.store(0);
        state.total_count.store(0);
        state.set_detail("Precompiling Metal shader pipelines (eliminates in-game stutter)…");

        if (spec.force_rebuild) {
            fs::remove(out_root / "gpu-cache/driver_cache.bin", ec);
        }
        auto pre_res = run_process({
            sdk.self_exe.string(),
            "--prepare-shaders",
            (out_root / "gpu-cache").string(),
            (out_root / "shaders/programs.bin").string()
        }, tracker, state, [&](const std::string& line) {
            unsigned d = 0, t = 0;
            if (std::sscanf(line.c_str(), "prepare-shaders: %u / %u", &d, &t) == 2 && t > 0) {
                state.total_count.store(t);
                state.done_count.store(std::min(d, t));
            }
        });
        if (state.cancel_requested.load()) return fail("");
        if (pre_res.exit_code != 0) {
            return fail("Metal shader precompilation failed:\n" + pre_res.tail);
        }
        {
            std::ofstream sf(out_root / "shader_stamp.txt", std::ios::trunc);
            sf << expected_shader_stamp(spec);
        }
    }

    state.stage.store(static_cast<int>(MacBuildStage::done));
    return true;
}
