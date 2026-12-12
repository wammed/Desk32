# Desk32 Development History

[English](DEVELOPMENT_HISTORY.md) | [日本語](DEVELOPMENT_HISTORY.ja.md)

The development history of Desk32 (a studio-console-style Hi-Fi player for Linux), from conception to the present. Version numbers are assigned per development milestone, and each section records implementation/decisions, bug fixes, and verification.

- The version numbers (0.1.0 and later) are milestone numbers assigned retrospectively for this document; they are not releases or Git tags from the time. Desk32 is distributed as source code only, with no binary distribution.
- They are a separate axis from the specification versions (v3.7 → v3.8.x → v4.0).
- Dates are JST. Commit hashes are abbreviated. The HEAD at the final implementation check (2026-12-12) is `d35d1cd`.
- Related documents: [Phase 6 Verification Record](PHASE6_VERIFICATION.md), [Completion Criteria Matrix (35 items)](COMPLETION_CRITERIA.md)

## 0.1.0 — Conception and core implementation (2026-11-02 – 11-08)

### Implementation and decisions

- 2026-11-02: Repository initialized (`7e9e6d5`). On 2026-11-04, the technical specification, IP compliance records, and branding assets were added (`614fd29`).
- 2026-11-06: Major design decisions fixed. Comparison playback does not attempt true synchronous playback; instead there are two modes: normal switching (each Deck keeps its position) and comparative switching (seek the target Deck to the current position at millisecond granularity, plus per-Deck offsets) (A-3). Compressor/Limiter/Reverb are built in, and the Limiter is sample-peak based (A-5). The license for original code is MIT as the first choice, and distribution is source code only (A-9). Waveform display is mandatory from the start, the silence ceiling for sample-rate switching is p99 500 ms, and mono/multi-channel, gapless playback, and cue sheets are out of scope (C-1 to C-5).
- 2026-11-07: Decided to abolish the standalone General Player and the panel applet (MPRIS2, dedicated D-Bus IPC, etc.), replacing them with Folder Session (folder continuous audition) as a Reference Deck aid. Artwork is not handled at all (no extraction, display, or caching).
- 2026-11-07: Implementation began. Project initialization (`b35af8b`), audio pipeline / FFmpeg decoder / PipeWire output / logging foundation (`c28b2c1`), External Insert bridge (Phase 3, `1a7b4d2`), and Render engine (Phase 4, atomic rollback and serial numbering, `3a783d2`) were built in one push.
- 2026-11-08: Real-time safety audit responses. Introduction of a lock-free DspParameterMailbox, serialization of DecoderWorker state transitions, a SYS-08 (original-file non-destruction) test suite, enforcement of stereo-only input, Log retention policy implementation, and CI sanitizers (TSan/ASan/LSan).

### Bug fixes

- Render enqueue–dequeue race and worker stop safety (`bcf0f0e`).
- Parameter queue overflow handling and lock-free updates via epoch reclamation (`295e198`).
- Races and memory leaks in DecoderWorker and the Reverb node (`66aa305`); bulk remediation of audit findings P0-21 to P0-29 (`c11aa66`, `889d361`).

### Verification

- CI sanitizers for race/memory checking and an RT latency p99.9 benchmark were established as the verification foundation.

## 0.2.0 — Stabilization and verification foundation (2026-11-09 – 11-17)

### Implementation and decisions

- 2026-11-12: Render panel implemented (`94960aa`). At this point the specification was v3.7 and the completion criteria numbered 34.
- 2026-11-17: Vulkan support with automatic fallback to OpenGL (`b5f148b`). Bit-Perfect status diagnostics (`45c0e6f`).
- Detailed underrun telemetry (`38f7d9f`).

### Bug fixes

