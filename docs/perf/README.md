# Streaming performance

Build Metadesk with the host, SDL viewer, audio, shell, and NIP-5F enabled.
From the checkout, with the build directory prepared and compiled:

```sh
MD_PERF_LABEL=before MD_PERF_RUNS=3 meson test -C build --benchmark \
  --no-rebuild -j1 --print-errorlogs 'stream performance'
python3 tests/perf_compare.py docs/perf/baseline-2026-12-30.json \
  --after build/perf-before.json
```

Meson writes `build/perf-<label>.json`. Pass multiple files on either side of
`--after` to pool their raw runs. The delta is after minus before; medians
are computed per metric across runs, not by pooling frame histograms. Run
serially, without other builds or tests; the reports include `uptime` and load
averages. Compare the same machine, dependencies, encoder and workload.

The fixture uses real host/viewer loops, synthetic 60 Hz BGRA capture, a
moving noise patch at 720p/1080p/1440p, and a 1080p case where the patch
changes once per second (frames are still offered at 60 Hz). SDL uses its
dummy video and audio drivers, with simulated vsync. Each case holds the
live audio + terminal session for 13 seconds after setup; the ordinary
busy-stream guard still runs separately at its original resolution and duration.
The benchmark checks the decoded resolution and reports wire FPS rather than
requiring the calibration workload at every resolution to sustain 60 fps. The
720p motion case also requires at least 100 capture-to-present samples and a p95
no higher than the histogram bucket ending at about 67 ms. To run just that
latency guard, set `MD_PERF_CASE=720p-motion`.

## What the numbers mean

- Set `MD_PERF_REPORT=/absolute/path.json` separately for each process. Reports
  are written on normal shutdown (including the application's graceful
  SIGTERM path), not from a signal handler. Use distinct paths. With the
  switch off there are no timing clock reads or histogram writes.
- Stage values are elapsed nanoseconds, not per-stage CPU. Fixed logarithmic
  buckets report nearest-rank percentile bucket upper bounds (clamped to the
  exact max); count and max are exact. Receive times the successful
  video-returning call, including its wait, not prior timed-out calls. Native
  acquire includes waiting for a successful frame; scale includes no-op scale
  calls; queue covers enqueue to dequeue; send covers successful socket writes
  for video. Encode begins after the input colour conversion and follows the
  codec PTS to packet output. Viewer decode separates codec submit and
  successful frame retrieval from colour conversion and texture upload.
- Present measures the SDL call for newly presented video, not repeated
  redraws or physical scanout. Frame-interval jitter is p95 minus p50
  between new video presents. Capture-to-present uses the existing A/V sync
  timestamp, which is available only while the host sends video clock stamps.
  The host and viewer share the capture clock in loopback; **cross-machine
  latency is invalid unless the clocks are related**. The same limitation
  applies to the audio capture-to-playout estimate.
- Audio playout is an estimate (capture stamp vs. enqueue time plus existing
  SDL software queue depth and one device period), not an audible-output
  measurement. Missing blocks count software jitter-buffer misses including
  PLC; this is not a hardware underrun counter. The shaped-route test remains
  the separate guard for A/V skew and playout.
- First frame starts at viewer runtime entry. Reconnect-to-first-frame starts
  at detected connection loss when the viewer can retry. The busy-stream
  fixture connects directly, has no route-fault control, and treats any
  reconnect as a guard failure. A separate reconnect phase would need a
  transport fault and fixture support for restoring the audio/terminal
  session; no reconnect samples are included in this baseline.
- Process CPU is user + system (`getrusage` on macOS/Linux), divided by the
  measured process wall window for CPU %, or by successful video sends/new
  presents for CPU ms/frame. The report window includes startup and
  shutdown; it is not a steady-state-only CPU sample. Synthetic generation,
  live audio, terminal, negotiation and rendering all contribute to CPU.

The reference run used an Apple M4 Max and the VideoToolbox H.264 encoder.
The dummy-device audio playout estimates have sparse coverage in this workload;
inspect the sample counts before comparing percentiles. Zero software missing
blocks does not establish continuous audible output.

The extra spot-check reran the cases with unusual presentation cadence. The
first attempt hit the terminal echo guard; a separate serial repeat passed.
The baseline records both outcomes but retains the original three-run
medians, without replacing samples after looking at the results.

