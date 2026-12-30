<p align="center">
  <picture>
    <source media="(prefers-color-scheme: light)" srcset="docs/images/scarborough-logo-light.svg">
    <img src="docs/images/scarborough-logo.svg" alt="Scarborough" width="720">
  </picture>
</p>

# Scarborough

A native 64-bit **Linux & Windows** static recompilation of **Bayonetta 1 PC** (`Bayonetta.exe`, x86-32 Windows PE -> C++20 -> native x86-64 binary) powered by **Vulkan 1.3**, **1:1 native 64-bit Steamworks**, built-in **PC port fixes**, an **in-game native BayoHook submenu**, and a **patch-only native launcher** — zero Wine or Proton required on Linux, and native 64-bit Vulkan 1.3 on Windows.

> **Legal Notice:** This repository contains **zero** copyrighted game assets, binaries, or lifted game code. You must supply your own legal Steam copy of Bayonetta 1 PC locally.

## Key Features

- **Native Vulkan 1.3 Renderer (`runtime/src/gfx/`)**
  - Translates D3D9 Shader Model 2.0/3.0 bytecode directly into SPIR-V via `shaderc` with persistent disk shader & pipeline caching.
  - Compiles every shader in the background while the game starts (`VK_EXT_graphics_pipeline_library`), so new enemies and cutscenes don't hitch the first time they appear. Drivers without that extension compile on first use.
  - Dynamic rendering (`VK_KHR_dynamic_rendering`), slab-allocated device memory, deferred frame-serial resource deletion, and zero validation errors at native 4K (`3840x2160`, locked 60 FPS).
  - Fixes the cloth/wing skinning matrix array bug (`D3DXConstantTable::SetMatrixArray`).
- **1:1 Native 64-bit Steamworks (`runtime/src/steam/steam_api.cpp`)**
  - Bridges Bayonetta's 32-bit `steam_api.dll` ABI directly to the host's native 64-bit Steam client (`~/.steam/sdk64/steamclient.so` on Linux, `steamclient64.dll` via Steam Registry on Windows) for AppID `460790` — achievements, stats, leaderboards, cloud saves, and real Steam callbacks work natively (with automatic offline fallback via `SCARBOROUGH_OFFLINE=1`).
