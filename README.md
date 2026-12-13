# Deus Ex Vita (`DXV`)

Native PlayStation Vita port of **OpenDE** (an open-source Unreal Engine 1 reimplementation for **Deus Ex**) powered by a custom `sceGxm` hardware renderer.

## Installation

1. Install `DXV.vpk` on your PlayStation Vita.
2. Copy your original PC **Deus Ex** game files (`Maps`, `Music`, `Sounds`, `System`, `Textures`) into:
   ```
   ux0:data/DXV/game-data/
   ```
3. Launch **Deus Ex** from LiveArea. Runtime logs are written to `ux0:data/DXV/log.txt`.

## PS Vita Controls

| Input | In-Game Action |
|---|---|
| **Left Stick** | Move |
| **Right Stick** | Look / Aim |
| **R** | Fire / Use Equipped Item |
| **L** | Interact / Pick Up / Open |
| **Cross (×)** | Jump |
| **Circle (○)** | Crouch |
| **Square (□)** | Tap: Reload · Hold: Change Ammo Type |
| **Triangle (△)** | Toggle Selected Augmentation |
| **D-Pad Up** | Tap: Put Item Away · Hold: Drop Item |
| **D-Pad Down** | Tap: Zoom (Scope / Binoculars) · Hold: Toggle Weapon Laser Sight |
| **D-Pad Right** | Tap: Next Belt Item · Hold: Belt Radial Wheel (Right Stick to select) |
| **D-Pad Left** | Tap: Next Augmentation · Hold: Augmentation Radial Wheel (Right Stick to select) |
| **Select** | Inventory / Persona Screen |
| **Start** | Pause Menu |

## Building from Source (VitaSDK)

Requires [VitaSDK](https://vitasdk.org/) (`VITASDK` environment variable set), CMake 3.25+, and Ninja.

```bash
cmake -S . -B build-vita -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-vita -j 8
```

The built package is output to `build-vita/src/DXV.vpk` (Title ID: `DXGXM2000`).

## Credits

- Based on [OpenDE](https://github.com/jarmitage99/OpenDE)
- Uses `miniaudio`, `stb_image`, and VitaSDK (`SDL2`, `sceGxm`, `mathneon`)
