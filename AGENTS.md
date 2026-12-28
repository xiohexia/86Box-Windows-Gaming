# AGENTS.md

Guidance for AI agents working in this 86Box fork.

## Project Overview

This repository is an experimental fork of [86Box](https://github.com/86Box/86Box), a low-level x86 system emulator for IBM PC compatibles (1981 through late-90s/early-2000s PCI/AGP systems). Written in C (C11) and C++ (C++17), with Qt5/Qt6 or SDL3 frontend.

Most of the fork-specific engineering in this repository (Pentium III Katmai/Coppermine/Tualatin 1400 MHz + SSE1 dynarec, x86-64 JIT/MMU/TLB optimizations, ATI Radeon R100/R200 Vulkan 3D & shader backends, VM snapshots/CoW overlays, and the standalone `86Box-hub` Layer-2 virtual LAN stack) was implemented by **Gemini 4 Neon**.

## Build

### Prerequisites (MSYS2 UCRT64 on Windows)

```bash
pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,freetype,sdl3,zlib,zstd,libpng,rtmidi,fluidsynth,libslirp,libsndfile,openal,qt5-static,qt5-translations,vulkan-headers}
```

Ensure `Z:\MSYS2\ucrt64\bin` (or your MSYS2 UCRT64 `bin` directory) is prepended to `PATH` when invoking `cmake`, `ninja`, `gcc`, `glslangValidator`, or `python3`.

### Build Commands

```bash
# Configure (pick a preset: regular, debug, development, dev_debug, optimized, ultra_debug)
cmake --preset regular

# Build both 86Box.exe and standalone 86Box-hub.exe
cmake --build build/regular -j16

# Install to a location
cmake --install build/regular --prefix /path/to/dest

# Outputs:
#   build/regular/src/86Box.exe
#   build/regular/src/86Box-hub.exe
```

### Build Presets

| Preset | Build Type | DEV_BRANCH |
|--------|-----------|-----------|
| `regular` | Release | OFF |
| `development` | Release | ON |
| `debug` | Debug | OFF |
| `dev_debug` | Debug | ON |
| `optimized` | Optimized (`-march=native -flto`) | OFF |
| `ultra_debug` | UltraDebug (`-O0 -g3`) | ON |

Note: The `optimized` preset uses `-flto`, which is incompatible with MSYS2's static Qt5 libraries. On MSYS2 UCRT64, use `regular` or `development` instead.

### Key CMake Options

- `QT=ON/OFF` - Qt UI (default ON) vs SDL3 frontend
- `DYNAREC=ON/OFF` - Dynamic recompiler (default ON)
- `NEW_DYNAREC=ON/OFF` - PCem v15 dynarec (auto-ON for arm64; keep OFF on x86-64 to use the optimized `src/codegen/` SSE1 backend)
- `STATIC_BUILD=ON/OFF` - Static linking (default ON on Windows)
- `OPENAL`, `FLUIDSYNTH`, `MUNT`, `RTMIDI`, `SOUNDCANVAS` - Audio features
- `VNC`, `GDBSTUB`, `LIBASAN`, `BUILD_TESTING` - Development options

## Code Style

- **Indentation**: 4 spaces, no tabs
- **Line endings**: LF
- **Encoding**: UTF-8
- **clang-format**: Based on WebKit style (see `.clang-format`)
- **Pointers**: Right-aligned (`int *x` not `int* x`)
- **No new compiler warnings** are acceptable in changes (verify both `regular` and profiling builds)

## Source Layout

```
src/
├── 86box.c                     # Main entry point & CLI flags
├── snapshot.c                  # VM snapshot save/load & CoW overlay hooks
├── cpu/                        # CPU emulation (8086 through Pentium III Tualatin 1400)
│   ├── codegen_timing_*.c      # Cycle timing models (including P6/P3)
│   └── softfloat3e/            # Soft-float library
├── codegen/                    # Optimized x86-64 dynamic recompiler (incl. SSE1)
├── codegen_new/                # New PCem v15 dynarec (ARM64)
├── video/                      # Video adapters (CGA through ATI Radeon 7200/8500 Vulkan)
│   ├── vid_ati_radeon*.c       # R100/R200 2D, 3D/TCL, CP/GART, display, Vulkan backend
│   └── vid_ati_radeon*.glsl    # GLSL vertex/fragment shaders (compiled to *_spv.h)
├── sound/                      # Sound cards and MIDI (munt, ymfm, resid-fp)
├── machine/                    # System/board definitions
├── device/                     # Misc devices (keyboard, mouse, keyboard controller)
├── chipset/                    # Chipsets (PIIX, 440BX/ZX, VIA, etc.)
├── disk/                       # Hard disk controllers, images & RAM-backed CoW overlay
├── floppy/                     # Floppy controllers and images
├── cdrom/                      # CD-ROM drives and libchdr
├── scsi/                       # SCSI controllers
├── network/                    # NICs, SLiRP, local switch & Virtual Hub stack
│   ├── hub_main.c              # Standalone 86Box-hub CLI executable
│   ├── net_hub_core.c          # Learning L2 switch + private-LAN Virtual DHCP
│   ├── net_hub_crypto.c        # ChaCha20-Poly1305 AEAD, SHA3-256 auth, invite codec
│   └── net_hub_client.c        # 86Box Remote Switch (NET_TYPE_NRSWITCH) client
├── sio/                        # Super I/O chips
├── mem/                        # Memory, flash, SPD, TLB/MMU
├── char/                       # Character devices
├── game/                       # Gameport/joystick
├── printer/                    # Printers
├── osd/                        # On-screen display (Dear ImGui)
├── qt/                         # Qt UI frontend (incl. qt_virtualhubdialog.*)
├── unix/                       # SDL3 frontend (non-Qt)
├── mac/                        # macOS-specific code
├── utils/                      # Utilities (CRC, INI, logging, etc.)
├── include/86box/              # All public headers (incl. net_hub.h, vid_ati_radeon*.h)
└── include/                    # Third-party headers (shathree.h, etc.)
```

### Headers

All project headers live in `src/include/86box/`. Include with `#include <86box/xxx.h>` or `#include "86box/xxx.h"`.

## Fork-Specific Engineering Notes

### ATI Radeon Shaders & Snapshot Compatibility
- After editing `src/video/vid_ati_radeon*.glsl`, recompile to SPIR-V headers (`src/include/86box/vid_ati_radeon_spv.h` / `vid_ati_radeon_r200_spv.h`) with `glslangValidator -V`.
- `radeon_t` in `src/include/86box/vid_ati_radeon.h` is **raw-serialized** in VM snapshots. Never insert ephemeral/telemetry fields into the serialized region of `radeon_t`; put ephemeral runtime/perf fields in `radeon_vk_t` (`vid_ati_radeon_vk.c`) to preserve snapshot compatibility.

### Deterministic Snapshot & Perf Testing
- Always test snapshots in a scratch copy directory with `--snapshot-overlay` so real `.vhd`, `.nvr`, and `86box.cfg` files are never mutated:
  ```bash
  86Box.exe -P <scratch_vm> -R <roms_dir> --snapshot-load <snap.86snap> --snapshot-overlay --fast-forward --run-ms 5500
  ```
- Set `RADEON_LOG=1` to emit per-60-VSync `RADEON PERF(60v)` lines including wall-clock frame delta-time percentiles and VSync gaps (`dt=avg/p95/max ms(vg,h)`).

### Virtual Hub (`86Box-hub`)
- Keep `net_hub_core.c`, `net_hub_crypto.c`, and `hub_main.c` free of Qt/SDL/86Box core dependencies so `86Box-hub.exe` remains a tiny standalone executable linking only OS system libraries.
- `86Box-hub` Virtual DHCP intentionally omits Option 3 (Gateway) and Option 6 (DNS) for private-LAN isolation and advertises Option 26 (`MTU = 1200`) to avoid fragmentation over Tailscale's 1280-byte WireGuard MTU.

## Adding New Hardware

When adding emulated hardware:

1. Create implementation file in the appropriate subdirectory (e.g., `src/video/`, `src/sound/`)
2. Create/update header in `src/include/86box/`
3. Add source file to the subdirectory's `CMakeLists.txt`
4. Register in the appropriate table file (e.g., `vid_table.c`, `machine_table.c`)
5. Never commit copyrighted ROM/VBIOS dumps to the repository

## Testing

Tests use GoogleTest. Enable with `-DBUILD_TESTING=ON` (requires GTest).

```bash
cmake --preset regular -DBUILD_TESTING=ON
cmake --build build/regular -j16
cd build/regular && ctest
```

## Git Conventions

- Commit messages: Concise, describe what/why (e.g., `s3: preserve the first character at VGA blanking rollover`)
- Branch naming: Descriptive (e.g., `ps2-ethernet`, `feat/ati-radeon-r200`)
- Release tags (`vX.Y.Z`): Always create an **annotated tag** whose message contains a user-facing Markdown `## What's Changed` bullet list (`.github/workflows/release.yml` publishes the annotated tag message + commit log + compare link directly to the GitHub Release page)
- PRs to upstream must follow [CONTRIBUTING.md](CONTRIBUTING.md)

## Important Notes

- **64-bit little-endian only** - no 32-bit or big-endian support
- The codebase uses CMake variables to conditionally compile features
- Platform abstraction is in `plat.h`/`plat_*` headers
- The version string is generated from `version.h.in` via CMake
- CI uses Jenkins (`.ci/`) for official builds and GitHub Actions (`.github/workflows/`) for PR verification
