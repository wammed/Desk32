# Known Issues — Details


Detailed investigation notes behind the summaries in `README.md`.

## Memory usage keeps growing while playing with the window visible

On Wayland, if you keep playing with the Desk32 window visible, the process memory usage (RSS) grows almost linearly over time. In the development environment, 12 hours of continuous playback measured **+54.8 MB/h** (335.9 MB → 974.3 MB). The process itself remains stable, and no impact on playback or audio (XRUN) was observed under the same conditions. Minimizing the window stops the growth.

### Cause

This is a defect on the rendering platform side, not in Desk32's own code. Investigation found that the main component (about +49.3 MB/h) is response events of `wl_display.sync`, issued by the Qt Wayland EGL integration on every frame, accumulating inside libwayland-client at 216 bytes each without being released (approx. 63.4 frames/sec × 216 bytes). This event queue cannot be operated from the application side, so it cannot be fundamentally fixed in Desk32's code — the handle of the queue in question is not exposed to the application.

### How it was investigated (summary)

1. Reproduced the linear growth of about +54–55 MB/h in 9.8-hour and 12-hour playback tests. The growth was uncorrelated with track changes, and thread and file descriptor counts were stable.
2. Short controlled runs narrowed the cause to rendering with the window displayed: no growth in a minimized idle state, and no change with the entire DSP chain bypassed.
3. Heap profiling with heaptrack identified that 94% of the growth came from a single allocation site inside libwayland-client's `wl_display_read_events` (216 bytes, allocated at frame frequency and not freed until exit). Stack traces also confirmed that Desk32's own code does not appear on this path.
4. Protocol logging with `WAYLAND_DEBUG=client` counted the per-frame events and confirmed that the sync callbacks arrive at 63.42/sec, matching the observed memory growth.

### Impact and workarounds

- The impact is proportional to the time spent playing with the window visible (about +49 MB/h for this issue in the measured environment). It is not a problem for shorter sessions, or when listening with the window minimized.
- It does not occur when started via XWayland (`QT_QPA_PLATFORM=xcb`) (measured 2026-11-14: almost no memory growth over 30 minutes of playback; the Wayland path is a necessary condition for this issue).
- It also does not occur with the Vulkan rendering backend (measured 2026-11-14: almost zero under the same conditions — supporting evidence that the problem lies in the EGL rendering path).
- **Current configuration (decided 2026-11-16, implemented 2026-11-17)**: Desk32's default backend is Vulkan (this issue does not occur). On systems where Vulkan is unavailable, Desk32 falls back to OpenGL; in that case, particularly with the NVIDIA + Wayland combination, this issue may occur, so please be careful during long playback sessions. The xcb startup above is also a workaround when using OpenGL.
- It may be resolved by fixes on the Qt or graphics driver (EGL) side; we will re-check when dependencies are updated.

### Verified environment

- OS: CachyOS, Desktop: COSMIC (Wayland), GPU: NVIDIA (EGL)
- Desk32 build: commit `94960aa` (2026-11-12)
- Other environments (different compositor, GPU, or Qt version) may differ in whether this occurs and how fast memory grows.
