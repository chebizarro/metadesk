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

## W2 follow-up (md-1ujr.37)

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
