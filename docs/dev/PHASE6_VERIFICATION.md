# Desk32 Phase 6 Verification Record

[English](PHASE6_VERIFICATION.md) | [日本語](PHASE6_VERIFICATION.ja.md)

Phase 6 is Desk32's quality assurance phase, conducted not as a mere implementation-completion record but as a record including test procedures, measured values, bug fixes, and re-verification.

- **Period**: 2026-11-29 (planning) to 2026-12-07 (all items complete); carryover items closed in full on 2026-12-08
- **Scope**: 17 items (the original 16 plus item 17, Safe Exit, added 2026-12-04)
- **Result**: **All 17 items PASS**
- **Method**: per item, "procedure decided (approved) → executed → recorded → judged". Builds were not frozen; the starting HEAD was recorded and the build used for each case was kept. Reported values and measured values are recorded separately. The discipline that **when a bug appears, the item is suspended and the fix goes first** was applied throughout.
- Related documents: [Development History](DEVELOPMENT_HISTORY.md) (0.6.0 corresponds to this phase), [Completion Criteria Matrix (35 items)](COMPLETION_CRITERIA.md) (completion criteria mapped to Phase 6 items use this record as their QA basis)

## Timeline

| Date | Event |
|---|---|
| 2026-11-29 | Phase 6 plan created (16 items). Started as the final verification phase following the BufferMismatch/192k resolution |
| 2026-11-30 | Observation for item 12 (Log Tab long-term operation) started (baseline 6,614 entries), accumulating logs in parallel with other items |
| 2026-12-03 | Item 8 (Render quality) executed, PASS. A DSP statistics bug found en route → fixed in `7619246` → re-run and cross-checked |
| 2026-12-04 | Safe Exit added as item 17 |
| 2026-12-05 | Concentrated execution day. Items 17, 9, 10, 3, 4, 5, 16, 7, 2 completed. Handled en route: five LC preset bugs (item 3 suspended for fixes `64679f2` / `ad190f6`), seek landing accuracy bug (item 2 suspended for fix `01afc0e`; all 71 seeks at 0.0 ms error on re-verification), Deck Lock visibility (`0506b86`), truncated-input Render handling (fail by design decision, new code 4008, fix `f8f242d`), console noise elimination (`6303246`) |
| 2026-12-06 | Items 6, 11, 14, 13, 15 completed. In item 15 the license ledger was refreshed to v1.2.0, qsb moved to build-time generation, and Heaptrack data removed (`2654fca`, all 7 CI jobs green). Item 1 R1 (long-duration playback) started that night |
| 2026-12-07 | R1 finished (18.63 hours session uptime) → R2, R3, R4 executed the same day, completing item 1. Item 12 A (on-the-spot checks), B (purge tests), and C (write-failure tests) executed, **completing all Phase 6 items** |
| 2026-12-08 | Carryover checklist closed in full (see below) |

## Results by item

