# Third-Party Licenses Ledger

- **Document Version:** 1.2.0
- **Last Updated:** 2026-12-06
- **Project:** Desk32
- **Desk32 Own License:** MIT License (Primary / Default)
- **Distribution Model:** Source Code Only (No binary redistribution by Desk32 project)

Desk32 does not vendor or bundle third-party source code into this repository. All external runtime libraries are utilized as dynamic system packages (`.so`) provided by users and respective Linux distributions (or header-only system interfaces for compile-time definitions). The tables below document direct third-party dependencies, indirect dependencies, and project-bundled visual assets.

---

## 1. Direct Third-Party Dependencies Ledger

| Package / Component | Minimum Requirement | Verified Versions (CI / Baseline) | Purpose | SPDX License Identifier | Copyright Holders & Upstream URL | Modifications | Linking / Dependency Mode |
|---|---|---|---|---|---|---|---|
| **Qt 6** (`Core`, `Gui`, `Qml`, `Quick`, `QuickControls2`, `Sql`) | `>= 6.8` (CMake `find_package(Qt6 6.8 REQUIRED)`) | `6.10.2` / `6.11.2` / `6.12.1` (CI & CachyOS baseline) | GUI framework, Scene Graph, Vulkan/RHI surface integration, i18n, SQL plugin host | `LGPL-3.0-only OR GPL-3.0-only OR GPL-2.0-only` *(Desk32 relies on `LGPL-3.0-only`)* | The Qt Company & Qt Project contributors<br>https://www.qt.io/ | None (Unmodified) | Dynamic link (`.so` / System package) |
| **libpipewire-0.3** | System package (`pkg-config: libpipewire-0.3`) | `1.6.12` (CachyOS baseline); distro-provided (CI) | Standard audio backend, graph routing, external insert transport | `MIT AND LGPL-2.1-or-later` | Wim Taymans, Red Hat, PipeWire contributors<br>https://pipewire.org/ | None (Unmodified) | Dynamic link (`.so` / System package) |
| **JACK (`libjack`)** | System package (`pkg-config: jack`) | `PipeWire-JACK 1.6.12` (`pkg-config jack: 3.1612.0`, CachyOS baseline); distro `jack2` / `pipewire-jack` (CI) | Pro-audio routing, external host bridge | `LGPL-2.1-or-later` *(PipeWire-JACK: `MIT AND LGPL-2.1-or-later`)* | Stephane Letz, Paul Davis, JACK contributors / PipeWire contributors<br>https://jackaudio.org/ | None (Unmodified) | Dynamic link (`.so` / JACK2 or PipeWire-JACK) |
| **alsa-lib (`libasound`)** | System package (`find_package(ALSA REQUIRED)`) | Distro-provided (verified in CI & CachyOS baseline builds) | Hardware capability query, ALSA direct enumeration | `LGPL-2.1-or-later` | Jaroslav Kysela, ALSA Project contributors<br>https://www.alsa-project.org/ | None (Unmodified) | Dynamic link (`.so` / System package) |
| **SQLite** *(via Qt Sql `QSQLITE` plugin)* | System package (via `Qt6::Sql`) | `3.54.1` (CachyOS baseline); distro-provided (CI) | Operation logs (Log Tab), render sequence persistence | `blessing` (Public Domain) | D. Richard Hipp, SQLite contributors<br>https://www.sqlite.org/ | None (Unmodified) | Dynamic link via Qt Sql `QSQLITE` plugin (`.so` / System package) |
| **FFmpeg** (`libavcodec`, `libavformat`, `libavutil`, `libswresample`) | System packages (`pkg-config: libavcodec`, `libavformat`, `libavutil`, `libswresample`) | `n9.1` (CachyOS baseline: `libavcodec 63.24.100`, `libavformat 63.16.100`, `libavutil 61.19.100`, `libswresample 7.6.100`); distro-provided (CI) | Multi-codec audio decoding & export format conversion | `LGPL-2.1-or-later` *(see Note 1 regarding distro GPL builds)* | FFmpeg team<br>https://ffmpeg.org/ | None (Unmodified) | Dynamic link (`.so` / System package) |
| **libsoxr** | System package (`pkg-config: soxr`) | `0.1.3` (CachyOS baseline); distro-provided (CI) | High-precision multi-rate PCM resampling | `LGPL-2.1-or-later` | Rob Sykes, The SoX Resampler contributors<br>https://sourceforge.net/projects/soxr/ | None (Unmodified) | Dynamic link (`.so` / System package) |
| **TagLib** | `>= 2.0` (enforced via `FATAL_ERROR` in `CMakeLists.txt`) | `2.3.2` (CachyOS baseline); `>= 2.0` (CI) | Audio metadata read/write & provenance tags (`DESK32*` / PropertyMap) | `LGPL-2.1-or-later OR MPL-1.1` | Scott Wheeler, TagLib contributors<br>https://taglib.org/ | None (Unmodified) | Dynamic link (`.so` / System package) |
| **Vulkan Headers** (`Vulkan::Headers`) | System package (`find_package(Vulkan REQUIRED)`) | `1.4.363.0` (CachyOS baseline); distro-provided (CI) | Vulkan API header definitions for Qt RHI / `QVulkanInstance` integration | `Apache-2.0 OR MIT` | Khronos Group contributors<br>https://www.vulkan.org/ | None (Unmodified) | Header-only (`Vulkan::Headers` compile-time interface; runtime Vulkan ICD loaded dynamically by Qt RHI) |

