# K2XMac — Apple Silicon development build

This builds the PPU recompiler, `libkz_host.a`, the `kz_headless` runner and CPU/host tests, not the launcher or a playable app. The default build and test suite use no game files. The Windows build remains in the root CMake file.

With Apple Command Line Tools, Python 3.9+ and a native arm64 shell, run from the repo root:

```sh
python3 -m venv build/venv
source build/venv/bin/activate
python -m pip install 'cmake>=3.25' ninja
cmake -S . -B build/mac -G Ninja -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_BUILD_TYPE=Release
cmake --build build/mac
ctest --test-dir build/mac --output-on-failure
file build/mac/{ppurecomp,kz_headless,libruntime_fixture.dylib}
```

The first configure downloads pinned SIMDe headers. For offline builds set `-DFETCHCONTENT_SOURCE_DIR_SIMDE=/path/to/simde` to the directory containing `simde/`. Use `-DBUILD_TESTING=OFF` for `ppurecomp`, `kz_host` and `kz_headless` without test fixtures.

## Coverage

- `ppu.snippets` recompiles synthetic instructions and checks big-endian memory, vector addition, tail calls and exit PCs. `host.module` loads the same snippets in a Mach-O dylib using the upstream module handshake, then dispatches through its function table.
- `cpu.fp` checks FPCR rounding, flush mode, thread isolation and fused multiply-add. `spu.shifts_and_dp` exercises shifts, rotates and double precision. ARM FZ flushes inputs and outputs together, so SPU doubles flush inputs explicitly and preserve subnormal outputs. The shim is not a general MXCSR emulator; exception flags are not translated.
- `spu.model` and `spu.generated` run the upstream model check and synthetic vector, estimate and control-flow suites. `gen_tests.py --synthetic-only <out>` skips title-specific coverage and differential tests. The unknown-target diagnostics come from intentional negative branch tests.
- `host.memory_reservations` checks the shared heap, zero-on-reuse, alias views and conditional stores under contention. The macOS backend reserves a 4 GiB address range plus a guard, committing by host page size. Shared views use 64 KiB guest granularity.
- `host.fibers` exercises the existing cooperative scheduler on two threads. `switch.S` saves the Darwin arm64 callee-saved registers and FPCR/FPSR on guarded stacks. Not intended for arm64e or x86 hosts.

- `host.runtime` starts two pthread-backed guest contexts, checks ELF TLS and descriptor calls, exercises import and syscall dispatch, mutex timeout/wakeup, pause/resume and thread exit/join.
- `host.spu` checks guarded local storage, both DMA transfer paths, completion tags, mailbox delivery and reservation invalidation in both directions between PPU and SPU.
- `host.headless` runs individual generated functions in a native dylib, checks 64-bit results and exercises rejected entries, unsupported calls and an intentional invalid guest read in separate processes.

Run just the host stress checks with `ctest --test-dir build/mac -R 'host\.(runtime|spu|fibers|memory_reservations)' --repeat until-fail:50 --output-on-failure`.

## Headless ELF boot

The default test build generates an original big-endian PPC64 ELF, runs `ppurecomp` on its executable section and `spurecomp.py` on the image, then links the output into an ARM64 module. This example has one PPU function and no embedded SPU programs.

```sh
build/mac/kz_headless --check build/mac/boot_example/example.elf build/mac/libboot_example_module.dylib
build/mac/kz_headless --boot build/mac/boot_example/example.elf build/mac/libboot_example_module.dylib
```

Expected result: `entry=0x00010080 exit=85`. The generated function reads the ELF table of contents, TLS, argv and the zero-filled BSS. The runner uses the PPC64 descriptor in `e_entry`, not a raw PC. `--check` validates the ELF and the module's entry table, lists unresolved imports, and exits without starting the guest or creating user folders. Both commands load native code, so use **trusted modules only**.