## Live macOS host-video comparison

The BGRA fixture does not exercise native capture. On an unlocked Mac, grant
Screen Recording to both host binaries through System Settings and use the same
display, capture/quality cap, bitrate, FPS, and repeatable desktop motion for both
revisions. Run one capability-enabled host at a time. Use a same-machine viewer
with live audio enabled so capture-to-present uses the shared clock. Set distinct
`MD_PERF_REPORT` paths for host and viewer, gracefully stop both after each
measurement window, and record `uptime` per run. Interleave three baseline and
three candidate runs (A/B/A/B/A/B), with no other local builds or benchmarks.
Set `MD_SCK_NATIVE_NV12=1` for the candidate host: direct VideoToolbox is
opt-in pending all-size latency and live qualification. Check the startup log
for `h264_videotoolbox` and the negotiated dimensions;
use matching capture and stream sizes with even dimensions to test the native
pass-through rather than the CPU scaler. Repeat at 720p, 1080p, 1440p and 1366×768
and take a screenshot (full frame and odd-origin crop) while video is active.
Compare host CPU ms per successful send, encode p50/p99 and max, and viewer
capture-to-present p95/p99. The candidate's native pass-through should not
record owner-copy or encode-convert samples for those frames.

The capture path asks for video-range NV12 (420v). The owner retains one latest
surface for damage-idle and screenshot use; screenshots convert on demand and
never get a native handle. The codec receives its own reference. CPU BGRA input
remains supported, and negotiated downscaling uses the CPU NV12 scaler.

### VideoToolbox latency diagnostics

The VideoToolbox FFmpeg backend sets `RealTime` from `realtime=true`, and
`max_b_frames=0` causes it to set `AllowFrameReordering=false`. Metadesk
also sets `AV_CODEC_FLAG_LOW_DELAY`, which that backend uses to request
low-latency rate control. Metadesk sets the FFmpeg framerate; the inspected
backend does not forward it to VideoToolbox's `ExpectedFrameRate` or expose a
`MaxFrameDelayCount` setting. The backend supports `prio_speed` (default
auto); it is not forced here. FFmpeg advertises delay capability for draining;
this does not itself demonstrate a fixed frame queue. On instrumented runs,
capture the host info log and correlate `slow encode` (≥30 ms) with codec PTS
and keyframe status. The histogram includes scheduling/packet retrieval, not just
hardware execution, so neither a first IDR nor rate control can be inferred from
an aggregate maximum.

An encoder-only probe on the M4 Max used three interleaved runs per resolution,
each 120 static frames paced at 60 Hz and 6 Mb/s. It measured from the public
submit call to its tagged callback (so CPU BGRA conversion is included), and
measured CPU separately on the submitting thread. This is **not** the
end-to-end benchmark, and concurrent jobs were active (one-minute load
7.78–8.98). Median [min–max] across runs, in ms:

| Size | Submit → packet p50, BGRA baseline → native | p99, baseline → native | Submit-thread CPU/frame, baseline → native |
|---|---|---|---|
| 720p | 2.90 [2.83–2.92] → 2.67 [2.62–2.71] | 3.49 [3.46–4.15] → 2.90 [2.78–3.25] | 0.36 [0.33–0.37] → 0.10 [0.09–0.11] |
| 1080p | 5.27 [5.25–5.35] → 66.64 [66.58–66.79] | 5.86 [5.78–8.95] → 70.24 [70.22–70.51] | 0.60 [0.59–0.64] → 0.06 [0.05–0.06] |
| 1440p | 8.71 [8.67–8.79] → 7.82 [7.80–7.83] | 9.70 [9.64–10.97] → 8.18 [8.04–9.60] | 1.08 [1.05–1.08] → 0.11 [0.11–0.12] |

The slowest sample in each probe run was the first keyframe, including
baseline spikes of 34–76 ms. This identifies the frame in the probe, not
whether initialization or rate control caused the original streaming spikes.
At 1080p, ordinary interframes were delayed too. Uploading CPU BGRA-derived
NV12 into FFmpeg hardware frames gave the same ~67 ms median, ruling out
ScreenCaptureKit and the screenshot cache in this reproduction. The default
CPU-input VideoToolbox path is unchanged.

