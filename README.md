# K2XMac

**K2XMac** is a native **macOS Apple Silicon (`arm64`)** port of [K2XPC](https://github.com/dodoflump/K2XPC), running **Killzone 2** natively on Apple Silicon Macs from your own copy of the game.

It is not a PS3 emulator: Killzone 2's original PowerPC (PPU) and SPU code is statically recompiled ahead of time into native `arm64` machine code (`libkz_module.dylib`), running on a native macOS runtime with Metal graphics (via Vulkan 1.1 / MoltenVK), CoreAudio, VideoToolbox, and Apple GameController support.

> **Legal Notice:** K2XMac contains no copyrighted game code, data, shaders, textures, video, or audio. You must supply your own legal copy of Killzone 2 (decrypted `EBOOT.elf`, disc data, and update files). K2XMac does not decrypt anything.

**[Download K2XMac 1.2 (`K2XMac.app`)](../../releases/latest)** · **[Technical Port Notes (`docs/MACOS.md`)](docs/MACOS.md)** · **[Upstream K2XPC](https://github.com/dodoflump/K2XPC)**

---

## Screenshots

Running natively on Apple Silicon at 1440p / locked 60 fps with GPU compute post-processing and the in-game performance monitor enabled:

![Killzone 2 running on macOS Apple Silicon — Corinth River at 60 fps](docs/images/gameplay-1.jpg)

| | |
|---|---|
| ![Killzone 2 running on macOS Apple Silicon — interior volumetric lighting at 60 fps](docs/images/gameplay-2.jpg) | ![Killzone 2 running on macOS Apple Silicon — in-engine character cutscene at 60 fps](docs/images/gameplay-3.jpg) |

---

## Highlights of the macOS Build

- **Native ARM64 Static Recompilation:** PPU and SPU workloads compile to native Apple Silicon code (`Clang` + `SIMDe` + ARM64 FP/SPU shims), with `PPU_ORIG` hook exports (`tools/ppurecomp/hooks_mac.txt`) enabling runtime hooks cleanly across `dlopen`.
- **Full Upstream Vulkan 1.1 Renderer on Metal (MoltenVK):**
  - 16 KiB Apple Silicon host-page write/read watch (`mprotect` + `SIGBUS`/`SIGSEGV` ARM64 `ESR` WnR handling, plus `watch_peek` keeping the pause menu's blurred backdrop on the GPU at full frame rate)
  - ARM64 NEON byte-swap and texture/index conversion paths
  - CoreGraphics + CoreText rendering for the in-game FPS / frame-time performance monitor and overlays
  - Portable `VK_KHR_portability_subset` support (automatic triangle-fan/polygon expansion, `D32_SFLOAT_S8_UINT` depth/stencil translation, and fixed-index integer LOD polygon-stipple shaders)
- **GPU Compute Post-Processing, 60/120 fps Fixes & Reflex-Style Input Pacing:** Motion blur, depth of field, bloom, lens reflections, vignette, and film grain run on the GPU via Metal compute shaders (`post.comp`) instead of SPU readbacks, alongside 60+ fps animation skeleton, muzzle-flash lifetime, surround-mix, RSX report-wait hooks, and just-in-time frame start pacing (`input_soon`, cutting 60 fps input latency).
- **Zero-Stutter Precompiled Metal Shader Cache & Fast Boot:** Extracts all 3,629 shader programs from your copy of the game, precompiles all ~4,500 campaign pipelines (`--prepare-shaders`) into `driver_cache.bin`, and applies an in-memory PSARC overlay (`fast_boot`) trimming the 18 s intro skip lock to 0.5 s and the 5 s save notice to 2 s (`KZ_SLOW_START=1` restores original timings).
- **Smooth 30 fps Cinematics:** VideoToolbox H.264 decoding with bitstream-level POC (`pic_order_cnt`) B-frame reordering (handling Killzone 2's invalid AVI timestamps) and automatic 30 fps (`29.97 Hz`) locking during pre-rendered FMV playback before returning seamlessly to your gameplay frame cap.
- **Native CoreAudio, GameController, Sixaxis Gyro & CoreHaptics Rumble:** Lock-free SPSC ring buffer feeding CoreAudio `AudioUnit` (`kAudioUnitSubType_DefaultOutput`) at 48 kHz with 0 underruns, plus Apple GameController support for DualSense, DualShock 4, Xbox, 8BitDo, and other standard gamepads — including hardware Sixaxis motion/gyro (`GCMotion`, with an `L1+R1 + Left Stick` tilt fallback for non-gyro controllers) and dual-motor `CoreHaptics` controller rumble (`cellPadSetActDirect`).
- **Self-Contained `K2XMac.app` Bundle with Automatic First-Run Setup:** Bundles `K2XMac`, `ppurecomp`, `@executable_path/../Frameworks/libMoltenVK.dylib`, `AppIcon.icns`, and the open-source headers/generators needed to automatically compile `libkz_module.dylib` and precompile the Metal shader cache into `~/Library/Application Support/K2XMac/<title_id>/` on first run — no git clone, CMake, or terminal commands required.

---

## Native macOS Launcher

Launching **`K2XMac.app`** (or running `kz_headless` with no arguments / `--launcher`) opens a native Cocoa configuration dialog before starting the game:

<p align="center">
  <img src="docs/images/launcher.jpg" alt="Killzone 2 — K2XMac native macOS launcher" width="520" />
</p>

### Video Options
| Option | Values | Notes |
|---|---|---|
| **Render Resolution** | `720p (1280×720)`, `1080p (1920×1080)`, `1440p (2560×1440)`, `4K (3840×2160)` | Sets internal 16:9 render resolution (`KZ_HEIGHT`) |
| **Frame Cap** | `30 fps`, `60 fps`, `120 fps`, `Unlocked` | Sets gameplay frame cap (`KZ_FPS`). Pre-rendered cinematics remain locked to `30 fps` (`29.97 Hz`) automatically. |
| **Enable V-Sync** | Toggle (`On` / `Off`) | Selects Vulkan `FIFO` + `CAMetalLayer.displaySyncEnabled` when enabled, or `IMMEDIATE` / `MAILBOX` when disabled (`KZ_VSYNC`) |
| **Display Performance Monitor** | Toggle (`On` / `Off`) | Toggles the in-game detailed FPS, frame-time, and GPU-time overlay (`KZ_COUNTER=2` / `0`) |

### Game
| Option | Description |
|---|---|
| **Game Disc Folder** | Folder browser (`Browse…`) for your Killzone 2 disc root (`PS3_GAME/`). Displays live `PARAM.SFO` title/version detection and normalizes subfolder selections automatically. |
| **Update Folder (Optional)** | Folder browser (`Browse…` / `Clear`) for your decrypted update folder (`USRDIR/EBOOT.elf`). Displays live `APP_VER` detection; leave empty to boot the base disc `EBOOT.elf`. |
| **Build & Launch / Rebuild Cache…** | On first run (or when `EBOOT.elf` changes), automatically recompiles `libkz_module.dylib`, extracts shaders, and precompiles all ~4,500 Metal pipelines into `~/Library/Application Support/K2XMac/<title_id>/` with a live progress window and Cancel support. Subsequent launches start immediately. Settings persist to `~/Library/Application Support/K2XMac/launcher.conf`. |

---

## Testing & Performance

### Retail Gameplay Benchmarks (Apple M5 Pro, macOS `arm64`, `BCUS98116` v1.29)

Tested live in-game with a DualSense controller, CoreAudio enabled, 1080p GPU compute post-processing active, and the precompiled 4,507-pipeline Metal shader cache:

| Mode | Resolution | Measured FPS | Avg / Median Frame Time | 99th Percentile | GPU Time | Shader Stalls | Audio Underruns |
|---|---|---|---:|---:|---:|---:|---:|
| **Pre-rendered FMV** (`GameIntro`) | 1080p (auto 30 fps lock) | **30.0 fps** | 33.37 / 33.47 ms | 34.1 ms | ~2.9 ms | 0 (`0 us`) | 0 |
| **Gameplay (60 fps cap, V-Sync On)** | 1920×1080 | **59.9–60.0 fps** | 16.68 / 16.68 ms | 17.3–17.7 ms | 9.6–10.1 ms | 0 (`0 us`) | 0 |
| **Gameplay (120 fps cap, V-Sync On)** | 1920×1080 | **93–112 fps** | 8.93–10.77 ms | 9.6–12.9 ms | 6.4–7.9 ms | 0 (`0 us`) | 0 |

Additional runtime telemetry observed across multi-minute sessions (9,000–15,000+ frames):
- **Draw call CPU cost:** `0.76–0.89 µs/draw` on the command-queue thread.
- **GPU post-processing:** Full 50-step `1920×1080` compute graph (`36 MB` mirror buffer), reducing gameplay guest surface readbacks from `20,371` (SPU path) down to **`1`**.
- **CoreAudio stability:** `0` underruns across all sessions, `1280/1280` frames steady, `±5–7 ppm` clock drift.

### Automated Verification Suites

| Suite | Result | What It Verifies |
|---|---|---|
| `rsx_tests --no-validate` (MoltenVK / M5 Pro) | **290 / 290 checks passed** (0 failures, 0 validation errors) | Clears, depth/stencil bytes, vertex formats, interpolation, primitive expansion, blending, textures, constants, MRT targets, MSAA, surfaces, shared memory, transfers |
| `gcm_host_tests` (MoltenVK / M5 Pro) | **Passed** | Real GCM memory mapping, FIFO clears, 4,096 pixels & row padding, ProMotion refresh detection |
| `decoders_host_tests` (VideoToolbox) | **Passed** | H.264 decode + POC B-frame display-order reordering (both explicit PTS and invalid `~0` AVI timestamps) + 48 kHz AC-3 decode |
| `audio_host_tests` (CoreAudio & silent sink) | **Passed** | 8-port SPU mixer, CoreAudio `DefaultOutput` 48 kHz stream, clock drift, latency reporting |
| `ctest` (`build/gpu-arm64`) | **20 / 20 passed** | PPU snippets, SPU semantics/shifts/DP, FP shims, fibers, runtime, SPURS, filesystem, storage, fonts, offline, pad, sysutil, module loader, ELF boot |
| `ctest` (`build/mac` CPU-only) | **21 / 21 passed** | Full non-MoltenVK regression check |
| `K2XMac.app` bundle verification | **Passed** | `otool -L` / `LC_RPATH` portability check, strict deep `codesign --verify`, `AppIcon.icns` validation, standalone `--boot` smoke test |

---

## Requirements

- **Mac:** Apple Silicon (`arm64`) running **macOS 14.0+**
- **Xcode Command Line Tools:** Required once on first run (`xcode-select --install`) for `clang++` and `python3` to compile your local `libkz_module.dylib` and extract shaders.
- **Your own copy of Killzone 2:**
  - Disc folder (`BCUS98116` USA or `BCES00081` Europe) containing `PS3_GAME/`
  - Update **1.29** (with decrypted `USRDIR/EBOOT.elf`) + Update **1.28** data (`added_data_ps3.psarc` and `patch_data_ps3`)
- **For building `K2XMac.app` from source:** CMake 3.25+, Ninja, MoltenVK + Vulkan/SPIR-V headers, and `glslc` (`brew install shaderc`).

## Quick Start (`K2XMac.app`)

1. Download **`K2XMac-1.2-arm64.zip`** from [Releases](../../releases/latest), unzip it, and move `K2XMac.app` to `/Applications` (or any folder).
2. If macOS Gatekeeper blocks the ad-hoc signed app on first open, allow it once via **System Settings → Privacy & Security → Security → Open Anyway**:

   <p>
     <img src="docs/images/gatekeeper-open-anyway.jpg" alt="macOS System Settings Privacy & Security — click Open Anyway for K2XMac" width="560" />
   </p>

   Or clear quarantine from Terminal:
   ```sh
   xattr -dr com.apple.quarantine /Applications/K2XMac.app
   ```
3. Open **`K2XMac.app`**, select your **Game Disc Folder** and **Update Folder**, choose your video options, and click **Build & Launch**.
4. On first run, K2XMac automatically compiles `libkz_module.dylib`, extracts `programs.bin`, and precompiles all Metal shaders into `~/Library/Application Support/K2XMac/<title_id>/` (~5 minutes once), then launches straight into Killzone 2. Every launch after that is instant.

---

## Building from Source & Packaging `K2XMac.app`

### 1. Configure & build the macOS GPU runtime
```sh
cmake -S . -B build/gpu-arm64 -G Ninja \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_BUILD_TYPE=Release \
  -DKZ_MOLTENVK=ON \
  -DKZ_UPSTREAM_GPU=ON
cmake --build build/gpu-arm64 --target ppurecomp kz_headless rsx_tests
```

### 2. Recompile your game module (`libkz_module.dylib`) with macOS hooks
```sh
# Generate hooked PPU and SPU sources from your decrypted v1.29 EBOOT.elf
build/gpu-arm64/ppurecomp "/path/to/Updates/USRDIR/EBOOT.elf" \
  build/bcus98116/generated/ppu tools/ppurecomp/hooks_mac.txt
python3 tools/spurecomp/spurecomp.py "/path/to/Updates/USRDIR/EBOOT.elf" \
  build/bcus98116/generated/spu

# Compile libkz_module.dylib
cmake -S . -B build/bcus98116/native -G Ninja \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DKZ_MODULE_SOURCES="$PWD/build/bcus98116/generated"
cmake --build build/bcus98116/native --target kz_module
```

### 3. Extract & precompile the Metal shader cache (recommended)
```sh
python3 tools/shaders/prepare.py \
  "/path/to/Disc/PS3_GAME/USRDIR/data_ps3.psarc" \
  "/path/to/Updates/USRDIR/EBOOT.elf" \
  runtime/game/shaders/pipelines.k2x \
  build/bcus98116/shaders/programs.bin \
  build/bcus98116/gpu-cache \
  --patches "/path/to/Updates/USRDIR/patch_data_ps3"

build/gpu-arm64/kz_headless --prepare-shaders \
  build/bcus98116/gpu-cache \
  build/bcus98116/shaders/programs.bin
```

### 4. Package `K2XMac.app` or run directly
```sh
# Launch directly via the native macOS launcher
build/gpu-arm64/kz_headless

# Or package a self-contained K2XMac.app and release zip
tools/macos/package_app.sh build/gpu-arm64 build/dist 1.2
open build/dist/K2XMac.app
```

For full technical details, CPU-only builds, and test targets, see [docs/MACOS.md](docs/MACOS.md).

---

*Killzone is a trademark of Sony Interactive Entertainment. K2XMac is a fan port of [K2XPC](https://github.com/dodoflump/K2XPC), not made or endorsed by Sony Interactive Entertainment or Guerrilla Games. It contains no part of the game.*