- Preflight exits 0 for no missing imports, 1 for unresolved imports, 2 for invalid input or a load error. It does not verify that the module and image are byte-for-byte counterparts, that all system calls are supported, or that the disc data is present. Always pair the ELF with code generated from that same file.
- `--boot` reports missing imports but allows unused ones; calling an unresolved import or unsupported syscall is fatal. A guest return is reported separately from the runner exit status.
- `host.boot` covers malformed inputs and the missing-import report. `host.recompiled_boot` uses the full ELF code-generation path. `host.spurs` runs a synthetic task that yields and resumes on a two-worker taskset and then shuts down. It does not test a commercial workload. `host.filesystem` checks reads, writes, directory handling and mount restrictions in temporary folders.

### Building a separate generated module

Use a dedicated, clean directory containing the matching recompiler outputs (`ppu/ppu_*.cpp`, `ppu/ppu_funcs.h`, `spu/registry.cpp`, plus generated SPU sources). The following reproduces the standalone path using the example produced above:

```sh
cmake -S . -B build/boot-standalone -G Ninja -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DKZ_MODULE_SOURCES="$PWD/build/mac/boot_example"
cmake --build build/boot-standalone
build/boot-standalone/kz_headless --boot build/mac/boot_example/example.elf build/boot-standalone/libkz_module.dylib
```

### Optional read-only disc test

With tests enabled, configure `cmake -S . -B build/mac -DKZ_DISC_ROOT="/path/to/disc"`, build, and run `ctest --test-dir build/mac -V -R host.disc`. The path belongs in the local build cache, not in source control. This compares the guest archive size, sample reads and EOF via both guest mounts against native reads. It does not require an ELF or update packages. Clear it with `-DKZ_DISC_ROOT=`. This test option does not set the runtime environment.

### Mounts during `--boot`

`KZ_DISC` may point to a disc root containing `PS3_GAME/USRDIR`. It supplies read-only `/dev_bdvd` and `/app_home`. Without it, an ELF in `PS3_GAME/USRDIR` selects the enclosing disc automatically. Otherwise `/app_home` uses the ELF directory. For an update ELF in `USRDIR`, the runner reads `TITLE_ID` from its parent’s `PARAM.SFO` (falling back to the folder name), checks it against the disc when present and mounts `BCES00081` or `BCUS98116` read-only at `/dev_hdd0/game/<title-id>`. The parent may be named `Updates`. Set `KZ_UPDATE_ELF` and `KZ_UPDATE_TITLE_ID` in CMake alongside `KZ_DISC_ROOT` to enable `host.update`, a read-only check of the 1.29 metadata, content paths and 1.28 data.

Writable mounts are opt-in: set `KZ_USER` to a dedicated data directory to create `dev_hdd0` and `dev_hdd1` beneath it. Guest paths cannot use `..` or follow symlinks. The module is native code, not sandboxed by the guest filesystem.

## Direct function runner

Run a **trusted native module** using a function entry address, not a file offset or an ELF descriptor address. The optional argument becomes register r3. Numbers are decimal or `0x`-prefixed hex. The runner creates a zero-TOC descriptor, reserves guest memory, calls the function on a guest thread, joins it, and prints its result. Modules run with the user's privileges; this is not a sandbox.

```sh
# Generated synthetic module, built with tests enabled:
build/mac/kz_headless build/mac/libruntime_fixture.dylib 0x10000
# entry=0x00010000 exit=79800000   (guest timebase frequency)
build/mac/kz_headless build/mac/libruntime_fixture.dylib 0x10020 4294967298
# entry=0x00010020 exit=4294967298 (explicit thread exit)
```

For a normal return or thread exit, the host returns 0 and prints the guest value separately. Startup errors return 2. Fatal runtime errors and unmapped guest accesses return 3; faults are reported, not recovered. The signal handlers are installed by the runner, not the library.

## Native service coverage

The BCUS98116 1.29 preflight resolves 340 of 343 imports. Registration is not an assertion of complete PS3 behavior. The unresolved imports are `cellGcmSortRemapEaIoAddress`, `_cellGcmFunc15`, and `sys_prx_register_library`; the upstream services notes identify these as unused. `sceNpDrmIsAvailable` is answered as on an offline console with the player's own copy: a plain file is available, encrypted content (NPD) and missing files are not. Missing imports remain explicit errors if called.