| # | Item | Result and key points |
|---|---|---|
| 1 | Long-duration playback, repeated seek, Deck switching, device switching | PASS. R1: 18.59 hours monitored, 18.63 hours session uptime, XRUN 0 across the entire monitored run (both reported and measured values), memory not judged as continuously growing. R2: 42 seeks, all Success. R3: 54 Deck switches, silence p99 1.11 ms (criterion 500 ms). R4: 5 round trips with SB Play! 3, pw-top ERR 0 (a momentary dropout on the first switch only, recorded as an observation) |
| 2 | Independent operation of 4 Decks | PASS. Two issues found en route (seek landing accuracy, Deck Lock visibility), fixed and re-verified |
| 3 | Preventing LC leakage into Render | PASS. Five LC preset bugs fixed first. Render immediately after applying LC matched the dry render exactly by sha256 |
| 4 | Volume independence | PASS. Render PCM matched the reference exactly by sha256 under all volume/Mute/DIM conditions |
| 5 | Render Monitor Tap consistency | PASS. Spectral statistics within 0.5 dB across all bands |
| 6 | CPU, latency, and stability under simultaneous DSP use | PASS. Under all conditions (4 sample rates × 2 quanta), BUSY p99 was 1.50–14.66% of the deadline, ERR 0 |
| 7 | External host connect/disconnect/reconnect | PASS. Carla + LSP; no pop noise even on abnormal disconnect (kill -9); calibration matched at 2048 frames |
| 8 | Render quality, reproducibility, safety | PASS. Deterministic reproduction with the same seed even with dither ON; exact sha256 matches confirmed across builds |
| 9 | Album Render rollback | PASS. On failure/cancel, no staging remains and existing data is protected |
| 10 | Serial numbering, timestamps, collision prevention | PASS. Numbers are never reused and are consumed even on failure/cancel (D-2 conformance) |
| 11 | SYS-08 cross-cutting audit | PASS. Code inventory found 0 write paths outside the workspace; 8 original files matched exactly; external modifications are detected only, with no write-back |
| 12 | Log Tab long-term operation | PASS. One week of observation, 17 snapshots all integrity ok with 0 orphans (6,614 → 12,318 entries). Search/export/parent-child display, both purge criteria, and audio non-interference under write failure confirmed |
| 13 | Other-environment verification | PASS. Fedora/Arch added to CI; all 7 jobs (Ubuntu 5 + Fedora + Arch) build and pass CTest. The line that audio paths are unverified in CI is stated explicitly |
| 14 | No network communication | PASS. Code scan found 0 IP communication APIs; real-hardware observation found 0 inet sockets |
| 15 | License ledger and distribution verification | PASS. Ledger v1.2.0 consistent with the 13 actual dependencies. qsb generated at build time, Heaptrack data removed, install scripts added |
| 16 | BufferMismatch (3002) retest | PASS. No recurrence (last occurrence remains 2026-11-28); the 3002 issue is formally closed |
| 17 | Safe Exit | PASS. All exit paths converge on the ShutdownController. S-01 to S-06 all PASS (an Enter-focus bug found en route and fixed in `465f165`) |

## Found and fixed during Phase 6

- Seek landing accuracy: post-landing discard implemented (`01afc0e`). All 71 seeks at 0.0 ms error on re-verification
- Deck Lock visibility and rejection recording: crimson glow + LOCKED badge + error 1046 (`0506b86`)
- Five LC preset bugs (`64679f2` / `ad190f6`)
- DSP statistics now aggregated after clamping (`7619246`; audio unchanged)
- Renders with truncated input now fail (new code 4008, `f8f242d`)
- Console noise eliminated: diagnostics consolidated into the Log (1047/9002/2006, `6303246`)
- Safe Exit Enter focus (`465f165`)
- License ledger inconsistencies, bundled qsb, and Heaptrack measurement data contamination (`2654fca`)

## Results in numbers

- Long-duration playback: 18.59 hours monitored, 18.63 hours session uptime, XRUN 0 across the entire monitored run, 223 AutoAdvance tracks
- Deck-switch silence p99 1.11 ms (criterion 500 ms)
- Even with all DSPs in simultaneous use, BUSY p99 was at most 14.66% of the deadline
- External Insert round-trip latency calibration matched at 2048 frames (10.67 ms @192k) throughout all items
- Log DB maintained integrity ok and 0 orphans while growing from 6,614 to 12,318 entries
- CI green across 3 distributions, all 7 jobs

## Carryover closure (2026-12-08)

The carryover remaining at Phase 6 completion was closed in full on 2026-12-08.

- Remaining individual checks of the LC fixes (rename/delete UI and overwrite save, PRESET combo synchronization, Harman Target fixed values): all PASS
- Item 9 C2 (cancelling a queued job): closed as not executable because the UI does not exist
- Item 5 M3 (optional additional check): executed; no audible difference
- Item 12 C2 (starting with the log directory itself read-only): PASS (all operations normal; no log-failure notification, as designed)
- Stream not moving when switching to GA102/DJ2GO2: isolation completed (the main cause was desktop-side settings/reflection, not a Desk32 bug); observation closed
- Two Log export improvements (`timestamp_local` addition, removing the display limit from filtered export): decided, implemented, and verified (`1797117`)

The next milestone, formalizing the specification and implementation plan as v4.0, was completed on 2026-12-08 ([Development History](DEVELOPMENT_HISTORY.md) 0.7.0).
