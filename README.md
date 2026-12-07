# Deus Ex for PlayStation Vita (OpenDE Vita Port)

A native PlayStation Vita port of **Deus Ex (2000)** powered by a custom `sceGxm` backend for [OpenDE](https://github.com/jarmitage99/OpenDE) — an open-source C++23 reimplementation of the original Unreal Engine 1 / Deus Ex engine that runs the game's original UnrealScript bytecode directly from the shipped `.u` packages.

> **Note:** Original **Deus Ex** game data is required and is **not** included.

## Features

- **Native `sceGxm` Renderer**: Built directly on PlayStation Vita's `sceGxm` graphics API with precompiled `.gxp` shaders — **no `vitaGL`, `kubridge`, or `libshacccg.suprx` plugins required**.
- **Stock-Clock Performance**: Multi-core visibility/BSP batching, 4-core lightmap baking, NEON-accelerated math, and dynamic LOD/actor scheduling tuned for stock Vita clocks (333 MHz CPU / 166 MHz GPU).
- **Console-First Controls**:
  - Dual-analog movement and aiming.
  - Radial **Tool Belt Wheel** and **Augmentation Wheel** controlled with the Right Stick.
  - Full D-Pad / button navigation across the Main Menu, Pause Menu, Dialogue, Inventory/Persona, Computers/Hacking, ATMs, and Keypads — alongside optional analog cursor and front touchscreen support.
  - Native PS Vita on-screen keyboard (IME) for text fields (save names, computer logins, character naming).
- **Widescreen 960×544 Presentation**: Native Vita display output with Hor+ widescreen FOV and full audio/music playback.

---

## Setup Guide

### Requirements
- A PlayStation Vita / PS TV running HENkaku / Ensō (3.60 or 3.65+).
- A legal copy of **Deus Ex: Game of the Year Edition (1112fm)** (Steam, GOG, or retail) or the **Deus Ex Demo (1002f)**.
- The `opende.vpk` release (Title ID: `ODEVITA01`, LiveArea title: **Deus Ex**).

### Installation
1. Install `opende.vpk` on your PS Vita using **VitaShell**.
2. Create the folder `ux0:data/DXV/` on your Vita's memory card / SD2Vita.
3. Copy your installed PC Deus Ex data folders (`System`, `Maps`, `Textures`, `Sounds`, `Music`) into either:
   - `ux0:data/DXV/game-data/` *(recommended)*, or
   - `ux0:data/DXV/` directly.

Your directory layout should look like this:

```text
ux0:data/DXV/
├── game-data/
│   ├── Maps/
│   ├── Music/
│   ├── Sounds/
│   ├── System/
│   │   └── DeusEx.u
│   └── Textures/
├── save/          # Created automatically (DeusEx.ini, User.ini, Save/)
└── log.txt        # Created automatically (runtime diagnostic log)
```

4. Launch **Deus Ex** from the LiveArea.

> **Saves & Config:** Settings (`DeusEx.ini`, `User.ini`) and save files (`Save/`) are stored in `ux0:data/DXV/save/`. Your original game data folder is never modified. If you encounter any issues, `ux0:data/DXV/log.txt` contains runtime diagnostics.

---

## Controls

### In-Game Gameplay

| Input | Action |
| --- | --- |
| **Left Stick** | Move / Strafe |
| **Right Stick** | Look / Aim |
| **R Trigger** | Fire / Attack / Primary Use |
| **L Trigger** | Use / Interact / Pick Up / Open Door |
| **Cross (`×`)** | Jump |
| **Circle (`○`)** | Crouch / Duck |
| **Square (`□`) — Tap** | Reload Weapon |
| **Square (`□`) — Hold** | Cycle Ammo Type |
| **Triangle (`△`)** | Toggle Selected Augmentation |
| **D-Pad Up — Tap** | Put Held Item Away |
| **D-Pad Up — Hold** | Drop Held Item |
| **D-Pad Down** | Zoom (Weapon Scope / Binoculars) |
| **D-Pad Right — Tap** | Next Belt Item |
| **D-Pad Right — Hold** | Open **Belt Wheel** (select with **Right Stick**, release to equip) |
| **D-Pad Left — Tap** | Select Next Augmentation |
| **D-Pad Left — Hold** | Open **Augmentation Wheel** (select with **Right Stick**, release to toggle) |
| **Select** | Open / Close Inventory (Persona Screen) |
| **Start** | Pause Menu |

### Main Menu & Pause / Options / Save / Load Menus

| Input | Action |
| --- | --- |
| **D-Pad** | Navigate menu items |
| **L / R Triggers** | Step focus backward / forward |
| **Cross (`×`)** | Confirm / Open Vita Keyboard on text boxes |
| **Circle (`○`) / Start** | Back / Close Menu |

### In-Game UI (Inventory, Dialogue, Computers/Hacking, ATMs, Keypads)

| Input | Action |
| --- | --- |
| **D-Pad** | Move focus between UI elements (auto-snaps cursor) |
| **L / R Triggers** | Step focus backward / forward |
| **Left / Right Stick** | Free-move mouse cursor |
| **Front Touchscreen** | Move cursor & tap to click |
| **Cross (`×`)** | Left-click / Activate / Open Vita Keyboard on text fields |
| **Square (`□`)** | Right-click (e.g. equip/use/drop in Inventory) |
| **Select** | Toggle Inventory screen |
| **Circle (`○`) / Start** | Close UI / Back |

---

## Build Guide

### Prerequisites
- [VitaSDK](https://vitasdk.org/) installed and configured (`VITASDK` environment variable set, `$VITASDK/bin` on `PATH`).
- **CMake 3.25+** and **Ninja** (or GNU Make).
- VitaSDK packages installed via `vdpm`: `sdl2` and `mathneon` (included in standard VitaSDK installations).

### Building the VPK (Linux / macOS / MSYS2)

```bash
cmake -S . -B build-vita -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release \
  -DDX_VITA_GXM=ON \
  -DSKIP_QA=ON \
  -DSKIP_UT=ON

cmake --build build-vita -j"$(nproc)"
```

### Building the VPK (Windows PowerShell with MSYS2 VitaSDK)

```powershell
$env:VITASDK = "C:/msys64/usr/local/vitasdk"   # Adjust to your VitaSDK path
$env:PATH = "$env:VITASDK/bin;C:/msys64/mingw64/bin;C:/msys64/usr/bin;" + $env:PATH

cmake -S . -B build-vita -G Ninja `
  -DCMAKE_TOOLCHAIN_FILE="$env:VITASDK/share/vita.toolchain.cmake" `
  -DCMAKE_BUILD_TYPE=Release `
  -DDX_VITA_GXM=ON `
  -DSKIP_QA=ON `
  -DSKIP_UT=ON

cmake --build build-vita -j 8
```

When the build finishes, the packaged VPK is written to:

```text
build-vita/src/opende.vpk
```

### Build Options
- `-DDX_VITA_GXM=ON` *(default)*: Builds with the native `sceGxm` backend. Set to `OFF` only if you want to build against legacy `vitaGL`.
- `-DSKIP_QA=ON`: Skips `clang-format` / QA checks during the build.
- `-DSKIP_UT=ON`: Skips building desktop unit tests.

> Upstream desktop (Linux, Windows, macOS) and WebAssembly/Emscripten build targets from [OpenDE](https://github.com/jarmitage99/OpenDE) remain supported when configuring without the Vita toolchain file.

---

## Credits & Acknowledgements

- **[OpenDE](https://github.com/jarmitage99/OpenDE)** by **jarmitage99** — the upstream open-source Deus Ex engine reimplementation that this Vita port is built upon.
- Upstream engine/Unreal Engine 1 research & tooling pioneers:
  - gildor
  - dpJudas
  - jmarshall
  - AnthraX
  - Marco888
- The **VitaSDK** team and the PlayStation Vita homebrew community.

