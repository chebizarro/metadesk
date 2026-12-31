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
requiring the calibration workload at every resolution to sustain 60 fps.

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
