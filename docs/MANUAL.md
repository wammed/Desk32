# Desk32 User Manual

[English](MANUAL.md) | [日本語](MANUAL.ja.md)

This manual focuses on the main operations (workspace, Render, presets, Safe Exit, Log Tab). For the feature list, see [FEATURES](FEATURES.md).

## 1. Screen layout

- Top bar: logo, tabs (Console / Workspace / Log / Settings), workspace state display, PipeWire state display, and the EXIT switch (Safe Exit) at the far right.
- Console: Reference Decks A–D on the left wing, Main Monitor in the center, Master Control on the right wing, and the Console Operation Panel across the bottom (4 switchable screens: GEQ / PEQ / External Insert / DSP; GEQ at startup).
- Workspace Tab: workspace registration/opening (REGISTERED WORKSPACES), file list and details, import and editing, and save/compare/rollback (SAVES, DIFF & ROLLBACK).
- Log Tab: operation-history search and filtering, detail display, JSONL export.
- Settings: session restore (RESTORE SESSION ON STARTUP, default OFF), SYNC MASTER DSP → RENDER, and more.
- At startup the logo is shown for 3 seconds, fading out in the second half.
- Exit via the EXIT switch (or Ctrl+Q, or closing the window). A confirmation dialog appears with initial focus on Cancel. If an atomic workspace operation is in progress, exit waits for it to complete.

## 2. Deck operation

- Load sources via file selection or from the Workspace Tab. Drag & drop is not supported.
- Play / Pause / Stop / Seek. Deck switching has two modes: normal switching (each Deck keeps its position) and comparative switching (seek the target Deck to the current position, plus per-Deck offset adjustment). A short symmetric fade is applied on switching.
- Deck Lock: protects the entire source context. While locked, source replacement and Folder Session start are not possible (attempts are recorded as rejections); transport remains operable. While locked, the Deck glows crimson red and shows a LOCKED badge.
- Level Match: measures integrated loudness against a reference Deck and aligns monitor volume only. The files themselves are not changed.
- Symlinked files (1004), non-stereo sources (1005), and AAC/WMA/DSD codec files (1006/1007/1008) cannot be loaded; the reason is displayed.

## 3. Using Folder Session

- Targets the folder of the track loaded in the Deck and plays continuously in natural order from the head. The list is fixed at start (snapshot), subfolders are excluded, and restarting re-acquires the list.
- Move back and forth with Next/Previous. Next on the final track ends the session; there is no repeat.
- An unloadable track stops the session rather than being skipped. Unsupported files excluded from enumeration are reported (1043); a folder with no supported sources is an error (1044).
- During a session, the Deck frame color shows state (playing = violet, waiting = amber). On end, a reason-specific message is shown for 8 seconds (complete = green `COMPLETE (END OF FOLDER)`; stop / comparative switch / discard / error = red).
- Engaging Deck Lock ends and discards the session. Comparative switching also releases it. The Stop button and comparative-switch elements show a tooltip to that effect only during a session.

## 4. DSP and preset operation

- Operate via the Console Operation Panel's 4 screens (GEQ / PEQ / External Insert / DSP). Switching screens does not change DSP state, parameters, or playback sound.
- Per-DSP ON/OFF and Trim (Input/Output Gain, ±12 dB each). Trim is not included in presets. The GEQ global bypass is labeled `BYP` / `BYP ON` due to width constraints; PEQ uses `BYPASS` / `BYPASSED`.
- Presets are consolidated into a modal opened by a single switch. A Global preset replaces all 7 DSPs at once (including bypass state); a per-DSP preset replaces only the target DSP. Changing values after applying shows a modified indication. Each DSP's indicator shows its applied state.
- Listening Correction (correction exclusive to the Listening Path) and the Mastering Chain PEQ are separate things. Per-DSP PEQ presets apply only to the Mastering Chain side.
- External Insert: start the external host (e.g. Carla) beforehand, choose the connection target, and connect. At connect time the host and graph rate/buffer are checked; on mismatch the connection is rejected and both values are recorded in the Log (3002). After connecting, run latency calibration to set alignment. If the host disappears, playback continues via fallback to the dry path.

## 5. Render procedure