### Notes on Dependencies

1. **FFmpeg Distribution License Variance:** Upstream FFmpeg defaults to `LGPL-2.1-or-later`, but depending on the Linux distribution's build configuration (for example, enabling `--enable-gpl` / `--enable-version3` on Arch Linux / CachyOS vs. `ffmpeg-free` on Fedora), the installed `libav*` shared libraries may be governed by `GPL-2.0-or-later` or `GPL-3.0-only`. Because Desk32 distributes source code only and dynamically links the user's system FFmpeg `.so` packages, compliance aligns with the user's distribution packages.
2. **Qt 6 Build-Time Tools & Test Components:** `CMakeLists.txt` additionally invokes `Qt6::LinguistTools` (for `.ts` → `.qm` translation compilation) and `Qt6::qsb` / `Qt6ShaderToolsTools` (for build-time `.frag` → `.qsb` shader baking), and links `Qt6::Test` strictly for automated unit test executables under `tests/`. None of these build-time tools or test targets introduce extra runtime libraries into the `desk32` application binary.
3. **Indirect Dependencies (Not Directly Linked by Desk32):**
   - `libFLAC` (`BSD-3-Clause`), `libvorbisfile` (`BSD-3-Clause`), and `libopus` (`BSD-3-Clause`) are **indirect dependencies** (internal codec dependencies of FFmpeg; Desk32 does not link directly against them in CMake or C++ code).

---

## 2. Project-Owned & Generated Assets

All non-source assets stored in this repository were created specifically for Desk32. No third-party stock packs, icon sets, or proprietary textures are included.

| Asset Path | Asset Type | Provenance / License | Reference |
|---|---|---|---|
| `images/Desk32-Icon.jpeg`, `images/Desk32-Icon.svg` | Application icon mockup and SVG wrapper | Generated with AI assistance (Google Gemini) for Desk32; project-owned (`MIT License` where copyrightable) | [docs/IP_COMPLIANCE.md](docs/IP_COMPLIANCE.md) |
| `images/Desk32-Banner.jpeg`, `images/Desk32-Blur.png` | Console startup banner and recessed glass blur backdrop | Generated / prepared specifically for Desk32 (`MIT License` where copyrightable) | [docs/IP_COMPLIANCE.md](docs/IP_COMPLIANCE.md) |
| `resources/ui/*.png` (15 files: `brushed_metal_tile.png`, `fader_cap_console.png`, `fader_cap_shadow.png`, `glow_radial_{amber,cyan,red}.png`, `glow_slot_{amber,cyan,red}.png`, `knob_cast_shadow.png`, `knob_metal_base.png`, `knob_metal_cap.png`, `knob_pointer.png`, `panel_shadow_9slice.png`, `screw_hex_dark.png`) | Console hardware UI textures, shadows, and glow sprites | Created specifically for Desk32 (`MIT License`) | Embedded via Qt resources |
| `resources/shaders/panel_surface.frag` | Hardware surface grain & SDF inner-shadow GLSL shader source | Original Desk32 source code (`MIT License`); compiled `.qsb` is generated at build time via `qsb` | `CMakeLists.txt` |

---

## 3. Distribution Model Compliance

1. **Source Code Distribution Policy:**
   - The Desk32 project distributes source code only. It does not distribute precompiled binaries or install packages.
   - Users install dependencies via their respective distribution package managers and build locally.
2. **LGPL Compliance via Dynamic Linking:**
   - All LGPL libraries (Qt 6, PipeWire, JACK, ALSA, FFmpeg, libsoxr, TagLib) are strictly dynamically linked (`.so`), keeping Desk32's MIT-licensed codebase clearly separated and ensuring user replaceability of shared libraries.
3. **Strict No-Vendoring Rule:**
   - No third-party code is vendored or bundled into the repository, ensuring complete freedom from redistribution copyright liabilities.
