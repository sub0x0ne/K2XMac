# K2XMac

**K2XMac** is a native **macOS Apple Silicon** port of [K2XPC](https://github.com/dodoflump/K2XPC), letting you play **Killzone 2** natively on Apple Silicon Macs using your own copy of the game.

Rather than emulating a PlayStation 3, K2XMac statically recompiles the game's original code into native Apple Silicon machine code on first launch, running directly on macOS with Metal graphics, native audio, hardware video decoding, and full controller support.

> **Legal Notice:** K2XMac contains no copyrighted game code, data, shaders, textures, video, or audio. You must provide your own legal copy of Killzone 2 (disc files and decrypted update files). K2XMac does not decrypt anything.

**[Download K2XMac 1.4.1 (`K2XMac.app`)](../../releases/latest)** · **[Developer & Port Notes](docs/MACOS.md)** · **[Upstream K2XPC](https://github.com/dodoflump/K2XPC)**

---

## Screenshots

Running natively on Apple Silicon at 1440p and a locked 60 fps:

![Killzone 2 running on macOS Apple Silicon — Corinth River at 60 fps](docs/images/gameplay-1.jpg)

| | |
|---|---|
| ![Killzone 2 running on macOS Apple Silicon — interior volumetric lighting at 60 fps](docs/images/gameplay-2.jpg) | ![Killzone 2 running on macOS Apple Silicon — in-engine character cutscene at 60 fps](docs/images/gameplay-3.jpg) |

---

## Features

- **Native Apple Silicon Performance:** Runs at up to 4K and 60 / 120 fps (or unlocked), with GPU-accelerated post-processing (motion blur, depth of field, bloom, lens reflections, film grain, and vignette) and full-speed pause menus.
- **Stutter-Free Gameplay:** Automatically precompiles the Metal shader cache on first launch to eliminate in-game shader stutter.
- **Smooth Cinematics & Fast Startup:** Pre-rendered cutscenes stay locked to their native 30 fps for smooth playback, then seamlessly return to your chosen gameplay frame rate. Intro skip and autosave timers are shortened so you reach the main menu in seconds.
- **Reduced Input Latency:** Just-in-time frame pacing samples controller input as close to each frame's presentation as possible for responsive aiming.
- **Full Controller Support & Custom Remapping:** Works with DualSense, DualShock 4, Xbox, 8BitDo, and other macOS-supported gamepads — including **Modern FPS button presets**, **full 16-button custom remapping**, **Sixaxis motion/gyro controls** (with an `L1 + R1 + Left Stick` fallback for controllers without a gyro), and **dual-motor haptic feedback / rumble**.
- **Native macOS Audio:** Clean 48 kHz audio output with zero underruns or crackling.
- **One-Click Setup:** Self-contained `K2XMac.app` bundle with a native macOS launcher that automatically builds your game files and shader cache into `~/Library/Application Support/K2XMac/` on first run — no terminal commands required.

---

## Launcher

Opening **`K2XMac.app`** presents a native macOS launcher where you can configure graphics settings and select your game folders before playing:

<p align="center">
  <img src="docs/images/launcher.jpg" alt="Killzone 2 — K2XMac native macOS launcher" width="520" />
</p>

### Video Options
| Option | Choices | Description |
|---|---|---|
| **Render Resolution** | `720p`, `1080p`, `1440p`, `4K` | Sets the internal 16:9 rendering resolution |
| **Frame Cap** | `30 fps`, `60 fps`, `120 fps`, `Unlocked` | Sets the gameplay frame rate cap (pre-rendered cinematics automatically stay at 30 fps) |
| **Enable V-Sync** | `On` / `Off` | Synchronizes frames to your display refresh rate to prevent tearing |
| **Display Performance Monitor** | `On` / `Off` | Shows a live FPS and frame-time graph in the top-right corner |

### Controller
| Option | Choices | Description |
|---|---|---|
| **Button Layout** | `Original (PS3 Default)`, `Modern FPS (Alternate 2)`, `Modern FPS (Standard 1)`, `Custom` | Choose between classic PS3 controls, Modern FPS trigger aiming/firing presets, or your own layout |
| **Customize…** | All 16 controller buttons | Remap any physical controller button (triggers, bumpers, sticks, face buttons, D-pad, Start/Select) to any PS3 button |

### Game Folders & Cache
| Option | Description |
|---|---|
| **Game Disc Folder** | Select your Killzone 2 disc folder (`PS3_GAME/`). Automatically detects the title and version. |
| **Update Folder (Optional)** | Select your decrypted update folder (`v1.29` recommended). Leave empty to boot the base disc. |
| **Build & Launch / Rebuild Cache…** | Automatically prepares your game files and Metal shaders on first run (or after an app update) with a live progress bar. Subsequent launches start immediately, and your settings and saves are stored in `~/Library/Application Support/K2XMac/`. |

---

## Performance

Measured in retail gameplay on an **Apple M5 Pro** (1080p with full GPU post-processing, precompiled shaders, and DualSense controller):

| Mode | Resolution | Average FPS | Frame Time (Avg / 99th%) | Shader Stalls |
|---|---|---|---:|---:|
| **Pre-rendered Cinematics** | 1080p (auto 30 fps) | **30.0 fps** | 33.4 / 34.1 ms | 0 |
| **Gameplay (60 fps cap, V-Sync On)** | 1920×1080 | **59.9–60.0 fps** | 16.7 / 17.3 ms | 0 |
| **Gameplay (120 fps cap, V-Sync On)** | 1920×1080 | **93–112 fps** | 8.9–10.8 / 9.6–12.9 ms | 0 |

---

## Requirements

- **Mac:** Apple Silicon (M-series) running **macOS 14.0 or later**
- **Apple Command Line Tools:** Needed once for the automatic first-run setup (install via `xcode-select --install` if not already installed)
- **Your own copy of Killzone 2:**
  - Disc folder (`BCUS98116` USA or `BCES00081` Europe) containing `PS3_GAME/`
  - Update **1.29** (decrypted `USRDIR/EBOOT.elf`) + Update **1.28** data (`added_data_ps3.psarc` and `patch_data_ps3`)

---

## Quick Start

1. Download **`K2XMac-1.4.1-arm64.zip`** from [Releases](../../releases/latest), unzip it, and move `K2XMac.app` to `/Applications` (or any folder).
2. Because the app is not notarized with an Apple Developer ID, macOS Gatekeeper may block it on first open. Allow it once via **System Settings → Privacy & Security → Security → Open Anyway**:

   <p>
     <img src="docs/images/gatekeeper-open-anyway.jpg" alt="macOS System Settings Privacy & Security — click Open Anyway for K2XMac" width="560" />
   </p>

   Or clear quarantine from Terminal:
   ```sh
   xattr -dr com.apple.quarantine /Applications/K2XMac.app
   ```
3. Open **`K2XMac.app`**, select your **Game Disc Folder** and **Update Folder**, pick your video options, and click **Build & Launch**.
4. Wait ~5 minutes once while K2XMac compiles your game files and precompiles Metal shaders into `~/Library/Application Support/K2XMac/`. Every launch after that is instant.

---

## Building from Source

Want to compile K2XMac yourself or dig into how the macOS port works? See **[docs/MACOS.md](docs/MACOS.md)** for full build instructions, architecture notes, and developer options.

---

*Killzone is a trademark of Sony Interactive Entertainment. K2XMac is a fan port of [K2XPC](https://github.com/dodoflump/K2XPC), not made or endorsed by Sony Interactive Entertainment or Guerrilla Games. It contains no part of the game.*
