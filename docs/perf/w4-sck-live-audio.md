# ScreenCaptureKit live-audio preflight (md-1ujr.52)

Passed the unmodified `meson test -C build -j1 'ScreenCaptureKit live audio (TCC preflight)'` on macOS arm64 in 1.85 s. The test binary ran with `--live` and reported `capture_sck: capturing display id:3 at 1920x1080 pixels (1920x1080 points, scale 1.00)`. The machine reported an online MX279 and `launchctl managername` returned `Aqua`; the executing user was the console user. No permissions or display settings were changed. Exit 0 qualifies live PCM in this session, not headless execution or the permissions of another launcher.

For a repeat run, use an active macOS Aqua login with an online display and Screen Recording permission for the launching app or test binary as attributed by TCC. A machine reporting a GPU alone is not sufficient. Do not replace the live test with the fake capture fixture.