- Prerequisite: Render cannot start unless a workspace is open (fail-closed). Output goes only inside the workspace.
- There are track-level Render (the Deck's track) and album-level Render (folder specified).
- Job parameters: output format (WAV / FLAC / ALAC / WavPack), output rate, bit depth. Available depths differ by format (FLAC/ALAC are 16/24-bit integer only, WavPack also allows float32, WAV allows 32-bit float).
- With SYNC MASTER DSP → RENDER ON, export uses the current DSP settings. With it OFF, output is always dry and a warning is shown (stale settings are never silently reused).
- Job folders are created with serial-number + timestamp names. On failure/cancel, only that job's outputs are automatically rolled back; existing data is untouched. Truncated input is a failure (4008).
- Large files automatically become RF64. The Render Monitor lets you check the uncorrected path, and generated files can be loaded into a Deck for audition.

## 6. Workspace management

- Registration is possible at any time. Opening is possible once within an unopened session; switching requires a restart. Starting without opening leaves everything read-only.
- Deregistration has a confirmation dialog and removes only the registry entry. Files and `.desk32` are not deleted. Deregistering the open workspace makes that session read-only, and it cannot be reopened.
- Import: copy files/folders in. Provenance (source path, copy timestamp, original SHA-256) is recorded in the Log and metadata. Name collisions never overwrite: identical content is skipped, different content aborts.
- Editing (rename, delete, move, tag editing) is workspace-internal only. Provenance keys are read-only. On tag save, CoW evacuation runs first; if evacuation fails, the original change itself is not performed.
- Creating a save (CREATE SAVE) retains the state at that point as a save point. In SAVES, DIFF & ROLLBACK you can compare saves (Diff A/B), audition them, adopt one (ROLLBACK), and delete them. Before a rollback, the current state is auto-saved.
- Integrity checking is available via VERIFY INTEGRITY. External modification of files is detected and displayed (7010; no auto-repair).

## 7. Reading the Log Tab

- The list shows timestamp, category, operation, target, status, and error code. Status is identifiable by text, not color alone.
- Filtering and search are available. The CURRENT SESSION toggle shows only the current session's logs (combinable with other conditions). Details are shown in OPERATION DETAILS, and parent-child events such as Render are displayed in relation.
- JSONL export supports both all entries and filtered results. Filtered export is exempt from the display limit and outputs all matching entries. Each line includes both UTC and local time (`timestamp_local`).
- The list display count has a limit (default 500; selectable 200/500/1000).
- Date filtering is interpreted against UTC dates (it can differ from the local-time "today" by up to the offset; timestamp display itself includes the local offset).
- The log DB is stored at `${XDG_STATE_HOME:-~/.local/state}/desk32/operation_logs.db`. Operations older than the retention limit (180 days / 300,000 operations) are purged in bulk.

## 8. Main error codes and remedies

| Code | Meaning | Remedy |
|---|---|---|
| 1004 | Cannot load because it is a symlink | Specify the real file directly |
| 1005 | Non-stereo source (mono/multi-channel) is out of scope | Use a stereo source |
| 1006 | AAC codec is out of scope (including AAC inside .m4a) | Use a file converted to another format. ALAC plays |
| 1007 | WMA codec is out of scope | Use a file converted to another format |
| 1008 | DSD codec is out of scope (including DST) | Use a PCM-format file |
| 1043 | Unsupported files were excluded from Folder Session enumeration (warning) | Check the excluded file names in the Log |
| 1044 | The folder has no supported sources at all | Choose a folder with supported-format sources |
| 1046 | Prohibited operation attempted while Deck Lock is engaged | Release the lock before operating |
| 3002 | External Insert connection failure (rate/buffer mismatch, host absent, etc.) | Check both the host-side and graph-side values recorded in the Log. Check PipeWire's actual rate/quantum with `pw-top` (see the README note) |
| 4006/4007 | Album Render enumeration exclusion (warning) / no supported sources | Same as 1043/1044 |
| 4008 | Render input is truncated | Check the input file's integrity |
| 5002 | A preset file was rejected | The reason and file name are recorded in the Log |
| 7010 | External modification inside the workspace detected | Check what was changed externally. No auto-repair is performed |
| 7016/7017 | Workspace import exclusion / no audio | 7016 includes extension/content mismatch (match the file name to the actual format) |

## 9. Troubleshooting

- No sound / unexpected rate: check the actual rate and quantum with `pw-top` (PipeWire's default is a 48 kHz limit; see the PipeWire note in the README).
- External Insert will not connect: the host-side rate/buffer may not match the graph. Check both values in the Log's 3002 record.
- Workspace will not open: an "in use" indication means another process has it open. To switch, restart and choose again.
- Edit buttons are disabled: no workspace is open (read-only), or the target is outside the workspace.
- Render will not start: no workspace open, or output write permission.
- Memory keeps growing: the known issue under Wayland + OpenGL fallback (see [KNOWN_ISSUES](KNOWN_ISSUES.md)). It does not occur with the default Vulkan path.
