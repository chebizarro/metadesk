# Optimization pass: A/V streaming first, then the rest of metadesk (2026-12-30)

Branch `perf/av-streaming`, based on `feature/agent-capabilities` at `4da19df`.
Goal: the fastest, smoothest and most reliable remote desktop session we can ship,
then a codebase-wide sweep for the remaining hotspots. External (nostrc) hotspots
are filed as Manifest tasks, not patched here.

## 1. How we measure

The existing busy-stream test already sits at the 60 fps cap (md-rdn7: 35 → 60 wire
fps), so frame rate can no longer show improvement. Every change in this pass must
move at least one of these, measured on the same fixture before and after, or it
does not land:

| Metric | Where | Today |
|---|---|---|
| Capture → present latency, p50/p95/p99 | host capture stamp vs viewer present (loopback shares the monotonic clock) | not measured |
| Frame-interval jitter at present (p95 − p50) | viewer | not measured |
| Host CPU ms per delivered frame (acquire, copy, scale, convert, encode, queue, send) | host | only mean encode time (`src/host/main.c:4719–4765`) |
| Viewer CPU ms per frame (recv, decode, convert, upload, present) | viewer | only mean decode time (`src/client/main.c:3689–3706`) |
| Audio capture → playout p95, A/V skew p95, underruns | existing shaped-route fixture | 250 ms / 100 ms limits (`tests/audio_av_route.c`) |
| Time to first frame and reconnect-to-first-frame | viewer | not measured |
| Process CPU % (user+sys) over the steady-state window | both | not measured |

Guards that must keep passing: the busy-stream test (55–65 fps, RTT < 250 ms,
terminal echo p95 < 250 ms), the shaped-route A/V test, `test_quality`,
`test_client_rates`, `test_audio_playback`, the slow-link test and the full suite.

Instrumentation is a runtime switch, following the repo's existing convention
(`MD_LOG_LEVEL`, `src/core/log.c:20–25`); there's no new build option. With `MD_PERF_REPORT=<path>`,
host and viewer keep fixed-bucket per-stage histograms (no allocation and no
locks on the hot path; per-thread counters) and write a JSON summary on exit.
The cost is zero when unset, apart from one predictable branch per stage.

