<p align="center">
  <img src="images/Desk32-Banner.jpeg" alt="Desk32">
</p>

# Desk32

[English] | [日本語](README.ja.md)

**Desk32** is a studio-console-style music player for Linux, built for careful listening and mastering-style work: comparing sources across four reference decks, processing them with a built-in DSP chain, and rendering the result to file. Everything runs locally — no network communication, no telemetry.

Desk32 is not a DJ tool. It has no beat sync, no crossfader, and no library database.

![Desk32 main console — GEQ](images/screenshot-geq.png)

![Desk32 main console — PEQ](images/screenshot-peq.png)

Demo Videos
All audio in these videos is synthesized demo material generated with FFmpeg
(see docs/gen_5_demos.fish); no third-party recordings are used.
Deck switching and Folder Session — normal and comparative switching between
the four Reference Decks, and continuous folder playback.
https://github.com/user-attachments/assets/ce96e457-c726-4ed8-a74e-b2518075d36b
External Insert — routing through an external LV2 host (Carla + LSP Flanger Stereo)
with latency calibration.
https://github.com/user-attachments/assets/5a8696cc-ee5c-47b8-a13f-e196cd0bda55
DSP, presets, and Render — preset selection, PEQ editing, offline Render,
and Global Bypass comparison.
https://github.com/user-attachments/assets/a622937a-09c7-40b7-9b03-7f31c2e1cbdd

---

## Key Features

- **Reference Decks:** Four always-visible decks (A–D), each with its own transport, seek position, and lock. Switch decks instantly, or jump the incoming deck to the current position for comparison — seek landing is accurate to the millisecond.
- **Folder Session:** Audition a folder from the first track in natural sort order. No playlists, no library database.
- **Built-in DSP Chain:** 32-band graphic EQ, parametric EQ (16 bands per channel, L/R independent), high/low-pass filters, compressor, limiter, and reverb — all processed in 64-bit float, with per-DSP presets and global presets.
- **External Insert:** Route the chain through an external plug-in host (such as Carla) over PipeWire/JACK, with latency calibration.
- **Three Output Paths:** Listening (with listening correction EQ), Render Monitor (audition renders without correction), and Render to file — WAV, FLAC, ALAC, or WavPack, with full rollback if a render fails or is cancelled.
- **Workspace:** Working copies live in a dedicated folder. Files outside it are never modified.
- **Local and Logged:** No network communication, no telemetry, and artwork is never extracted or shown. Every operation is recorded in a local SQLite log with JSONL export, off the audio thread.

## Supported Formats

- **Playback:** FLAC, WAV/PCM, AIFF, MP3, Ogg Vorbis, Opus, ALAC (`.m4a`), WavPack — on every path (deck load, Folder Session, workspace import, render input).
- **Not supported:** AAC (including AAC inside `.m4a` files), WMA, and DSD (`.dsf` / `.dff`) are rejected by codec, with the reason shown on screen and recorded in the log. ALAC in `.m4a` is supported.
- **Render output:** WAV, FLAC, ALAC, WavPack.

---

## Quick Start

Desk32 is distributed as source code only. Get the source first:

```bash
git clone https://github.com/wammed/Desk32.git
cd Desk32
```

The install scripts are the shortest path from there:

| Distribution | Command |
|---|---|
| CachyOS + COSMIC | `./scripts/install-cachyos-cosmic.sh` |
| Arch Linux | `./scripts/install-arch.sh` |
| Ubuntu 26.04+ | `./scripts/install-ubuntu.sh` |
| Fedora 44+ | `./scripts/install-fedora.sh` |

Each script checks and installs the dependencies through your distribution's package manager, so it will prompt for **root privileges (sudo)**. It then builds with CMake + Ninja (Release) and installs to `~/.local` — binary, desktop launcher, and icons. After installation, launch Desk32 from your application launcher or with the `desk32` command.