- `host.storage` tests synthetic saves, interrupted writes, rollback, and trophy persistence in a temporary directory. Headless deletion requests are cancelled rather than confirmed on the user's behalf. Set `KZ_USER` to enable persistence.
- `host.font` uses CoreText and CoreGraphics to measure glyphs and export outlines. The host font is not a console font.
- `host.audio` mixes the guest audio bus through a silent, timed 48 kHz sink. It checks the PCM mix, port clocks and notifications, not hardware playback.
- `host.decoders` uses VideoToolbox for H.264 and the shared 48 kHz AC-3 decoder. It checks synthetic colour frames, PCM and callbacks, including shared descriptor allocation with GCM. Deeper video reorder queues than the tested two-frame buffer are unverified.
- `host.offline` checks local socket and HTTP object state with no external traffic. Sends fail with a network error. `host.sysutil` includes RTC and headless keyboard cancellation. Interactive dialogs and online services are not provided.

## MoltenVK renderer and native preview

The optional renderer is independent of title boot. It needs Apple Clang, Vulkan headers, SPIR-V headers, and an arm64 MoltenVK dynamic library. The project translates guest programs directly to SPIR-V; no GLSL compiler or offline Metal compiler is required. With Homebrew dependencies installed (`molten-vk`, `vulkan-headers`, `spirv-headers`):

```sh
cmake -S . -B build/mvk-arm64 -G Ninja -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_BUILD_TYPE=Release -DKZ_MOLTENVK=ON -DBUILD_TESTING=ON \
  -DKZ_VULKAN_INCLUDE="$(brew --prefix vulkan-headers)/include" \
  -DKZ_SPIRV_INCLUDE="$(brew --prefix spirv-headers)/include" \
  -DKZ_MOLTENVK_LIBRARY="$(brew --prefix molten-vk)/lib/libMoltenVK.dylib"
cmake --build build/mvk-arm64
ctest --test-dir build/mvk-arm64 --output-on-failure
```

The existing local `build/mvk-arm64` cache can be rebuilt with just the last two commands. Its dependency paths point to local artifacts in `build/mvk`, not system installs. The optional window test requires a logged-in macOS desktop; add `-DKZ_WINDOW_TEST=ON` to opt in. No disc, title module, or game shaders are needed.

```sh
# Afterglow: original 1280×720 landscape, generated through the guest FIFO.
build/mvk-arm64/kz_scene --window       # continuously present in a resizable window; close to quit
build/mvk-arm64/kz_scene --window-test  # resize and close after 72 frame submissions
build/mvk-arm64/kz_scene --bench        # timed headless FIFO replay, including readback
build/mvk-arm64/kz_scene --demo build/mvk-arm64/afterglow.png
build/mvk-arm64/kz_scene --transit build/mvk-arm64/transit.png
ctest --test-dir build/mvk-arm64 -V -R '^host\.(gcm|scene|texture|blocks|mips|cube|layers|landscape|transit|mrt|multipass|visibility|raster|winding|offset|remap|movie_texture|zeta|startup|replay|window|window_boot|window_capture)$'
```

### Run a locally built title with a window

Use a trusted, matching native module built from your own executable. With `KZ_DISC` set to your disc root and `KZ_MODULE` to the absolute path of that module, for a prepared US update:

```sh
mkdir -p build/bcus98116/window-user
KZ_WINDOW=1 KZ_RSX_STATS=1 KZ_USER="$PWD/build/bcus98116/window-user" \
  build/mvk-arm64/kz_headless --boot "$KZ_DISC/Updates/USRDIR/EBOOT.elf" "$KZ_MODULE"
```

Export `KZ_DISC` before launch. `KZ_WINDOW=1` applies to MoltenVK `--boot` only, not `--check`. The window closes when the guest exits. Closing it manually ends the process immediately, so avoid doing that during a save. A flip may follow a label that has already completed rendering. In that case the renderer presents the selected guest display buffer instead of waiting for another draw. `KZ_RSX_STATS=1` logs cumulative draws and presentations. `KZ_RSX_STATE=1` logs a bounded startup trace of register writes.