A Meson `benchmark()` target (it doesn't run under `meson test`) drives the busy-stream
fixture at 1280×720, 1920×1080 and 2560×1440 synthetic content, plus a mostly-static
desktop case, and writes `perf-<label>.json`. The baseline and every optimization's
before/after go in `docs/perf/`.

## 2. Hotspots (static review at 4da19df; ranked by likely impact, to be confirmed by the baseline)

### Host video
1. **Full-frame copy under the capture-owner mutex before the pacer decides**:
   `src/host/capture_owner.c:238–301`. Frames the FPS gate later drops still pay
   a full copy, and so does the scaler (`src/host/main.c:1034–1065`, `src/core/quality.c`).
   Fix: run the pacing decision before the copy/scale, and copy only when a second
   consumer (screenshot) needs the frame after the native buffer is released.
2. **CPU BGRA→NV12 conversion ahead of hardware encoders.** ScreenCaptureKit asks for
   BGRA (`capture_screencapturekit.m:431–432`) and `encode.c:65–105,361–445` converts on the
   CPU even for VideoToolbox; OpenH264 adds NV12→I420. Fix (macOS): request
   `420v` when the encoder is VideoToolbox and hand the IOSurface-backed
   CVPixelBuffer to VT (zero-copy). Screenshots convert on demand.
3. **Windows DXGI full-surface staging readback** on any change
   (`capture_dxgi.cpp:1288–1345`). Fix: copy only the dirty rects into a persistent staging
   texture, or keep the surface on the GPU for the Media Foundation encoder.
4. **Linux DMA-BUF handles discarded** (`capture_owner.c` clears GPU/DMA-BUF
   handles), which forces a CPU copy and then a VAAPI upload. Fix: import the DMA-BUF into VAAPI when
   the formats allow it.
5. **Per-packet allocate and copy of encoded output under `client_mu`**, and
   backpressure-triggered IDRs (`src/host/main.c:286–315,482–499,687–704`).

### Viewer
1. **Decode, CPU colour conversion, upload and present all run on the SDL thread**
   (`src/client/main.c:3426–3480`, `src/core/decode.c:46–68,161–239`). Decode is single
   threaded (`thread_count = 1`, `decode.c:177`), libyuv expands each frame to RGBA, and
   each frame decoded in a drain is uploaded even if a newer one replaces it before present.
   Fix: upload NV12/IYUV textures and convert on the GPU (drop libyuv on the hot path),
   upload only the newest frame per drain, use slice threading (no added frame
   latency), and evaluate a dedicated decode thread.
2. **The A/V hold copies a full RGBA frame and holds at most one** (md-5llq). Fix: a
   small bounded queue of decoded frame references scheduled against the audio clock.
3. **The UI and terminal follow the receive/present cadence** (`main.c:3377–3429`, up to
   16 ms receive waits). Fix: wait on socket readability and the SDL event loop instead of fixed
   receive timeouts. Renderer vsync behaviour should be decided explicitly
   (`render.c:292–295`).
4. Per-packet receive allocation, plus a second compressed copy into the FFmpeg packet
   (`stream.c:1392–1449`, `decode.c:204–227`). Fix: pooled receive buffers and
   `av_packet_from_data` or reusable padded buffers.

### Audio
1. **Audio waits behind an in-flight video write** on one ordered stream
   (`send_queue.c:193–245`, `src/host/main.c:410–497`) (md-alwg). Fix: bound the
   bytes committed to the socket, not just the packets queued (see transport), and split
   large video packets at the writer so that audio and control can interleave between chunks.
2. **Viewer playout is pumped from the render loop**, one 20 ms block per pump
   (`audio_playback.c:170–191`, `main.c:2172–2181`). Fix: decode every block that's ready, keep
   a target device queue, or feed the device from the SDL audio callback.
3. Drift is corrected by skipping whole blocks or by PLC. Fix: small-ratio rate matching.
4. macOS delivers audio on the same serial queue as video (`capture_screencapturekit.m:233–238`).
   Fix: give audio its own sample-handler queue.
5. A concurrent recording runs ahead of live encoding on the single worker
   (`host_audio.c:164–369`). Fix: put live first, and move recording to its own stage.

### Transport and reliability
1. `TCP_NOTSENT_LOWAT` is applied only on Linux (`stream.c:1263`). Darwin supports it too;
   on macOS hosts the fallback just caps SO_SNDBUF.
2. Header and payload go out as two `SSL_write` calls (`stream.c:1219–1224`), which means two TLS records
   and two syscalls per packet. Fix: coalesce into one record (or `writev` in plaintext test mode).
3. The **2 s no-write-progress deadline closes the stream**, and the viewer must then renegotiate over
   Nostr, take a new token, redo TLS and rebind (`stream.c:1223–1258`, `client/main.c:845–865`).
   Fix: make the deadline RTT-aware, shed video (wait for an IDR) before closing, and measure
   reconnect-to-first-frame so the full rejoin gets faster.
4. Adaptive bitrate reacts to averaged RTT on ping ticks (`bitrate_ctrl.c:121–165`), which is
   suspected for md-dnx1 (jitter and blockiness on an Internet path with 50–500 ms RTT). Fix:
   use a queue-delay signal (RTT minus min RTT), VBV sized for low latency, and
   loss recovery with intra refresh or a recovery point rather than full IDR storms.

### External (nostrc), filed in Manifest with label `repo:cascadia/nostrc`
| Task | Pri | Summary |
|---|---|---|
| nostrc-1po9l | P1 | Embedded lwIP stream PCBs keep Nagle on; the only `tcp_nagle_disable` is a temporary bypass at `fipsd/src/ustack/stack.c:658–663`. Small audio/control/echo writes wait for ACKs. |
| nostrc-1old4 | P2 | Expose unsent/in-flight bytes or a not-sent low-water mark on the bridge descriptor. The 64×MSS lwIP send buffer (`fipsd_lwipopts.h:42–50`) is invisible to metadesk's backpressure. |
| nostrc-tbx2a | P3 | Two payload copies per direction in the bridge (`TCP_WRITE_FLAG_COPY` from a heap `ustack_msg`; a `malloc` per receive at `stack.c:358`). |
| nostrc-e5xzv | P3 | Design channel binding so apps can safely skip inner TLS over end-to-end FIPS sessions (media is double-encrypted today). Design only. |

The metadesk side adopts each one behind a version/feature check once nostrc ships it
(tracked in the beads below).

## 3. Work plan

Wave 0 (blocking): **instrumentation and benchmark** (L). Record the baseline on macOS;
Linux and Windows VMs if they're idle.

Wave 1 (parallel, separate worktrees, disjoint file ownership):
- **Host video pipeline** (L): pacer before copy, no copy without a second consumer, encoded-packet
  pooling, then macOS NV12 zero-copy into VideoToolbox. Owns `src/host/capture_owner.c`, the
  capture-worker region of `src/host/main.c`, `src/core/encode*.c`, `capture_screencapturekit.m`
  video output, and `quality.c`.
- **Viewer pipeline** (L): YUV textures and GPU conversion, newest-frame upload, slice threads, held-frame
  queue (md-5llq), event-driven waits, pooled receive buffers on the viewer side. Owns `src/client/main.c`
  video/loop regions, `src/client/render.c`, `src/core/decode.c`.
- **Transport and send scheduling** (L): macOS NOTSENT_LOWAT, one TLS record per packet, byte-budgeted
  committed video, writer-side chunking for audio/control interleave (md-alwg), RTT-aware stall
  handling. Owns `src/core/stream.c`, `src/core/send_queue.c`, the writer region of `src/host/main.c`,
  `src/core/packet.c`.
- **Audio** (M): viewer pump drains everything / callback-fed device, rate-matched drift, a separate
  SCK audio queue, live-before-record. Owns `src/client/audio_playback.c`, `src/host/host_audio.c`,
  `src/host/audio_*.c`.
- **Codebase-wide sweep** (M, report first): non-streaming hotspots (session setup / time to
  first frame, Nostr negotiation, MCP and a11y, management IPC, Manager UIs, startup).
  Findings become their own beads.

Wave 2: **rate control and loss recovery** for md-dnx1 (M), **Windows DXGI dirty-rect readback** (L,
Windows VM), **Linux DMA-BUF → VAAPI** (L, only if the Linux VM has a usable GPU), and metadesk
adoption of the nostrc tasks as they land.

Each bead's acceptance is: before/after JSON in `docs/perf/`, the guards above green, and no
regression in any other metric beyond noise (three runs, compare medians).