Useful options (all scripts): `--system` installs **system-wide to `/usr/local`** instead of `~/.local`, `--skip-deps` skips dependency installation, `--with-tests` runs the test suite after building, and `--uninstall` removes everything the script installed.

The CachyOS script is verified on the baseline environment (see below). The Ubuntu and Fedora scripts are provided on a best-effort basis.

### Building manually

Requirements: **Qt ≥ 6.8**, **TagLib ≥ 2.0** (enforced at CMake configure time), **CMake ≥ 3.22**, Ninja, and the libraries listed under Technical Stack.

#### Prerequisites (Arch Linux / CachyOS)

```bash
sudo pacman -S --needed base-devel cmake ninja pkgconf qt6-base qt6-declarative qt6-tools qt6-shadertools \
    pipewire jack2 alsa-lib sqlite flac libvorbis opus ffmpeg libsoxr taglib vulkan-headers vulkan-icd-loader
```

#### Prerequisites (Ubuntu 26.04+ / Fedora 44+)

- **Ubuntu (26.04+ with TagLib ≥ 2.0):** `build-essential cmake ninja-build pkg-config qt6-base-dev qt6-declarative-dev qt6-tools-dev qt6-l10n-tools qt6-shader-baker qt6-shadertools-dev libgl1-mesa-dev libasound2-dev pipewire libpipewire-0.3-dev libjack-jackd2-dev libsoxr-dev libsqlite3-dev libavcodec-dev libavformat-dev libavutil-dev libswresample-dev libtag1-dev ffmpeg`
- **Fedora (44+ with TagLib ≥ 2.0):** `gcc-c++ cmake ninja-build pkgconf-pkg-config qt6-qtbase-devel qt6-qtdeclarative-devel qt6-qttools-devel qt6-qtshadertools-devel mesa-libGL-devel alsa-lib-devel pipewire pipewire-devel pipewire-jack-audio-connection-kit-devel soxr-devel sqlite-devel ffmpeg-free ffmpeg-free-devel taglib-devel vulkan-headers vulkan-loader-devel`

> **Note:** Metadata tagging and discovery require TagLib **2.0 or newer** together with `pkgconf` / `pkg-config` (which provides the `taglib` module metadata during CMake configuration). Older TagLib 1.x packages will fail at CMake configure time.

```bash
cmake --preset default
cmake --build --preset default
ctest --preset default
```

To build with Clang:

```bash
cmake --preset clang-debug
cmake --build --preset clang-debug
ctest --preset clang-debug
```

---

## Technical Stack

- **Language / UI:** C++20, Qt 6 (≥ 6.8; Core, Gui, Qml, Quick, QuickControls2, Sql), Vulkan rendering with OpenGL fallback
- **Audio:** PipeWire (`libpipewire-0.3`); JACK through the PipeWire-JACK compatibility layer (a native ALSA backend is not implemented — future extension)
- **Decoding / conversion:** FFmpeg (`libavcodec`, `libavformat`, `libavutil`, `libswresample`); resampling by libsoxr
- **Metadata:** TagLib (≥ 2.0)
- **Storage:** SQLite 3 (operation log, via Qt Sql)
- **Build:** CMake (≥ 3.22) & Ninja

---

## Verified Environments & Verification Scope

- **Hardware-Verified Environment (Baseline):**
  - OS / DE: **CachyOS + COSMIC Desktop Environment (Wayland)**
  - Audio Routing: **PipeWire 192 kHz**, **Steinberg UR22** (USB Audio)
- **CI-Verified Environments (Build + CTest):**
  - **Ubuntu (`ubuntu-latest`)** — Release, Debug, ASan+LSan, UBSan, TSan
  - **Fedora (`fedora:latest` container)** — Release build + CTest
  - **Arch Linux (`archlinux:latest` container)** — Release build + CTest
  *(Exact OS, Qt, TagLib, and FFmpeg versions for each run are recorded in the GitHub Actions CI job logs.)*
