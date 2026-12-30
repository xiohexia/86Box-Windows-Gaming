86Box (Experimental P3 / Radeon Vulkan / Virtual Hub Fork)
==========================================================

[![License](https://img.shields.io/github/license/86Box/86Box)](COPYING)

This is an experimental fork of [**86Box**](https://github.com/86Box/86Box), the low-level x86 IBM PC compatible system emulator, pushing performance and late-90s/early-2000s Windows 98 3D & LAN gaming well beyond upstream's baseline.

> **AI Development Transparency:** Nearly all of the heavy lifting in this fork — CPU/dynarec optimizations, SSE1 codegen, ATI Radeon R100/R200 Vulkan 3D & shader emulation, snapshot/overlay tooling, performance profiling, and the external Virtual Hub networking stack — was engineered and implemented by **Gemini 4 Neon**, guided through interactive testing, bug-hunting, and real gameplay sessions.

What This Fork Adds Over Upstream 86Box
---------------------------------------

* **Pentium III up to 1400 MHz (Katmai, Coppermine, Tualatin & Tualatin-S):**
  * Native x86-64 **SSE1** dynamic recompiler support (`src/codegen/codegen_ops_sse.c`).
  * Extensive x86-64 dynarec, direct block chaining, L0 TLB, and MMU optimizations capable of running a 1400 MHz Pentium III near 100% real-time on modern desktop CPUs (including two simultaneous VMs for local multiplayer testing).
  * **Dynamic CPU Clock Scaling (Auto-Throttle, ON by default):** Closed-loop virtual `STPCLK#` duty-cycle scaling that automatically modulates guest CPU throughput under heavy host load to keep emulation pinned at **100% real-time** with crackle-free audio and invariant `RDTSC`/PIT/ACPI/VSync clocks, then smoothly boosts back up to full speed once headroom returns (shows a live effective `MHz` estimate next to `%` in the title bar; toggleable live in **Action → Dynamic CPU clock scaling** or **Settings → Machine → Performance**).
  * Realistic Pentium III `EMMS` cycle timing.
* **ATI Radeon R100 (Radeon 7200) & R200 (Radeon 8500) AGP with Native Vulkan 3D:**
  * Runtime-loaded **Vulkan** backend (no link-time Vulkan SDK dependency) supporting Hardware TCL, R200 **PVS 1.1** programmable vertex shaders, and multi-stage ATI fragment shaders.
  * Zero-copy persistent VRAM vertex buffer binding, ReBAR AGP vertex fast paths, ATI Smoothvision FSAA resolve, persistent per-VM `VkPipelineCache`, and async zero-readback `direct_fb` scanout.
* **Virtual Layer-2 Ethernet Hub (`86Box-hub`) & Remote Switch (`NRSWITCH`):**
  * Standalone external **`86Box-hub`** executable (~146 KB on Windows, system DLLs only) that survives guest BSODs, VM reboots, and snapshot loads.
  * Learning Layer-2 Ethernet switch (up to 8 peers) carrying raw Ethernet frames — **IPX/SPX, ARP, NetBIOS, DirectPlay, and UDP LAN broadcast discovery** work identically to a physical LAN switch over LAN, Tailscale/WireGuard, or the public internet.
  * **Zero-Config Internet LAN (Auto NAT + Hole-Punching + Encrypted Relay):**
    * **Auto Direct NAT:** Automatic **NAT-PMP**, **UPnP-IGD**, and **RFC 5389 STUN** port mapping & WAN discovery (serverless, forces AEAD encryption on).
    * **On-Demand Hole-Punch + Zero-Knowledge Relay (`86Box-hub --relay`):** Built-in pure-C rendezvous & encrypted relay supporting both raw **UDP** (`udp://`) and **RFC 6455 WebSocket (`ws://` / `wss://`)** — punch directly peer-to-peer over UDP first, seamlessly fall back to encrypted relay on strict Symmetric NAT / Starlink / CGNAT, and auto-upgrade to Direct P2P when a hole opens. Includes a ready-to-run **Docker + Tailscale Funnel** bundle (`docker/86box-hub-relay/`) so the host can run a free `wss://` relay on Docker Desktop with zero Tailscale setup required for friends.
  * Built-in isolated private-LAN **Virtual DHCP** (`192.168.86.10`–`.249/24`, **deterministic MAC-hashed leases**, RFC 2131 `DHCPNAK`/`DHCPDECLINE`, `192.168.86.1` ARP responder, passive IP learning, **no default gateway / no DNS**, DHCP Option 26 **MTU = 1200** for clean Tailscale framing).
  * **Security:** SHA3-256 challenge-response handshake, 64-bit sliding-window anti-replay, **ChaCha20-Poly1305 AEAD** payload encryption (mandatory in internet/relay modes; relay never sees room keys or plaintext), duplicate-MAC conflict detection, and one-click keyed invites (`86hub://v1:...` and `86hub://v2:...`).
  * Live **Virtual Hub** dialog right inside 86Box (NIC status-bar right-click menu & Settings → Network) with 3 host modes (*LAN/Tailscale*, *Auto Direct*, *On-Demand*), Copy/Paste Invite, live peer table + transport path (`Direct` / `Direct P2P` / `Relayed`) + RTT, automatic virtual cable link-pulse + manual **Replug Cable**, Lock Room, Kick, and Stop Hub.
* **VM Snapshots, CoW Overlays, Input & UX Improvements:**
  * Full VM snapshot save/load (`--snapshot-load`, `--snapshot-save-at`, `--run-ms`) and RAM-backed copy-on-write disk overlays (`--snapshot-overlay`). Saving a snapshot keeps normal `.vhd` disk writes persistent, while loading a snapshot or launching with `--snapshot-overlay` protects disk images in RAM (indicated in the window title bar).
  * Configurable **PS/2 mouse 200 Hz** polling rate for smooth FPS aiming without bus-mouse IRQ overhead, plus instant native clipboard screenshots on Windows.
  * Built-in **Tools → Performance Profile…** (and `--perf-capture <secs> [--perf-out <file>]`): zero-overhead-when-idle diagnostics & self-symbolized 1 kHz multi-thread callstack profiler right inside regular `86Box.exe` — captures host CPU/power plan/Large Pages/RDP/renderer/Vulkan status, sanitized VM config, per-second CPU % timeline, Radeon `RADEON PERF(60v)` telemetry, and top symbolized C functions & callstacks into one shareable `.txt` report.
  * Advanced always-on CPU/host sampling (`CPUPROF`/`CPUSAMP`) and per-frame wall-clock delta-time / VSync-gap telemetry (`dt=avg/p95/max ms(vg,h)`) when `RADEON_LOG=1`.

Tested Games (Windows 98 SE, Pentium III 1400 MHz + Radeon 8500 AGP)
--------------------------------------------------------------------

| Game | API | Resolution | Status & Notes |
| --- | --- | --- | --- |
| *Star Wars Jedi Knight: Jedi Academy* | OpenGL | 2048×1536 | Full playthrough completed; ~60 FPS locked with refractive cloak shaders & 100% median CPU rate |
| *Return to Castle Wolfenstein* | OpenGL | 1600×1200 / 2048×1536 | Playable near full speed; multiplayer verified over `86Box-hub` LAN |
| *Need for Speed: Hot Pursuit 2* | Direct3D 8 | 1280×960 / 1600×1200 | Smooth gameplay with cubemap reflections, multi-RT passes, and persistent VRAM vertex buffers |
| *Need for Speed: Underground 2* | Direct3D 9 | 1280×1024 | Playable with R200 PVS 1.1 car/world shaders, CP DMA index streaming, dynamic cubemaps & zero-copy 36B vertex buffers (tip: disable in-game AA when using Light Trails) |
| *Quake II* | OpenGL | 1600×1200 | Full speed; LAN multiplayer verified over `86Box-hub` |

Requirements & Notes
--------------------

* **Host OS & Prebuilt Releases:** Developed and tested primarily on **64-bit Windows (MSYS2 UCRT64)** with a Vulkan-capable GPU. Prebuilt **Windows x64**, **Linux x86_64**, and experimental **Windows ARM64** / **Linux ARM64** binaries are published on the [Releases](https://github.com/xiohexia/86Box-Windows-Gaming/releases) page (ARM64 builds use upstream's ARM64 dynarec + Radeon Vulkan + `86Box-hub` without the x86-64-only JIT passes; macOS is currently unsupported).
* **ROMs:** Standard 86Box ROMs are required from the [86Box ROMs repository](https://github.com/86Box/roms). Copyrighted ATI Radeon VBIOS dumps are **not** included in this repository — place your own dumps under `roms/video/ati_radeon/` matching the exact filenames expected by the implemented cards:
  * **ATI Radeon 7200 PCI (R100)** (`ati_radeon_7200_pci`) / **ATI Radeon 7200 AGP (R100)** (`ati_radeon_7200_agp`):
    * `roms/video/ati_radeon/radeon7200_155-155mhz.VBI`
  * **ATI Radeon 8500 AGP (R200)** (`ati_radeon_8500_agp`):
    * `roms/video/ati_radeon/radeon8500_AIW.VBI` (or `roms/video/ati_radeon/radeon8500.VBI`)
* **Windows Performance Tip:** Granting your Windows account **Lock pages in memory** (`SeLockMemoryPrivilege` in `secpol.msc` → *Local Policies → User Rights Assignment*, then signing out and back in) enables 2 MB Large Pages for the JIT code cache and guest RAM.

Building (MSYS2 UCRT64 on Windows)
----------------------------------

```bash
pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,freetype,sdl3,zlib,zstd,libpng,rtmidi,fluidsynth,libslirp,libsndfile,openal,qt5-static,qt5-translations,vulkan-headers}

cmake --preset regular
cmake --build build/regular -j$(nproc)
```

Outputs:
* `build/regular/src/86Box.exe` — Main emulator
* `build/regular/src/86Box-hub.exe` — Standalone Virtual Layer-2 Ethernet Hub

Upstream 86Box & Licensing
--------------------------

This project is a fork of [86Box](https://github.com/86Box/86Box) and inherits all upstream features, hardware emulation, documentation, and licensing.

86Box is released under the [GNU General Public License, version 2](https://www.gnu.org/licenses/old-licenses/gpl-2.0.html) or later. See [COPYING](COPYING) for full license terms.

For upstream documentation, community links, and official releases, visit the upstream [86Box repository](https://github.com/86Box/86Box) and [86Box documentation](https://86box.readthedocs.io/en/latest/index.html).