### md-1ujr.26: callback trace and direct-session results

On the M4 Max, tracing FFmpeg 9.0.2 at the VT callback and at packet receipt
separated the two delays. At 1920×1080 with no extended rows, the first IDR
callback took 106 ms in one trace; FFmpeg first returned it on submission 3.
Once warmed up, VT callbacks for PTS 60–65 took just 5.7–5.8 ms, but FFmpeg
returned packets three submissions behind, 52–63 ms after their callbacks.
`vtenc_frame` pops at most one queued sample per new input; once startup has
built a backlog, steady-state submissions do not drain it. `AV_CODEC_CAP_DELAY`
and FFmpeg's generic `delay` field are not controls for this queue.

Keeping the visible dimensions at 1920×1080 and adding eight extended bottom
rows changed this trace to same-submission output (callback-to-packet below
0.1 ms). A 1920×1088 surface also avoided the backlog. At 1366×768 the width
alone is not 16-aligned and the unpadded input reproduced the backlog. This
isolates a surface-layout-sensitive startup effect followed by FFmpeg queue
retention, not a steady-state four-frame hardware encode or an SCK effect.
FFmpeg opens native sessions without source pixel-buffer attributes; with CPU
input it creates buffers from VT's pool, which can supply the padding. The
trace does not identify the hardware's internal reason for the startup cost.

The FFmpeg native session read back `RealTime=true`, `AllowFrameReordering=false`,
`MaximizePowerEfficiency=false` and `ExpectedFrameRate=30` despite 60 Hz input.
Setting the expected rate to 60 or explicitly disabling power efficiency did
not remove the queue. This hardware session rejected `MaxFrameDelayCount=0`
and `PrioritizeEncodingSpeedOverQuality=true` (`prio_speed`) with -12900.
Forcing completion through the submitted PTS eliminated the retained queue
without padding; FFmpeg's VT backend exposes no per-frame completion option.

The opt-in now uses direct VT with per-frame completion through that frame's
PTS. The caller still receives Annex B with in-band SPS/PPS on keyframes; VT's
parameter sets and their VUI are not rewritten. `ffprobe` reported the same
video range and unspecified primaries, matrix and transfer for both VT paths
on the synthetic 420v color probe. CPU input on the opt-in session uses its VT
pool; failure to create a direct session falls back to the CPU-input encoder
cascade. SCK format selection, screenshot handling and capture ownership are
unchanged.

[Per-run results](native-vt-2026-12-31.json): three interleaved runs per path
(BGRA, direct native, old FFmpeg native, repeated), 120 synthetic frames each
at 60 Hz/6 Mb/s. One-minute load was 7.92–10.40. Median [min–max], ms:

| Size | BGRA → direct p50 | BGRA → direct p99 | BGRA → direct submit-thread CPU/frame |
|---|---|---|---|
| 1280×720 | 3.07 [2.90–3.15] → 3.11 [3.01–3.12] | 6.18 [5.00–7.13] → 7.36 [6.83–10.33] | 0.630 [0.345–0.666] → 0.245 [0.208–0.254] |
| 1920×1080 | 5.25 [5.21–5.33] → 5.89 [5.86–6.06] | 7.37 [6.25–8.24] → 6.97 [6.59–10.01] | 0.630 [0.608–0.654] → 0.121 [0.118–0.189] |
| 2560×1440 | 8.76 [8.74–8.79] → 8.39 [8.31–8.42] | 11.48 [10.09–12.38] → 10.81 [10.36–13.16] | 1.116 [1.116–1.321] → 0.195 [0.195–0.278] |
| 1366×768 | 3.22 [3.21–3.25] → 3.68 [3.67–3.77] | 6.22 [5.66–7.13] → 4.67 [4.66–5.78] | 0.449 [0.437–0.459] → 0.119 [0.115–0.142] |

Old FFmpeg-native p50 at the two affected sizes was 79.27 [61.32–81.03] ms
(1080p) and 59.66 [59.65–79.67] ms (1366×768). The direct path removes the
multi-frame backlog and reduces submit-thread CPU, but does not beat BGRA at
every size on both percentiles. Leave the default unchanged. Host process CPU
per delivered frame, live capture-to-present and screenshots under active
native capture still need the TCC-approved comparison in md-1ujr.21.