For local troubleshooting, set `KZ_CAPTURE_DIR` to a writable directory outside tracked sources. It saves up to eight uniquely named 1280×720 PNGs for this title, using guest display pixels rather than screenshots of the desktop. Capture works with or without a window. `KZ_CAPTURE_START` and `KZ_CAPTURE_STEP` are positive, one-based flip and interval settings, both defaulting to 1. For example, `KZ_CAPTURE_START=28 KZ_CAPTURE_STEP=6` skips the earliest black frames and samples through flip 70. Startup timing varies. Do not commit game captures or generated modules.

### Keyboard and controller input

`KZ_WINDOW=1` on the MoltenVK `--boot` runner exposes one PS3 controller on port 0. Click the game window so it has keyboard focus. The first extended gamepad recognized by Apple's Game Controller framework shares this port with the keyboard. It can connect after launch. When disconnected, the keyboard remains available. Switching to another app releases held input; the macOS Command shortcuts are not bound to game actions. No system-wide keyboard hook or Accessibility permission is required.

| PS3 input | Keyboard (physical US layout) | DualSense |
|---|---|---|
| D-pad | Arrow keys | D-pad |
| Cross / Circle | Space / Escape | Cross / Circle |
| Square / Triangle | R / F | Square / Triangle |
| Start / Select | Return or keypad Enter / Tab | Options / Create or touchpad click |
| Left stick | W A S D | Left stick |
| Right stick | I J K L | Right stick |
| L3 / R3 | Shift / V | Stick clicks |
| L1 / R1 | Q / E | Shoulder buttons |
| L2 / R2 | Z / C | Analog triggers |

Keyboard stick directions override only the corresponding axis. The controller uses a 12% centre dead zone. Motion is passed through only when the framework supplies motion samples. Motion control in gameplay is unverified. There is no controller vibration, adaptive trigger output or mouse aiming yet. This is keyboard-to-pad mapping, not a guest USB keyboard. The non-windowed runner still exposes no connected devices. The standalone graphics preview is not the game.

`host.pad` checks the guest packet and input lifecycle without hardware. `host.window_input` (with `KZ_WINDOW_TEST=ON`) uses only its own AppKit window and an Apple extended-gamepad snapshot. With a connected controller, `build/mvk-arm64/window_input_tests --hardware` additionally checks device discovery and prints stick and trigger readings. This does not test every physical button.

### What the tests exercise