- DSP bypass queue desynchronization (`29324ee`); atomic Global Bypass application with applied-state tracking (`7e1a4fa`).
- Prevention of Render album-name overwrite and output-directory collision (`ca65a12`); enforcement of output containment (`f19dee0`); deterministic cancel/drain handling (`eedc92e`).
- Deck EOF/overflow handling: expansion to a multi-slot ring (`986b95b`) and prevention of overwriting unread slots (`abd09e5`).
- TOCTOU race in DecoderWorker (`43f0dd8`).

### Verification

- The R-1 first run (long-duration playback) detected continuous memory growth (+54.1 MB/h). This was later isolated to the OpenGL fallback path only (Qt Wayland EGL integration side); it does not occur with the default Vulkan path, and is documented as a known issue in the README (`95bd8e6`).
- Audio-thread zero-allocation verification strengthened to a 1000-block scale (`8caedc0`).

## 0.3.0 — Shift to the workspace model (2026-11-18 – 11-24)

### Implementation and decisions

- 2026-11-18: A major design shift was decided. The library DB, folder registration, and organization features were abolished in favor of the **dedicated directory (workspace) model**: writes happen only inside a workspace (the SYS-08 spatial boundary: outside = originals unchanged, inside = working copies editable), Render output also goes inside the workspace, everything is read-only when no workspace is open (fail-closed), copy provenance (source path + SHA-256 + timestamp) is recorded, multiple workspaces can be registered and locked (in-app control plus flock exclusion; permissions/ACLs are not changed), and save/rollback (`.desk32/`, content-hash dedup plus copy-on-write lazy evacuation) was adopted.
- WorkspaceManager and metadata handling implemented (`4a1f10f`); TagLib added as a dependency (`aa74119`).
- 2026-11-22: Level Matching decided and implemented (asynchronous BS.1770-4 integrated loudness measurement, monitor-only gain, `a045c47`). Trim (input/output gain) for all 7 DSP types decided and implemented (`dbebba4`, verified on real hardware). Workspace deregistration (with confirmation dialog; files and `.desk32` are not deleted) decided and implemented (`0374547`).
- 2026-11-24: Workspace opening model changed. The startup selection modal was abolished; the app starts with no workspace selected (read-only) and allows registering/opening once later within an unopened session. Switching requires a restart.

### Verification

- The manual test integration sheet was executed and declared PASS per section (2026-11-22). Save/rollback was later re-run with per-item records (see 0.8.0).

## 0.4.0 — Presets and real-hardware stabilization (2026-11-25 – 11-29)

### Implementation and decisions

- 2026-11-26 to 27: Two-layer presets decided and implemented (`54f0264`). Global presets (value-copy snapshots of all 7 DSPs) and per-DSP presets. Bypass state is included only in Global; Trim, Master section, and External Insert are excluded. The built-in set is Unity (reference) plus 5 presets, with all 48 concrete values and parameter definitions recorded in the specification appendix. The UI consolidates all preset operations into a layered popup modal opened by a single switch.
- Meter-side True Peak (4x oversampling) decided and implemented (`ed04df4` and others). Making the Limiter true-peak based is out of scope.
- 2026-11-29: Decided not to adopt whole-app sandboxing. Phase 5 (ingesting a 2-mix from a DAW) stays in the plan, with adoption to be judged after real use. **Phases 0–4 closed.**

### Bug fixes

- Underrun resolved (`efededf5`): the root cause was false-positive decoder_underrun firing because state transitions such as Seek were outside the guard. Underruns have remained at zero on real hardware.
- Six bug fixes (`7414b38` + `dff9271`): HPF/LPF double gating, Reverb Wet/Dry destruction, missing save/restore, Global Bypass vs. Render inconsistency, invisible SYNC OFF state, and a large stack allocation in RenderChain. All re-verified on real hardware.
- External Host BufferMismatch root-caused: the real PipeWire graph was fixed at 48 kHz while Desk32 opened at 192 kHz, inserting a 4:1 resampler. The audio interface was switched to native 192 kHz operation and the code side was fixed (`58827d3`).

### Verification

