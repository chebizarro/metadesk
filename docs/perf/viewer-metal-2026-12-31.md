# Visible Metal viewer, 2026-12-31

Apple M4 Max, Cocoa/Metal (SDL2-compat 2.32.74), vsync off, dummy audio device. The viewer fixture used the real viewer main loop and a normal renderer build (no `MD_RENDER_HEADLESS_TEST`); only overlay actions and terminal typing were scripted. The window opened on the desktop. All runs used the same fixture host, 1080p synthetic motion at 60 Hz, and a 13 s live audio + PTY hold. The base (`63ae0b6`) was built separately from a Git archive. Use the fixture with `SDL_VIDEODRIVER=cocoa`, `SDL_RENDER_DRIVER=metal`, and `SDL_RENDER_VSYNC=0` instead of its dummy video settings; require the accelerated Metal startup log. Reports use `MD_PERF_REPORT` and measure the SDL present call, not scanout.

A/B interleaves timed TLS receive with a four-packet, ordered reader-thread queue. The reader blocked in receive and on queue capacity, and pushed a registered SDL user event on empty→nonempty and on exit. The SDL thread bounded its waits by the original audio/UI deadlines and did not wait when draining. Decode and presentation stayed on the SDL thread for both variants. P/Q is a second interleave: the archive baseline versus pooling plus colour selection. Q predates the final SDL conversion-mode scoping around draw execution (Metal already uses the mode selected at texture creation).

All times are ms. Interval jitter is the present-interval p95 minus p50. Load is the one-minute load at launch.

| Run | Load | Presents | CPU/frame | Jitter | Capture→present p50 | Capture→present p95 | Decode submit p95 |
|---|---:|---:|---:|---:|---:|---:|---:|
| A1 | 7.96 | 749 | 5.27 | 18.87 | 20.97 | 75.50 | 2.10 |
| B1 | 9.38 | 773 | 5.13 | 18.87 | 25.17 | 75.50 | 2.10 |
| A2 | 9.70 | 786 | 5.95 | 14.68 | 14.68 | 29.36 | 2.62 |
| B2 | 9.84 | 762 | 5.80 | 18.87 | 20.97 | 29.36 | 2.62 |
| A3 | 11.85 | 765 | 5.59 | 18.87 | 18.87 | 25.17 | 2.62 |
| B3 | 11.77 | 763 | 5.43 | 18.87 | 18.87 | 29.36 | 2.36 |
| P1 | 7.09 | 773 | 5.05 | 18.87 | 20.97 | 80.37 | 3.41 |
| Q1 | 6.96 | 776 | 4.84 | 18.87 | 16.78 | 27.26 | 2.36 |
| P2 | 7.91 | 779 | 4.86 | 14.68 | 13.63 | 18.87 | 2.10 |
| Q2 | 8.11 | 734 | 5.21 | 18.87 | 20.97 | 75.50 | 2.36 |
| P3 | 7.35 | 772 | 5.00 | 18.87 | 16.78 | 25.17 | 3.41 |
| Q3 | 7.95 | 788 | 4.72 | 14.68 | 27.26 | 75.50 | 2.10 |

- **Reader:** median CPU/frame 5.59→5.43; median jitter 18.87→18.87; capture→present medians p50 18.87→20.97 and p95 29.36→29.36. Small CPU savings did not translate to latency or jitter gains. Do not ship the reader. Inline decode submit was ≤2.62 ms at p95 in this comparison, vs a 16.67 ms frame budget. The fixture did not establish decode as the pacing bottleneck, so no decode worker was tested.
- **Pooling + colour:** median CPU/frame 5.00→4.84; median jitter 18.87→18.87 with the same 14.68–18.87 spread. Capture→present medians p50 16.78→20.97 and p95 25.17→75.50. The p95 ranges overlap (18.87–80.37 and 27.26–75.50), and paired results vary in direction. All six runs held audio/PTY, without reconnects, at 59.78–59.95 wire fps; this does not establish unchanged capture-to-present timing. Follow-up: `md-1ujr.37`.

## Quiet-machine pool-only A/B (md-1ujr.37)

Integrated revision `ac36cc2` plus the fixture switches, M4 Max/macOS 27.0.1.
Same synthetic 1080p60 motion host, client binary, accelerated Cocoa/Metal
renderer, vsync-off setting, colour metadata and SDL dummy audio on both arms.
Only compressed receive/submit changed: unpooled used `md_stream_recv` then
copied into the decoder packet; pooled used `md_stream_recv_video_ref` and
submitted the referenced buffer. Both arms retained fragment scratch reuse.
No colour-path source was reverted; keeping it identical isolates pooling.
The fixture asserted it got Metal rather than a software renderer.

Repeat serially, taking `uptime` immediately before each run. `UNPOOLED` below
is 1 for unpooled, 0 for pooled; choose a different label per run:

```sh
uptime
MD_PERF_METAL=1 MD_PERF_TRACE_AV_HOLD=1 MD_PERF_UNPOOLED_VIDEO=$UNPOOLED \
  MD_PERF_CASE=1080p-motion MD_PERF_LABEL=$LABEL \
  meson test -C build --benchmark --no-rebuild -j1 'stream performance'
```