- `host.gcm`: real GCM memory mapping, FIFO packets, attachment clears, and reference writes. The non-MoltenVK build still uses a CPU clear only. The MoltenVK configuration requires GPU completion counters, with no silent CPU fallback.
- `host.zeta` checks pitched Z24S8 reads and writes, separate depth and stencil clears, depth rejection across synchronization, and disabled depth aliasing a colour target. `host.startup` covers mapped vertex streams and fragment programs, viewport transforms, strips, fans and inline quad indices. `host.remap` checks colour routing, sRGB and texel coordinates.
- `host.window_boot` tests the opt-in runner and automatic close with a synthetic module. `host.window_capture` checks capture spacing, the eight-image limit, channel order and padded rows. `host.window` also checks presentation of a previously synchronized display buffer.
- `host.scene`: the standard RSX vertex/fragment translators (`gpu/shader_vp.cpp`, `gpu/shader_fp.cpp`) process synthetic guest programs. The vertex stage fetches big-endian attributes from a storage buffer using the guest index stream. Two overlapping rectangles exercise the LESS depth test: the farther one is submitted last. Every pixel and the row padding are checked.
- `host.texture`: the translated fragment program samples a padded A8R8G8B8 texture on unit zero. All four quadrants, including non-opaque alpha, are checked against the original texels.
- `host.movie_texture`: the intro uses `0x0001a52a` with remap `0xaa93`, not local video memory. The test samples decoder-style RGBA through four disjoint 1 MiB GCM mappings, verifies every pixel, changes the last texel, and checks padded ARGB across a page boundary.
- `host.blocks` and `host.mips`: BC1 colour selectors and transparency, BC2/3 alpha, rectangular Morton order, pitched and packed mip chains, LOD clamps and trilinear sampling. Equivalent decoded data is reused, while edits confined to a tail mip trigger a fresh upload.
- `host.layers`: a translated fragment program samples sparse RGBA and BC3 bindings at units 3 and 15, then all 16 units. It verifies per-unit updates and a mixed direct/overlapping read of a previous render pass.
- `host.cube`: switches between 2D and cube sampling with identical microcode. Checks orientation on all six faces, 128-byte face alignment, multiple mip levels and a texel update on the last face.
- `host.transit`: the original Transit scene uses indexed sphere geometry, diffuse and lighting cube maps sampled together, a star field and an alpha-blended ring with a pitched mip chain. `--transit` exports the resulting 1280×720 guest framebuffer, not a game capture.
- `host.winding` and `host.offset`: clockwise and counterclockwise geometry, culling modes, two-sided stencil, signed polygon depth bias and depth bounds.
- `host.landscape`: a sampled procedural sky/water texture and a second, vertex-coloured draw in one render pass. ImageIO writes the PNG **from the resulting guest memory**, not an independently rendered CPU scene.
- `host.raster`: four draws in one pass verify scissor clipping, a masked stencil write and subsequent comparison, vertex constants, alpha rejection, source-alpha blending, and channel masks.
- `host.mrt`: a fragment program exports four colours to separate attachments with independent pitches and masks. Checks all pixels, row padding, an odd width, then switches to two, three and one output. A second sequence samples attachments B, C, then B directly, checking descriptor reuse and visibility counts across passes.
- `host.multipass`: resolves a four-sample target with a half-covered column and samples that surface on a second pass. The second pass samples the resolved GPU image directly. The test changes sample count at the same address and checks that an overlapping subregion and a CPU update after a reference both use current guest bytes.
- `host.visibility`: type-1 ZPASS reports use precise Vulkan occlusion queries on MoltenVK. A clipped draw, a fully depth-rejected draw, counting disabled, cumulative counts and resets are checked in one pass. Counts are samples passing the tests, not necessarily unique pixels. Report timestamps are captured at the command; the count and timestamp are published at pass completion before the following reference. This does not provide mid-pass CPU polling or conditional rendering. The non-MoltenVK backend still uses its diagnostic stand-in.
- `host.window`: Cocoa owns a `CAMetalLayer`. Vulkan blits directly to a swapchain image. The first three frames check a blinking beacon via readback, then the remaining frames use display-only mode. AppKit resizes the layer during the run and the test checks that a new swapchain was created. The interactive window uses display-only mode from startup and is paced by Vulkan FIFO presentation. Neither path loads the PNG.

### Linked render passes

The renderer retains one prior pass at a full clear. If a single-level pitched 2D A8R8G8B8 texture on any fragment unit exactly matches a previous colour attachment in address, extent, format and pitch, both passes share one command buffer and submission. The shader samples the attachment or its single-sample resolve via an image barrier. There is no CPU readback and re-upload **between** the passes. The renderer still copies guest-visible results after the second draw and waits for the submission fence before returning them to the guest. A release, explicit synchronization or flip ends the pair. Incompatible overlapping reads materialize the prior surface first. This is not a general cache across frames or an arbitrary-length render graph.

### Measuring performance

`host.replay` reuses Afterglow's original guest command stream and geometry. After the initial draw and 12 warm-up frames (including a FIFO ring wrap), it measures 120 submissions from packet copy through the reference following each flip. It reports median and p95 wall time. Guest-visible ARGB readback is **included**; scene generation, PNG encoding, presentation and game logic are not. Compare like-for-like Release builds on an idle machine. This is not a game frame-rate estimate.

The replay fails if the measured interval allocates Vulkan device memory, uploads the unchanged texture again, builds pipelines, or skips any readback. It does not require zero CPU allocations. `host.texture` also changes a texel in-place to ensure a changed texture at the same address is uploaded.

