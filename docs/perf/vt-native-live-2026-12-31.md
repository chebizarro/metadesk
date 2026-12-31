# Native NV12 live qualification status (md-1ujr.21)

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