| Order | Arm | 1/5/15-min load | Presents | Capture→present p95/p99 ms | Frame interval p95 ms | Decode submit p95 ms |
|---:|---|---|---:|---:|---:|---:|
| 1 | Unpooled 1 | 5.77/5.79/7.39 | 899 | 32.45/32.45 | 16.78 | 2.10 |
| 2 | Pooled 1 | 5.67/5.77/7.35 | 897 | 31.07/31.07 | 18.87 | 2.36 |
| 3 | Pooled 2 | 6.17/5.89/7.36 | 869 | 23.07/23.07 | 18.87 | 3.67 |
| 4 | Unpooled 2 | 5.71/5.80/7.30 | 894 | 35.69/35.69 | 18.87 | 3.93 |
| 5 | Unpooled 3 | 5.22/5.69/7.23 | — | — | — | — |
| 6 | Pooled 3 | 5.78/5.80/7.25 | 891 | 31.46/31.46 | 18.87 | 4.19 |
| 7 | Unpooled 4 | 4.85/5.53/6.99 | 847 | 29.36/37.75 | 33.55 | 5.24 |
| 8 | Pooled 4 | 4.60/5.44/6.93 | 891 | 31.46/31.46 | 20.97 | 5.77 |

Unpooled 3 stopped on `fixture: echo lost`, without a valid latency report.
It remains a failed run; pair 4 supplied an additional matched observation.
The valid pairs (1/2/4) give p95 medians **32.45 → 31.07 ms** with overlapping
ranges (29.36–35.69 vs 23.07–31.46 ms); paired p95 changed in both directions.
Wire delivery was 59.79–60.00 fps and audio/PTY stayed active in all completed
samples. The fixture counted 0–8 initial hold decisions per completed run,
with no scheduled held-frame show/drop and no recorded held resolution of
30 ms or more. Hold rechecks are not distinct frames; a held frame can also be
superseded without a hold-scheduler show/drop decision. Presentation and decode
metrics varied in both arms; there was no recurring 75 ms pooled tail to fix.
This does not attribute the historical combined-change result to colour or any
other single cause. No production viewer change was made.

Viewer-hold and busy-stream guards passed. The separate 720p headless loopback
benchmark passed the 67.11 ms p95 guard (18.87 ms p95, 20.97 ms p99; launch
load 5.75/5.76/7.13). Raw local logs and full `uptime` lines are under
`build-vt/quiet/`.

## Earlier W2 preflight

A quiet interleave isolating pooling from colour metadata was not available on
this shared Mac. No new capture-to-present sample is comparable to the P/Q
series above. The headless stream fixture is not a Metal timing substitute.

The visible Cocoa preflight selected the accelerated Metal renderer at
1920×1080. The standalone `--check-video-colors` probe passed its first IYUV
BT.601 limited case (maximum RGB difference 1) but exited 1 at the following
full-range case (first black bar: CPU/reference 0, GPU 16). The failure also
occurred with stock FFmpeg in the same viewer executable. This preflight uses
synthetic frames and does not exercise compressed pooling or encoder rate
updates; it neither explains the historical timing variance nor verifies all
colour paths on this runtime.

On a quiet Mac, use a normal renderer build and pool-only A/B with identical
colour metadata, audio, and workload. Correlate each capture timestamp across
`src/client/main.c`'s `schedule_decoded_video`, `present_held_video`, ready-frame
replacement, and the SDL present metric. Record hold duration and decisions
(show/drop/replace) so a long tail can be attributed to A/V scheduling, a
missed presentation opportunity, or an earlier stage. Do not treat SDL present
as display scanout. No production viewer code was changed in this lane.

## Compressed receive storage

A separate allocation-count probe instrumented the stream allocation sites and the FFmpeg pool backing allocator, not the whole heap. The baseline counted 2,396 fragment mallocs and 888 assembly mallocs for 888 completed frames. There was additionally one `av_new_packet` payload allocation and copy per decode submission: 14,987,887 bytes. The pooled run counted one fragment scratch allocation and two pool backing allocations for 887 completed frames, with no second compressed copy (14,971,738 bytes avoided). FFmpeg still allocates reference metadata; this is not a claim of zero allocations or zero reassembly copies. The three uninstrumented Q timings delivered 14.95–14.97 MB of compressed video each. The transport test covers old-peer frames, reused tail padding, an assembly surviving a receive timeout, and a retained frame surviving a disconnect and stream destruction.

## Colour-bar readback

Run `SDL_VIDEODRIVER=cocoa SDL_RENDER_DRIVER=metal build/viewer_stream_fixture --check-video-colors`. It compares interior pixels against both the libyuv RGBA conversion and a reference YUV matrix. Metadata changes at fixed dimensions exercise texture reuse. For both NV12 and IYUV, the maximum RGB channel difference on these bars was 1 code for BT.601 limited and full, and 8 for BT.709 limited (libyuv's fixed-point coefficient differs from Metal's; the native samples were within 2 codes of the reference). [SDL2-compat maps its YUV modes to three colour spaces](https://github.com/libsdl-org/sdl2-compat/blob/release-2.32.74/src/sdl2_compat.c), with no full-range BT.709 texture mode, so it uses the matrix-aware RGBA fallback; readback matched that fallback exactly. These are sampled texture values, not a calibrated monitor measurement.
