# Native NV12 live qualification (md-1ujr.21)

## Quiet-machine follow-up

M4 Max, macOS 27.0.1, integrated revision `ac36cc2`, packaged FFmpeg
8.1.2. Actual TCC-approved ScreenCaptureKit on the 1920×1080 Aqua display
(display 3), not `--stream-fixture`. The test used `metadesk-host --fps 60
--bitrate 6000000 --encoder h264_videotoolbox` with the private loopback
relay/signers and scripted audio/terminal actions from
`tests/viewer_stream_session.py`. The viewer ran visible, accelerated
Cocoa/Metal with vsync off and SDL dummy audio output; system audio capture
was real. A separate, non-interactive Cocoa window drew a deterministic
moving pattern at 60 Hz. The same host and viewer binaries and scene ran
serially, with no concurrent agents or builds. Only `MD_SCK_NATIVE_NV12=0/1`
changed on the host. Each run held the stream for 13 seconds after setup;
`MD_PERF_REPORT` includes startup and shutdown. CPU is host process CPU time
divided by completed video sends. Capture→present measures the SDL present
call, not physical scanout. Raw local logs and complete `uptime` output are in
`build-vt/quiet/`.

| Order | Input | 1/5/15-min load | Sends | CPU ms/send | Encode p50/p99 ms | Capture→present p95/p99 ms |
|---:|---|---|---:|---:|---:|---:|
| 1 | Default | 5.79/5.90/7.73 | 852 | 1.612 | 5.24/6.29 | 82.00/82.00 |
| 2 | Native | 5.46/5.82/7.66 | 856 | 1.049 | 6.29/7.34 | 78.97/78.97 |
| 3 | Native | 5.14/5.73/7.59 | 860 | 1.003 | 6.29/7.34 | 81.48/81.48 |
| 4 | Default | 4.89/5.64/7.53 | 850 | 1.754 | 5.24/6.29 | 82.23/82.23 |
| 5 | Default | 5.52/5.74/7.53 | 856 | 1.832 | 5.24/6.29 | 81.41/81.41 |
| 6 | Native | 5.93/5.82/7.52 | 858 | 1.013 | 6.29/7.34 | 83.89/83.89 |

Median CPU/send **1.754 → 1.013 ms (−42%)**. Native eliminated all owner-copy
and encoder-conversion samples. Encode p50/p99 increased by about 1.05 ms;
viewer tail ranges overlapped, and the per-pair direction was not consistent.
The equal p95/p99 values reflect the histogram bucket resolution. Wire rate
was 56.94–57.28 fps default and 57.25–57.43 native. All six runs held audio
and PTY open without reconnect; maximum measured RTT was 4 ms.

Every encode logged at least 30 ms was a keyframe. Default had only PTS 0,
46.50–62.63 ms. Native had PTS 0 at 45.52–50.37 ms, plus PTS 860 at 33.85 ms
in the second native sample (near the end of the run). No slow interframe was logged. The earlier
four-frame FFmpeg hardware-upload delay did not reproduce on the direct
native path.

Separately, on the direct native session, a test-only host interposer asked
for `PrioritizeEncodingSpeedOverQuality=true` before
`VTCompressionSessionPrepareToEncodeFrames` and read it back. Off/on
1/5/15-min loads were 5.86/5.81/7.48 and 5.45/5.73/7.42. All three set and
readback attempts returned `-12900` (unsupported); the requested-on run did
not test an enabled speed setting. Both native runs encoded at 6.29/7.34 ms p50/p99. A separate default-BGRA
FFmpeg pair also returned `-12900` on every set/readback attempt (off/on
loads 4.82/5.45/6.91 and 4.44/5.32/6.83; encode p50/p99 5.77/6.82 and
5.24/6.82 ms). Those differences are run variation, not an effect of the
unsupported property. No production option was added.

**Recommendation: keep native NV12 opt-in for now.** It is a clear CPU win on
this display, not a presentation-latency win. This run did not qualify native
pass-through at other display geometries, active screenshots, or the entire
default-change guard matrix. No default was changed.

## Earlier preflight

On the shared M4 Max (macOS 27.0.1), `meson test -C build --no-rebuild -j1
'ScreenCaptureKit live audio (TCC preflight)'` passed (0.98 s). This invocation
found display 3 at 1920×1080 and got a live PCM callback. There was no
`no displays found` failure in this run. The test checks the test process's
authorization, not authorization of both host binaries, and does not submit
native capture surfaces to an encoder.

Blocked on a quiet, matched live session. The shared Mac was running other
lanes, with one-minute load observed between roughly 7 and 17. No matched
host/viewer A/B was run. The VideoToolbox encoder round-trip exercised native
NV12 and a BGRA fallback against the direct session; it was not a live capture
latency measurement. The separate FFmpeg rate-step fixture is BGRA-only and
cannot qualify this bead.

Still needed: the unlocked, TCC-approved host A/B in [the live comparison
procedure](README.md#live-macos-host-video-comparison). Collect host CPU per
successful send, encode p50/p99 and slow PTS/key status, and viewer
capture-to-present p95/p99. Exercise matching native dimensions and screenshots
while capture runs. Test `prio_speed` independently under matched load; do not
infer support or an effect on live capture from the encoder-only evidence.
Native NV12 remains opt-in.
