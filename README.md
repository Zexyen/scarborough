<p align="center">
  <img src="docs/images/scarborough-logo.svg" alt="Scarborough" width="720">
</p>

# Scarborough

Created in [T3 Code](https://t3.codes).

A native 64-bit Linux static recompilation of **Bayonetta 1 PC** (`Bayonetta.exe`, x86-32 Windows PE -> C++20 -> x86-64 ELF) powered by **Vulkan 1.3**, **1:1 native Linux Steamworks**, built-in **PC port fixes**, an **in-game native BayoHook submenu**, and a **patch-only native launcher** — zero Wine or Proton required.

> **Legal Notice:** This repository contains **zero** copyrighted game assets, binaries, or lifted game code. You must supply your own legal Steam copy of Bayonetta 1 PC locally.

## Key Features

- **Native Vulkan 1.3 Renderer (`runtime/src/gfx/`)**
  - Translates D3D9 Shader Model 2.0/3.0 bytecode directly into SPIR-V via `shaderc` with persistent disk shader & pipeline caching.
  - Dynamic rendering (`VK_KHR_dynamic_rendering`), slab-allocated device memory, deferred frame-serial resource deletion, and zero validation errors at native 4K (`3840x2160`, locked 60 FPS).
  - Fixes the cloth/wing skinning matrix array bug (`D3DXConstantTable::SetMatrixArray`).
- **1:1 Native 64-bit Linux Steamworks (`runtime/src/steam/steam_api.cpp`)**
  - Bridges Bayonetta's 32-bit `steam_api.dll` ABI directly to the host's native 64-bit `~/.steam/sdk64/steamclient.so` for AppID `460790` — achievements, stats, leaderboards, cloud saves, and real Steam callbacks work natively (with automatic offline fallback via `SCARBOROUGH_OFFLINE=1`).
- **PC Port Fixes & Native BayoHook Submenu (`runtime/src/mods/mods.cpp`)**
  - **Zero ImGui, zero launcher settings:** all graphics fixes and BayoHook features live in-game inside a native Bayonetta gothic-gold submenu (accessible from the native **Options** menu via `Tab` / `RB`, or anywhere via `F1` / `L3+R3`, complete with Bayonetta's own native UI sound effects).
  - **Graphics & Fixes:** Scales Bayonetta's hardcoded 720p DoF/Bloom pyramid (`320x176` -> `32x16`) up to 4x native resolution, live Shadow Map resolution (`1024`–`8192`) & Shadow Filter sharpness, true Hor+ Ultrawide aspect ratio, live Camera FOV, Vulkan Present / V-Sync mode (`Mailbox` / `FIFO` / `Immediate`), SSAO toggle, and native Hide HUD (`GRAPHIC_NO_DISP_HUD`).
  - **Combat & Cheats (Native BayoHook):** God Mode, Infinite Magic, Infinite Witch Time + instant trigger, Infinite Jumps, Game Speed (Turbo / Slow-Mo `0.25x`–`2.00x`), No Combo Drop, 1 HP Challenge, One-Hit Kill, Enemies Don't Die, and Deal No Damage (via virtual `Behavior::TakeDamage` hook).
  - **Player & Tools:** 3rd Accessory Slot, live Difficulty Override, Camera Rotation Speed, Refill HP & Magic, and Halo grants.
- **Patch-Only Native Launcher (`launcher/src/main.cpp`)**
  - Auto-detects your Steam Bayonetta installation, validates `Bayonetta.exe` (PE32) and `data/*.cpk`, lifts and compiles the native Linux binary with live Umbran seal progress, and launches `scarborough`.

## Quick Start (Linux)

### Dependencies (Arch / CachyOS)
```bash
sudo pacman -S rust clang cmake ninja sdl3 vulkan-icd-loader shaderc freetype2 libpng
```

### Build & Run via the Patch-Only Launcher
```bash
cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build --target scarborough-launcher -j$(nproc)
./build/scarborough-launcher
```

### Manual CLI Build & Run
```bash
# 1. Lift Bayonetta.exe into 128 C++20 shards
cd tools/recomp
cargo run --release -- lift /path/to/Bayonetta/Bayonetta.exe ../../generated 128
cd ../..

# 2. Build native Vulkan 1.3 game binary + launcher
cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build -j$(nproc)

# 3. Launch
./build/scarborough --game-dir /path/to/Bayonetta
```

CLI flags for `scarborough`:
- `--game-dir <path>` — Path to your Steam Bayonetta installation (defaults to `~/.local/share/Steam/steamapps/common/Bayonetta`).
- `--width <px> --height <px>` — Initial window dimensions (default `1280x720`).
- `--headless` — Run without creating a window or opening audio devices.

Environment variables:
- `SCARBOROUGH_VK_VALIDATION=1` — Enable Khronos Vulkan validation layers.
- `SCARBOROUGH_OFFLINE=1` — Force offline Steam fallback mode.

## Design

- **Launcher mockups:** [`docs/design/launcher-mockups.html`](docs/design/launcher-mockups.html) shows the title, first run, build and reference visual tokens.
- **Logo:** [`docs/images/scarborough-logo.svg`](docs/images/scarborough-logo.svg) (lettering converted to outlines) and a 1520×600 PNG.
- **Program icon:** the sigil, as [`assets/icon.svg`](assets/icon.svg). [`assets/icon-small.svg`](assets/icon-small.svg) is a simplified version for 32 px and below. Both are rendered to PNG in [`assets/icon/`](assets/icon) at 16 to 1024 px, and to [`launcher/win32/scarborough.ico`](launcher/win32/scarborough.ico) at 16, 24, 32, 48, 64, 128 and 256 px.
- **Launcher images:** `launcher/ui/img/icon.png` (512 px) and `launcher/ui/img/logo.png`.

The logo, sigil and icon are original artwork made for this project. They use no official logos, emblems or game assets, and the sigil's runes are an invented alphabet.

Bayonetta is a trademark of SEGA. This project is not affiliated with SEGA or PlatinumGames.