- **PC Port Fixes & Native BayoHook Submenu (`runtime/src/mods/mods.cpp`)**
  - **Zero ImGui, zero launcher settings:** all graphics fixes and BayoHook features live in-game inside a native Bayonetta submenu, drawn with the game's own lettering and scrollbar art read from your `data` folder (in the native **Options** menu: a **Scarborough** tab for cheats and tools, and `Tab` / `RB` on the **Graphics** and **Controller** tabs for the fixes and button mapping, complete with Bayonetta's own native UI sound effects).
  - **Graphics & Fixes:** Scales Bayonetta's hardcoded 720p DoF/Bloom pyramid (`320x176` -> `32x16`) up to 4x native resolution, Shadow Filter sharpness, true Hor+ Ultrawide aspect ratio with an unstretched HUD and menus (applied at launch), Camera FOV, Disable Camera Roll (keeps the horizon level in Chapter 14's missile flight, for motion sickness), Vulkan Present / V-Sync mode (`Mailbox` / `FIFO` / `Immediate`), native Hide HUD (`GRAPHIC_NO_DISP_HUD`), Skip Intro Movies (on by default: the SEGA and PlatinumGames logos and the opening movie), Disable Gradient (BayoHook's: no colour gradient over the 3D scene), Colour Filter (0 to 100%: how strong the tint over the 3D scene is, like the yellow of Vigrid), Bloom Strength (0 to 100%; it replaces the game's own HDR option, which only switched the bloom and is now always on), and 60 FPS Cutscenes (BayoHook's). Shadow quality and SSAO use the game's own Graphics options.
  - **Combat & Cheats (Native BayoHook):** God Mode, Infinite Magic, Game Speed (Turbo / Slow-Mo `0.25x`–`2.00x`), 1 HP Challenge, One-Hit Kill, Enemies Don't Die, Deal No Damage (via virtual `Behavior::TakeDamage` hook), Easier Mashing (BayoHook's), Jeanne Witch Time Like Bayonetta (off by default: a normal dodge gives Jeanne Witch Time, with Bayonetta's timing), and Quick Time Events (Easier by default: an early press on a cutscene button prompt still counts; Automatic: prompts, mashing and stick spinning are done for you; Original).
  - **Freeze Frame hotkeys:** `F9` freezes the game (gameplay and cutscenes) with no pause menu and no HUD for clean screenshots, press it again to resume. Audio stops with the picture, so cutscene voices stay in sync. While frozen, `F10` runs one frame (hold it to keep stepping).
  - **Player & Tools:** 3rd Accessory Slot, D-Pad Weapon Sets (store weapon pairs on the D-Pad and load them into your other set mid-fight), Difficulty Override, Refill HP & Magic, and Halo grants. Camera speed uses the game's own Camera option.
- **Patch-Only Native Launcher (`launcher/src/main.cpp`)**
  - Auto-detects your Steam Bayonetta installation (via `libraryfolders.vdf` on Linux and Steam Registry + `libraryfolders.vdf` on Windows), validates `Bayonetta.exe` (PE32) and `data/*.cpk`, lifts and compiles the native binary with live Umbran seal progress, and launches `scarborough`.
  - Works with a mouse, a keyboard or a controller: D-pad or left stick to move, A or Start to confirm, B to go back. Picking the game folder yourself with Browse still needs a mouse.

## Quick Start (Windows x64)

### From a release (no build tools needed)
Download the `windows-x86_64.zip` from [Releases](https://github.com/Zexyen/scarborough/releases), unzip it and run `scarborough-launcher.exe`. The zip ships the lifter, the prebuilt runtime and its own clang, so the launcher lifts your `Bayonetta.exe` and compiles it into `build\game.dll` without Visual Studio, Rust, CMake, vcpkg or the Vulkan SDK installed. You still need a GPU driver with Vulkan 1.3, which current NVIDIA, AMD and Intel drivers include.

To update, pick `UPDATE` on the launcher's title screen, which shows up when there is a newer release. It downloads the release from GitHub, checks it, installs it over this folder and builds the game again. The launcher looks for a new release each time it starts. If you start `build\scarborough.exe` directly with no options, it looks too, and opens the launcher instead of the game when there is an update. `check_updates=off` in `%APPDATA%\scarborough\launcher.ini` turns both off.

To update by hand, unzip the new release and start its launcher, which builds the game again from your Steam copy. If you copy the new folder's contents over your old folder instead, the launcher there sees that an earlier version built the game and rebuilds it.

The steps below build from a source checkout instead.

### Prerequisites
- [Visual Studio 2022](https://visualstudio.microsoft.com/) (or Build Tools) with **Desktop development with C++**
- [LunarG Vulkan SDK](https://vulkan.lunarg.com/sdk/home#windows) (provides Vulkan headers, loader, and prebuilt `shaderc`)
- [Rust](https://rustup.rs/) (`cargo`)
- [CMake](https://cmake.org/) 3.22+
- [vcpkg](https://github.com/microsoft/vcpkg) (clone it to `C:\vcpkg` and run `bootstrap-vcpkg.bat` there, or set `VCPKG_ROOT` to where it is — `vcpkg.json` installs `sdl3`, `freetype`, and `libpng` automatically; or pass `-DVCPKG_MANIFEST_FEATURES=bundled-shaderc` to build without the Vulkan SDK)

### Build & Patch via the Native Launcher
```powershell
cmake -B build -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake"
cmake --build build --config Release --target scarborough-launcher --parallel
.\build\Release\scarborough-launcher.exe
```

### Manual CLI Build & Run (Windows)
```powershell
# 1. Lift Bayonetta.exe into 128 C++20 shards
cd tools\recomp
cargo run --release -- lift "C:\Program Files (x86)\Steam\steamapps\common\Bayonetta\Bayonetta.exe" ..\..\generated 128
cd ..\..

# 2. Build native Vulkan 1.3 game binary + launcher
cmake -B build -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake"
cmake --build build --config Release --parallel

# 3. Launch (auto-detects your Steam Bayonetta install via Registry)
.\build\Release\scarborough.exe
```

## Quick Start (Linux x64 & ARM64)

### From a release (no build tools needed)
Download the `.AppImage` or the `.tar.gz` for your CPU (`x86_64`, or `aarch64` for ARM64) from [Releases](https://github.com/Zexyen/scarborough/releases) and start it (`./scarborough-launcher` in the unpacked folder). The release ships the lifter, the prebuilt runtime and its own clang, so the launcher lifts your `Bayonetta.exe` and compiles it into `build/game.so` without Rust, CMake or a compiler installed. You still need a Vulkan 1.3 driver, FreeType and libpng, which desktop distributions already have.

To update, pick `UPDATE` on the launcher's title screen, which shows up when there is a newer release. It downloads the release from GitHub, checks it, installs it over this folder and builds the game again. The launcher looks for a new release each time it starts. If you start `build/scarborough` directly with no options, it looks too, and opens the launcher instead of the game when there is an update. `check_updates=off` in `~/.config/scarborough/launcher.ini` turns both off.

To update by hand, start the new `.AppImage`: it updates the `Scarborough` folder the old one made, and the launcher sees that an earlier version built the game and rebuilds it. With the `.tar.gz`, unpack the new release and start its launcher, which builds the game again from your Steam copy (or copy its contents over your old folder and the launcher there rebuilds it).

The steps below build from a source checkout instead.

### Dependencies (Arch / CachyOS)
```bash
sudo pacman -S rust clang cmake ninja sdl3 vulkan-icd-loader shaderc freetype2 libpng
```

### Build & Patch via the Native Launcher
```bash
cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build --target scarborough-launcher -j$(nproc)
./build/scarborough-launcher
```

### Manual CLI Build & Run (Linux)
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
- `--game-dir <path>` — Path to your Steam Bayonetta installation (auto-detected from Steam Registry / `libraryfolders.vdf` if omitted).
- `--width <px> --height <px>` — Initial window dimensions (default `1280x720`).
- `--headless` — Run without creating a window or opening audio devices.

Environment variables:
- `SCARBOROUGH_VK_VALIDATION=1` — Enable Khronos Vulkan validation layers.
- `SCARBOROUGH_OFFLINE=1` — Force offline Steam fallback mode.

## Where Your Saves Are

Scarborough uses one of two places, depending on whether it connects to Steam when the game starts:

| | Windows | Linux |
|---|---|---|
| **With Steam** (Steam Cloud) | `<Steam folder>\userdata\<your id>\460790\remote` | `~/.local/share/Steam/userdata/<your id>/460790/remote` |
| **Without Steam** | `%LOCALAPPDATA%\scarborough\steam_saves` | `~/.local/share/scarborough/steam_saves` |

The two are never synced, so if your progress seems to be missing, check that Steam is running and start the game again. There is no option to pick one or merge them.

In both places `data00` is slot 1, `data01` is slot 2 and so on, and `data99` is the last checkpoint.

To use your Steam saves without Steam:

1. Close the game.
2. Back up the `steam_saves` folder.
3. Copy the `data` files you want from the Steam folder into `steam_saves`. A file with the same name replaces that slot, so to keep both, rename the Steam one to a free slot first (`data00` to `data01`, for example).

Don't copy `system_data`. It's tied to your Steam account, and the game says "Save data could not be accessed." when it doesn't match. Copying saves the other way, into the Steam Cloud folder, hasn't been tested.

## Design

- **Launcher mockups:** [`docs/design/launcher-mockups.html`](docs/design/launcher-mockups.html) shows the title, first run, build and reference visual tokens.
- **Logo:** [`docs/images/scarborough-logo.svg`](docs/images/scarborough-logo.svg) for dark backgrounds, with a 1600 px wide PNG, plus [light](docs/images/scarborough-logo-light.svg), [white](docs/images/scarborough-logo-white.svg) and [black](docs/images/scarborough-logo-black.svg) versions. The word sits above a sprig of parsley, sage, rosemary and thyme. The letters are outlines based on Berkshire Swash (SIL Open Font License), so no font is needed.
- **Program icon:** a butterfly wing whose eyespot is a crescent moon, as [`assets/icon.svg`](assets/icon.svg). [`assets/icon-small.svg`](assets/icon-small.svg) is a simpler version for 48 px and below. Both are rendered to PNG in [`assets/icon/`](assets/icon) at 16 to 1024 px, and to [`launcher/win32/scarborough.ico`](launcher/win32/scarborough.ico) at 16, 24, 32, 48, 64, 128 and 256 px.
- **Ornate icon:** [`docs/images/scarborough-icon-ornate.svg`](docs/images/scarborough-icon-ornate.svg), a moon dial with runes and scrollwork. Click the icon on the launcher's title screen, or press I, to use it for the launcher's window. The choice is kept as `icon` in `launcher.ini`. The program file keeps the icon above.
- **Drawing scripts:** [`tools/logo/logo.py`](tools/logo/logo.py), [`tools/logo/icon.py`](tools/logo/icon.py) and [`tools/logo/ornate.py`](tools/logo/ornate.py) write every logo and icon file listed here.
- **Animated versions:** the logo for [dark](docs/images/scarborough-logo-animated.svg) and [light](docs/images/scarborough-logo-animated-light.svg) backgrounds, and the [icon](docs/images/scarborough-icon-animated.svg). They loop every 9 seconds, and stay still for people who have reduced motion turned on.
- **Launcher images:** `launcher/ui/img/icon.png` (512 px), `launcher/ui/img/icon-128.png`, the same for `icon-ornate` (its 128 px one is a simpler drawing), `launcher/ui/img/logo.png` and `launcher/ui/img/logo-intro.png`, the parts the title uses to draw the logo once at start-up.

The logo and icon are original artwork made for this project. They use no official logos, emblems or game assets.

## License

Scarborough is free software under the [GNU General Public License v3.0 or later](LICENSE), with an added permission to use it with Valve's Steam client library. See [`NOTICE.md`](NOTICE.md).

Bayonetta is a trademark of SEGA. This project is not affiliated with SEGA or PlatinumGames.