The renderer reuses framebuffers, mapped buffers, descriptors and command buffers for compatible draws. Shader microcode and translation inputs select cached SPIR-V; immutable render state selects cached Vulkan pipelines. Submission fences protect storage reuse. Presentation semaphores belong to swapchain images. Offscreen and default guest operations retain synchronous readback. The preview explicitly opts out only for a presented single-colour target whose bytes it will not read. Resizing rebuilds the swapchain, not the guest render target.

### Current limits

The supported subset includes linear A8R8G8B8 colour, triangle lists, strips, fans and quads, float or unsigned-byte vertex attributes, mapped or local 16/32-bit indices, inline indices, and up to 16 fragment texture units. Single-target, single-sample passes can preserve guest colour and pitched Z24S8 across draws and releases. The M5 Pro uses D32S8 internally and converts guest depth and stencil separately. Multiple colour attachments and 4× MSAA still require full clears and pass-local depth. MSAA resolves to packed pixels, not the console's per-sample layout.

Supported local and GCM-mapped main-memory textures include A8R8G8B8 (pitched or power-of-two Morton order), BC1/2/3 blocks, 2D and cube views, sRGB, unnormalized 2D coordinates and RGBA channel remapping. Tiled targets, vertex texture fetch, volume and depth texture sampling, all sample modes and title-specific effects are not implemented. Unsupported methods stop with diagnostics.

## Retail verification and K2XMac 1.0 status

On Apple Silicon (`arm64`) with `-DKZ_MOLTENVK=ON -DKZ_UPSTREAM_GPU=ON`, K2XMac runs retail `BCUS98116` v1.29 in-game at locked 60 fps (and 90–112 fps at 1080p/120 Hz on M5 Pro) with:

- **Upstream Vulkan 1.1 renderer over MoltenVK:** 16 KiB ARM64 page watch (`mprotect` + `SIGBUS`/`SIGSEGV` ESR WnR), ARM64 NEON texture/index conversions, CoreGraphics/CoreText FPS counter & overlays, and 290/290 passing checks in `rsx_tests`.
- **GPU compute post-processing & 60 fps fixes:** `post.cpp` (`0x54CE18`), `game_fixes.cpp` (`0x7A84E0`, `0x4DCD38`, `0x9BC6C0`), and visibility report waits (`0x04FAA0`) wired through `tools/ppurecomp/hooks_mac.txt` and `PPU_ORIG` exports.
- **Precompiled Metal shader cache:** `tools/shaders/prepare.py` extracts `programs.bin` + campaign `pipelines.bin` from the player's disc/update, and `kz_headless --prepare-shaders` precompiles all 4,507 pipelines into `driver_cache.bin` (0 runtime stalls).
- **Smooth 30 fps FMVs & H.264 POC B-frame reordering:** VideoToolbox decodes with H.264 POC display-order reordering (handling invalid AVI timestamps) while locking pre-rendered FMVs to 29.97 fps before returning to the chosen gameplay frame cap.
- **CoreAudio & GameController:** Low-latency `AudioUnit` (`kAudioUnitSubType_DefaultOutput`) 48 kHz output (0 underruns) and native DualSense / Apple GameController support.
- **Native Cocoa launcher & `.app` bundle:** Running `K2XMac.app` (or `kz_headless` with no arguments / `--launcher`) opens a native macOS launcher for render resolution (`720p`/`1080p`/`1440p`/`4K`), frame cap (`30`/`60`/`120`/`Unlocked`), V-Sync, performance monitor, and disc/update folder selection.

### Packaging `K2XMac.app`

```sh
tools/macos/package_app.sh build/gpu-arm64 build/dist 1.0
```

This creates a self-contained, ad-hoc signed `build/dist/K2XMac.app` (bundling `K2XMac`, `ppurecomp`, `libMoltenVK.dylib`, `AppIcon.icns`, `hooks_mac.txt`, and `pipelines.k2x`) and `build/dist/K2XMac-1.0-arm64.zip`. Users supply their own copy of Killzone 2 and build their local `libkz_module.dylib` / shader cache.

The CPU-only build (`-DKZ_MOLTENVK=OFF`) and Windows build paths remain intact.