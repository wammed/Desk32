# Desk32 — Features

[English](FEATURES.md) | [日本語](FEATURES.ja.md)

Only implemented and decided features are listed. For verification records, see the [Phase 6 Verification Record](dev/PHASE6_VERIFICATION.md) and the [Completion Criteria Matrix (35 items)](dev/COMPLETION_CRITERIA.md).

## Playback

- **Reference Decks A–D**: four slots always visible. Decks for source comparison and reference audition, with two switching modes: normal switching (each Deck keeps its position) and comparative switching (seek the target Deck to the current position at millisecond granularity, plus per-Deck offset adjustment). Switching uses a symmetric fade (5 ms out → 5 ms in) to suppress pop noise.
- **Folder Session**: continuous playback of supported sources directly under a single folder, in natural order (Next/Previous, one-track lookahead). An unloadable track stops the session rather than being skipped. Unsupported files excluded from enumeration are reported and recorded with count and file names (1043). During a session the Deck frame color shows state (playing = violet, waiting = amber), and on end a reason-specific message is shown for 8 seconds (complete = green, other endings = red).
- **Deck Lock**: protects the entire loaded source context (including Folder Session). While locked, source replacement and Folder Session start are prohibited (rejections are recorded); transport operations remain allowed.
- **Level Matching**: asynchronous ITU-R BS.1770-4 integrated loudness measurement, applying Δ = clamp(ref − tgt, ±24 dB) as monitor-only gain. Generated-file PCM is not changed.
- **Three Output Paths**: Listening Path / Render Monitor Path / Render (File Output) Path are separated. Listening Correction is exclusive to the Listening Path and never leaks into the Render paths.
- **Direct Mode / Bit-Perfect Verification**: source-following renegotiation (in Direct Mode solo playback) and Bit-Perfect verification display. On rate-crossing switches, gain is held at 0 before renegotiating, suppressing pop noise.
- Sample-rate switching: normal and comparative switching keep the graph rate fixed with high-quality resampling.
- **Supported formats (playback)**: FLAC / WAV / AIFF / MP3 / Ogg Vorbis / Opus / ALAC / WavPack. AAC (including inside M4A), WMA, and DSD are out of scope at the codec level, with the reason displayed and recorded in the Log. Stereo sources only. Artwork is never extracted, displayed, or cached.

## DSP chain

- **7 built-in DSPs**: GEQ (32-band) / PEQ (16 bands per side L/R, fully independent) / HPF / LPF / Compressor / Limiter (sample-peak based) / Reverb. Internal processing is float64.
- **Trim**: Input/Output Gain on all 7 types (±12 dB each, 0.1 dB steps). Outside bypass, not included in presets.
- **External Insert**: connect an external plugin host via PipeWire/JACK (Desk32 itself does not host plugins directly). Includes latency calibration. At connect time, host and graph rate/buffer are checked; a mismatch rejects the connection and records both values in the Log.
- **Backends**: PipeWire preferred. JACK is supported via the PipeWire-JACK compatibility layer (Rate Follow is Unsupported). The ALSA native backend is not implemented (future extension).

## Presets

- **Two layers**: Global presets (snapshots across all 7 DSPs) and per-DSP presets. Bypass ON/OFF is included only in Global. Trim, the Master section, and External Insert are not included.
- **Built-in set**: Unity (reference) plus 5 presets for both Global and per-DSP (Global: Vocal Forward / Orchestra Hall / Big Band / Rock-Pop / Chamber; per-DSP: 5 per DSP type).
- **Applied-state visibility**: each DSP has a preset applied-state indicator. The Global name is retained after per-DSP application, with differences shown as modified (difference from the saved snapshot). Operations are consolidated into a popup modal.

## Render / export

- **Track-level and album-level Render**: creates a serial-number + timestamp job folder inside the workspace. On failure/cancel, only that job's outputs are fully rolled back; existing data is untouched. Truncated input is treated as a failure.
- **Output formats**: WAV (16/24-bit, 32-bit float) / FLAC (16/24-bit) / ALAC (16/24-bit) / WavPack (16/24-bit, float32 allowed). Post-conversion method (32-bit float WAV intermediate → conversion; quantization and dither exactly once at conversion). No provenance tags are written. All formats are clamped to [-1.0, 1.0].
- **RF64**: switches automatically when the classic WAV limit (4,294,967,200 bytes) is exceeded, recorded in the Log.
- **Reproducibility**: identical files from re-rendering under identical conditions were verified in Phase 6 item 8 (dither is also deterministic with the same seed).
- **SYNC OFF** is always an explicit dry output (stale state is never silently reused).
- **Render Monitor / Audition**: monitor the Render result through an uncorrected path, and load generated files into a Deck for audition.

## Workspace (dedicated directory model)

- **Writes only inside the workspace (SYS-08)**: originals outside are read-only and never modified. Audition from outside is possible. When no workspace is open, everything is read-only (fail-closed) and Render does not start.
- **Multiple registrations, one open**: registration is possible at any time; opening is once per session; switching requires a restart. Locking is in-app control plus flock exclusion (permissions/ACLs are not changed). Deregistration removes only the registry entry, leaving files and `.desk32` in place.
- **Import is copy + provenance**: source path, copy timestamp, and original SHA-256 are recorded in the Log and metadata. Name collisions never overwrite. Judgment prioritizes the decoder probe.
- **Save / rollback**: save points are kept in `.desk32/` with content-hash dedup and copy-on-write lazy evacuation. Saves can be compared, auditioned, and adopted (rolled back to).
- **External modification detection**: two-stage, watcher-based early detection plus hash verification at important operations. Detection and evidence only; no auto-repair.

## Log Tab

- All operations recorded structurally in SQLite. Search and filtering (including a CURRENT SESSION filter showing only the current session), JSONL export, and Render parent-child relation display.
- Exports include both UTC and local time (`timestamp_local`). Filtered export is exempt from the display limit and outputs all matching entries.
- Retention is 180 days or 300,000 operations (per root operation; parent and children purged together). Playback history is extracted from the Log for display.
- Log writing is asynchronous and does not block audio processing. No network communication is performed.

## Meters

- In addition to Peak/RMS/Clip display, **True Peak display** (4x oversampling, 65-tap FIR). A True Peak bar and numeric window are placed in the Master section. Reset on playback stop.
- Waveform display (two-layer rendering of peak envelope + true RMS).

## Other

- **Safe Exit**: all exit paths, including the EXIT switch at the far right of the top bar, are unified; exit proceeds safely through a confirmation dialog (initial focus on Cancel). Atomic workspace operations are awaited rather than forcibly interrupted.
- At startup the logo is shown for 3 seconds, fading out in the second half.
- Studio-console UI standardized on WQHD (2560×1440) fullscreen.
