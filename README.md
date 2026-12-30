# Rayman: Raving Rabbids — GBARecomp port

Experimental native PC recompilation of **Rayman: Raving Rabbids (Europe)
(En,Fr,De,Es,It,Nl)** for the Game Boy Advance, built on the
[GBARecomp](https://github.com/mstan/gbarecomp) static-recompilation framework.

The original ROM and any GBA BIOS image are not included. The build uses the
HLE BIOS implementation, so no BIOS dump is required to run the default build.

## Inputs

- ROM: `Rayman - Raving Rabbids (Europe) (En,Fr,De,Es,It,Nl).gba`
- SHA-1: `78e51cb33f52ebd17383faf0f153d91e677dcac9`
- MD5: `9630eae3565e47174448d3380850c7a9`
- Game code: `BQ3P`, title `RAYMAN4`, maker `41`
- Save hardware: EEPROM (`EEPROM_V124` signature in ROM)

## Current status

Milestone 1: boot and run natively on PC (working; hardening pending).

- [x] Generate initial recompiled C++ from the stock ROM with GBARecomp CLI 0.4.1
- [x] Identify ROM metadata and save hardware
- [x] Build a playable host executable (HLE profile)
- [x] Verify cold boot, title screen, menus and intro scene with input-script runs
- [x] Enable BIOS-free HLE + adaptive widescreen and runtime self-heal compilation
- [ ] Replace runtime self-heal gaps with static `[[extra_func]]` / config entries
- [ ] Verify and harden EEPROM saving

### Adaptive widescreen

The port expands the GBA's native 240×160 viewport into a 16:9 widescreen
display. The default view is **480×270** (extra 120 px on each side and 110 px
above), selectable alongside 3:2 native (240×160), 21:9 (560×240) and 32:9
(640×180) from the launcher or via `config.ini` (`aspect_index`: 0–3).
`--view-width <px>` overrides the width at runtime.

- During gameplay the extra margins render authored level scenery: the BG2
  world layer (including off-screen slices streamed from ROM) and off-screen
  world sprites are composited into the margins, with BG3 parallax verified
  against VRAM.
- The expanded view is bounded by the level room around the camera. Near a
  room edge the native 240×160 viewport slides toward that wall instead of
  letting the margins run into empty map cells/backdrop fill.
- Screen-space BG0/BG1 UI (dialogue boxes, text, pause overlays) stays on the
  native 240×160 canvas and is suppressed outside it.
- Non-gameplay scenes (boot logos, cutscenes, title, menus) are presented as a
  full-bleed nearest-neighbor upscale of the native image.

### Local engine fixes required so far

- `gbarecomp/src/runtime/bios_hle.cpp`: in BIOS-free native mode, decline
  `Halt` / `IntrWait` / `VBlankIntrWait` SWIs so they enter the SVC vector and
  are serviced by the firmware-interrupt HLE (`bios_interrupt_hle.cpp`).
  This is already present in the pinned `gbarecomp` commit (`3164642`).
- `CMakeLists.txt`: overrides `GBARECOMP_SRC_DIR` on `gbarecomp_runtime` with
  the absolute engine source path, so runtime self-heal compilation finds the
  shim headers regardless of the working directory (without patching the
  submodule checkout). It also propagates the MinGW64 prefix via
  `CMAKE_PREFIX_PATH` for the bootstrapped host recompiler configure.
- Bundled TinyCC is staged under `build/overlay_toolchain/tcc` via
  `powershell -ExecutionPolicy Bypass -File gbarecomp/tools/fetch_tcc.ps1`
  `-Toolchain build/overlay_toolchain -EngineRoot gbarecomp`; this also stages
  `overlay_abi.h` and the other overlay shim headers in
  `build/overlay_toolchain/include`.
- `logs/` contains captured boot, menu and self-heal logs plus frame dumps.

## Layout

- `src/main.cpp` — title configuration for the shared GBARecomp runtime
- `game.toml` — ROM identity, recompilation and runtime configuration
- `gbarecomp/` — pinned shared engine checkout (submodule)
- `recomp-ui/` — pinned shared launcher UI checkout (submodule)
- `tools/` — local helper scripts
- `logs/` — captured build and run logs while bringing the port up

## Building

The engine plus launcher produce the executable. From this directory, with
MSYS2 MinGW64 GCC, Ninja, Python 3.11+ and CMake:

```powershell
$env:PATH = "C:\msys64\mingw64\bin;" + $env:PATH
python gbarecomp/tools/build_game.py `
  --project-root . --target RaymanRavingRabbidsRecomp `
  --rom ".\Rayman - Raving Rabbids (Europe) (En,Fr,De,Es,It,Nl).gba" `
  --build-dir build --jobs 4
```

The default `quick` profile enables development checks; pass
`--profile release` for an optimized build. No `--bios` is needed for the
default HLE build. Initialize the engine's recursive submodules once with
`git -C gbarecomp submodule update --init --recursive`.

For a release-style standalone executable (self-heal without a host g++),
stage the bundled TinyCC toolchain next to the output executable:

```powershell
powershell -ExecutionPolicy Bypass -File gbarecomp/tools/fetch_tcc.ps1 `
  -Toolchain build/overlay_toolchain -EngineRoot gbarecomp
```

A bounded headless smoke test: `.\build\RaymanRavingRabbidsRecomp.exe
--no-window --frames 1500` (with `C:\msys64\mingw64\bin` on `PATH`).