- **Scope Disclaimer for Other Environments:**
  - For CI environments and any Linux environment other than the hardware-verified baseline above, verification covers **source build and automated unit tests (CTest) only**. Live audio routing (real PipeWire/JACK graphs, hardware DAC output, sample-rate switching, etc.) is **unverified** on those environments.

---

### Note: PipeWire sample rate and quantum

Desk32 opens its playback and external-insert streams at the sample rate you configure (up to 192 kHz) and expects the audio graph to follow. On a stock PipeWire installation this is often not what happens:

- By default, PipeWire restricts the graph to 48 kHz (`default.clock.allowed-rates = [ 48000 ]`). A 192 kHz stream is then resampled 4:1 inside PipeWire, and "Direct Mode" cannot be truly direct — the hardware keeps running at 48 kHz.
- Other clients can also raise the graph quantum (period size): a browser requesting a large latency, or a JACK host running with `node.lock-quantum = true`, can lock the graph at a large quantum that Desk32 cannot lower on its own.

If your DAC supports high sample rates and you want it driven natively, allow those rates in a PipeWire drop-in, e.g. `~/.config/pipewire/pipewire.conf.d/10-desk32-192k.conf`:

```
context.properties = {
    default.clock.rate          = 192000
    default.clock.allowed-rates = [ 44100 48000 88200 96000 176400 192000 ]
    default.clock.quantum       = 1024
    default.clock.max-quantum   = 2048
}
```

Then restart the user services (`systemctl --user restart pipewire pipewire-pulse wireplumber`) and check with `pw-top` that your device actually runs at the expected rate and quantum.

Notes:

- `allowed-rates` is a permission list, not a forced rate: a device that does not support a rate simply will not switch to it. Devices keep independent clocks, so this does not affect other outputs (HDMI, Bluetooth, etc.).
- Even at a native high rate, a client can still lock the quantum at a large value. Desk32 handles large quanta in its insert path, but if an external insert behaves unexpectedly, check the actual rate/quantum in `pw-top` first.

---

## Known Issues

- **Memory growth on the OpenGL fallback path (Wayland):** When Desk32 falls back to the OpenGL rendering backend on Wayland, memory usage (RSS) grows roughly linearly while playing with the window visible — measured at +54.8 MB/h in the baseline environment. The cause lies in the Qt Wayland EGL integration, not in Desk32's code, and playback itself is not affected. The default Vulkan backend does not have this issue. Details, investigation notes, and workarounds: [docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md)

---

## Documents

- [Features](docs/FEATURES.md) — list of implemented features
- [User manual](docs/MANUAL.md) — main operations: workspace, Render, presets, Safe Exit, Log Tab
- [Third-party licenses](THIRD-PARTY-LICENSES.md) — license ledger for all dependencies and bundled assets
- [IP compliance notes](docs/IP_COMPLIANCE.md) — provenance and terms for the logo and icon assets
- [Known issues — details](docs/KNOWN_ISSUES.md) — full investigation notes behind the summaries above

---

## Development

Desk32 is a personal hobby project developed through "vibe coding": the design, implementation, and verification were worked out in ongoing consultation with AI assistants — Google Gemini, Meta Muse, and OpenAI ChatGPT — iterating on code and measurements together. Decisions, final checks, and real-hardware validation are the author's own; the AI tools were the collaborators for drafting specifications, writing and reviewing code, and analyzing test results.

For those interested, the development records — development history, Phase 6 verification record, and completion criteria matrix — are kept in [`docs/dev/`](docs/dev/).

---

## License

Desk32's own code is released under the [MIT License](LICENSE). Third-party libraries and bundled assets, with their licenses, are listed in [THIRD-PARTY-LICENSES.md](THIRD-PARTY-LICENSES.md). Desk32 links third-party libraries dynamically and does not bundle their source code.