- G3 manual test: all 67 items completed (2026-11-28, no remaining FAILs).
- Preset manual test completed in full (2026-11-28 to 29). Log recording for rejected presets added (error 5002, `3941fa7`).
- A-2 (Bit-Perfect) closed in full. R-4 (measured silence on unbuffered seek): MP3 44.1 kHz 21–26 ms, MP3 48 kHz 7–24 ms, WAV/FLAC 4–5 ms. Physical loopback round-trip latency confirmed as 2048 frames = 10.67 ms at 192 kHz / quantum 1024.

## 0.5.0 — Format cleanup and export expansion (2026-11-30 – 12-04)

### Implementation and decisions

- **FLAC/ALAC/WavPack** added to Render export formats (decided, implemented, verified on real hardware). The method is post-conversion: write WAV first (32-bit float intermediate), then convert; quantization and dither happen exactly once at conversion; conversion runs inside staging and is committed only on success. Ogg Vorbis export is not adopted. No provenance tags are written. All export formats are clamped to [-1.0, 1.0].
- Supported formats cleaned up (decided, implemented, verified on real hardware): decoding covers FLAC/WAV/AIFF/MP3/Ogg Vorbis/Opus/ALAC/WavPack. AIFF is unified across all paths; AAC (including inside M4A), WMA, and DSD are rejected at the codec level (errors 1006/1007/1008, with the reason shown on screen and recorded in the Log). RF64 switches automatically when the size limit is exceeded (`38e1fa7`).
- Startup logo display adopted (shown on the main monitor for 3 seconds, fading out in the second half).
- Safe Exit implemented (2026-12-04): all exit paths converge on the ShutdownController, a confirmation dialog is mandatory (initial focus on Cancel), and atomic workspace operations are awaited rather than interrupted.

### Bug fixes

- Enumeration exclusion visibility (`8c21820` and others): in both Folder Session and workspace import, excluded files are now shown via log and UI notification, and selecting an empty folder produces an error display.
- Symlink load-failure transparency (`99a0a05`): dedicated error codes (1004/1005) with on-screen display and Log recording.

### Verification

- Phase 6 item 8 (Render quality, reproducibility, safety) PASS (2026-12-03): deterministic reproduction with the same seed even with dither ON, and exact sha256 matches confirmed across builds.

## 0.6.0 — Phase 6 quality assurance (2026-12-05 – 12-07)

Phase 6 is a 17-item quality assurance phase, conducted not as a mere implementation-completion record but as a record including test procedures, measured values, bug fixes, and re-verification. **All 17 items PASS as of 2026-12-07.** See the [Phase 6 Verification Record](PHASE6_VERIFICATION.md) for details.

### Verification (key measurements)

- Long-duration playback (item 1): 18.59 hours monitored, 18.63 hours session uptime, 223 AutoAdvance tracks, **XRUN 0 across the entire run**. Repeated seek 42 times, all Success; Deck switching 54 times, all Success (silence p99 1.11 ms); device switching 5 round trips, all Success.
- Simultaneous DSP use (item 6): across 4 sample rates × 2 quanta, CPU load p99 was 1.50–14.66% of the deadline, with 0 errors.
- External host connect/disconnect/reconnect (item 7): full transition test with Carla + LSP Flanger Stereo. Calibration matched at 2048 frames; no pop noise even on abnormal disconnect (kill -9).
- SYS-08 cross-cutting audit (item 11): zero write paths to sources outside the workspace, 8 original files matched exactly, external modifications are detected only, with no write-back or auto-repair.
- Log long-term operation (item 12): one week of observation, integrity ok and zero orphans, final count 12,318 entries. Both purge criteria (age and count) verified against a synthetic DB.
- Other-environment verification (item 13): all 7 CI jobs (Ubuntu 5 + Fedora + Arch) build and pass CTest. The line that audio paths are unverified in CI is stated explicitly.
- No network communication (item 14): code scan found 0 IP communication APIs; real-hardware observation found 0 inet sockets.
- License ledger and distribution verification (item 15): ledger consistent with the 13 actual direct dependencies, no vendored code/fonts bundled, install scripts added.
- BufferMismatch (3002) retest (item 16): no recurrence; formally closed.
- Safe Exit (item 17): S-01 to S-06 all PASS.

### Found and fixed during Phase 6

- Seek landing accuracy (`01afc0e`): all 71 seeks at 0.0 ms error on re-verification.
- Deck Lock visibility and rejection recording strengthened (error 1046, `0506b86`).
- Five Listening Correction preset bugs (`64679f2` / `ad190f6`).
- Renders with truncated input now fail (new code 4008, `f8f242d`).
- Console noise eliminated: FFmpeg/Qt/PipeWire diagnostics consolidated into the Log (`6303246`).
- Safe Exit Enter-focus bug (`465f165`).
- License ledger inconsistencies, bundled qsb, and measurement data contamination (`2654fca`).

## 0.7.0 — Specification v4.0 formalization (2026-12-08)

### Implementation and decisions

- The specification and implementation plan were **formalized as v4.0** and the canonical versions moved (originals kept unchanged as history). Includes the new Safe Exit chapter (§10.7), the final license wording (original code MIT, third-party ledger reference, dynamic linking, no bundled sources), build floors (Qt 6.8+, TagLib 2.0+, CMake 3.22+), `timestamp_local` in Log export, and full-count filtered export.
- Folder Session end display finalized: bright violet while playing, amber while waiting, and on end a reason-specific message shown for 8 seconds with the frame flashing in the reason's color (complete = green, other endings = red). The current implementation was confirmed as correct on real hardware (`b52afe8` / `91eb445`).

### Verification

- The Phase 6 carryover checklist was closed in full: remaining individual checks of the Listening Correction fixes (all PASS), the two Log export improvements decided/implemented/verified (exact `timestamp_local` match across all 14,451 lines; 1,897 filtered lines exactly matching the same category within the full export, `1797117`), device-switching observation isolation completed, and more.

## 0.8.0 — Public preparation and final polish (2026-12-09 – 12-10)

### Implementation and decisions

- Public documentation prepared and reflected in the repository: README (EN/JA) cross-checked against v4.0 with 3 fixes (explicit ALSA-not-implemented note, new supported-formats section, configuration example added to the Japanese PipeWire note), and new KNOWN_ISSUES detail documents (EN/JA) (`96d0001`). Screenshots were retaken playing rights-clean synthetic demo audio (FFmpeg mathematical synthesis; the generation script is included, `3a7536a`) and replaced (`942b8d1`).
- Carla/LV2 compatibility verification scope organized (verified scope is only the Phase 6 item 7 combination; unverified and out-of-scope areas stated explicitly). Code audit evidence organized showing no acquisition, storage, or transmission of credentials (no applicable code within the scanned scope).
- CURRENT SESSION filter added to the Log tab (`df20f3e`), together with `session_id` backfill for realtime-path log entries so filtering does not miss them.
- UI terminology unification carried out: Save/Checkpoint mixing resolved, Render/Export, External Insert, Compare, Listening Path, DSP toggle labels, removal of specification numbers from the UI, and more (waves 1 and 2). The GEQ bypass toggle keeps the short form `BYP` / `BYP ON` due to width constraints, while PEQ uses `BYPASS` / `BYPASSED` (`7028fd0`, fit confirmed on real hardware).

### Bug fixes

- Deck-switch pop noise root-caused and fixed. There was only a fade-in to the target Deck and no fade-out from the source (normal switching produced roughly one quantum of zeros with hard cuts at both edges); this was changed to a symmetric transition (5 ms fade-out → flip → 5 ms fade-in) (`1da707b`). For Direct Mode rate-crossing switches, renegotiation had been running at near-full gain, so ordering was added to hold at gain 0 before renegotiating (`c828a07`).
- External Insert connect-time rate/buffer checking made effective (`3c87cd9`): the check function was being passed the host-declared values for both arguments (self-reference), so the check never fired and rate-mismatched connections accumulated XRUNs. Mismatches are now rejected with error 3002, with both rates and both buffer sizes recorded in the Log.

### Verification

- Pop noise verified by recording-based quantification: the step ratio at switch points went from a pre-fix median of 45–67 to 1.0 (smooth) in all cases. No step events on Direct Mode rate-crossing switches either, with Log evidence that the hold path fired every time (29 deferred waits, 0 timeouts).
- External Insert checking verified on real hardware: 5 connect/reconnect attempts under mismatch conditions all rejected with no anomaly accumulation; under matched conditions, connection and calibration (2048 frames) were normal.
- The [Completion Criteria Matrix (35 items)](COMPLETION_CRITERIA.md) was finalized and all unresolved items cleared: #22 verified by the credential audit, #10 closed by decision, #13 not applicable, #35 (save/rollback) re-run with per-item records, all 16 items PASS.

## 0.9.0 — Public documentation completed and pop-noise final polish (2026-12-11 to 12-12)

### Implementation and decisions

- The three development-record documents (development history, Phase 6 verification record, completion criteria matrix), EN/JA, were published under `docs/dev/`, with only a discreet link from the README for those interested (`f60a046` / `3589760`). FEATURES and MANUAL (EN/JA) were also published under `docs/` after real-hardware confirmation (including the explicit note that drag & drop onto Decks is not supported) (`02eff27`). Five external-review findings were addressed (stale HEAD notation, distinguishing monitoring time from session uptime in the long-run test, error-code wording, the #35 breakdown, and the #30 evidence), and #30's reservation was cleared by additional real-hardware checks (subfolder exclusion, re-enumeration on restart, stop on next-track move) (`ffd016a`).
- A dark console theme was applied to file/folder dialogs so they match the main UI (`f477629`).
- Three demo videos were added to the README (deck switching and Folder Session / External Insert / DSP, presets, and Render). All audio is synthesized demo material, and the videos are embedded as GitHub attachments rather than binaries in the repository.

### Bug fixes

- Fixed the silent exit of `test_output_device_ui` under TSan CI (`d768cb9`). The root cause: starting a new thread inside a stderr-redirection region let glibc reuse a `pthread_t`, TSan aborted with CHECK failed, and the error output was swallowed by an unread pipe, appearing silent. All CI jobs success, TSan 27/27.
- Pop-noise final polish (`39acf08`): recording-based quantification on real hardware showed the deck-switch artifact was not a hard cut but a roughly 10 ms silence dip, while PEQ/Reverb bypass still had hard cuts. Deck transitions became a 10 ms equal-power overlapping crossfade, DSP bypass was unified to raised-cosine fades with residual-state clearing, and transport actions (Play/Pause/Stop/Seek/track change) gained a 6 ms declick. All items PASS on real-hardware re-measurement.
- Eliminated residual steps on External Insert bypass and Global DSP Bypass disengage (`421fe07`): 192 kHz reproduction tests identified that the UI thread was rewriting the shared bridge directly, breaking RT block boundaries, and that Send/Return appearance fades were missing. On real-hardware re-measurement, steps on Dry engage and Global Bypass disengage fell to or below material level.

### Verification

- Each fix passed the full Release/TSan CTest suite (27/27) and was numerically confirmed on real hardware by cross-checking pw-record recordings against the Log. Where a criterion was stricter than the material's own variation, control measurements (the same metric at unrelated times) were used to separate the two.

## Current state (as of 2026-12-12)

- All unresolved items among the 35 completion criteria are cleared. Phase 6 quality assurance is complete, and the specification and implementation plan are canonical at v4.0. Public documentation (README, KNOWN_ISSUES, FEATURES, MANUAL, development records, demo videos) is complete.
- Development is closed for now and the application enters real-world use. Issues found in operation will be addressed as they arise.
