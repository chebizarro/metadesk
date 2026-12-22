# Windows ARM64 video START — 2026-12-21

Scope: md-arel / md-84ok.32 / md-ehl9. Native Windows ARM64 VM, console
session 1, isolated `md-rel-video` lane. Direct TCP on loopback over pinned
TLS with throwaway roles, video-only grant and a private relay on the Linux
VM. This does not qualify an external network path, embedded FIPS, physical
GPUs or a signed MSI.

## Finding

The same Windows software `H264 Encoder MFT` was selected in both runs.
On stock MSYS2 FFmpeg, an awake desktop with no helper window produced
**1 captured frame, 0 packets sent, 0 frames decoded** in the new lane.
The earlier stock lane's moving-desktop counters showed **34/24**, **71/61**
and **107/97** frames/sent. Stock also failed the new single-submit MF
assertion. The existing MSI patch gives the H.264 MFT's
`CODECAPI_AVLowLatencyMode` property `VT_BOOL(VARIANT_TRUE)` instead of
`VT_UI4(1)`; setting FFmpeg's low-delay flag and display-remoting scenario
in the caller is not enough with stock FFmpeg.

The lane built the ARM64 MSI-profile FFmpeg from the producer's pinned source
revision and carried patch. Build tools were extracted privately, not
installed into MSYS2. The producer's FFmpeg staging prerequisite check
and runtime exact-codec probe passed: LGPL, H.264 decoder/parser and MF,
AMF and NVENC encoders. The patched MF source hash matched the stage gate.
Only the two lane-local runtime DLLs were substituted for the stock ones;
the stock dependency itself is still buffering. No encoder fallback,
extra submissions or codec flushes were used to start the stream.

## Interactive console

With no visible helper, Windows first reported display power off. The client
received the distinct no-first-frame refusal and exited 1; the host remained
available. After the probe woke the display, a fresh authorized request on
the **same host PID** got **1 frame captured, 1 sent, 1 decoded**. No screen
damage helper was started before this decode. The first decode was **207 ms**
after the client entered stream receive, **1.10 s** after host receipt of the
START request, and **1.59 s** from client request submission (including the
relay and signer round trips). Headless decoding was timed with a lane-only
first-decoded log marker. Production does not wake or hold the display.

A second idle start decoded in **217 ms** from stream receive. Only after
that idle sample, an owned animated window supplied sustained damage and
kept the VM display available. Three consecutive host samples were
**40/40**, **73/73**, **109/109** frames/sent. The client then reported
**110 packets and 110 decoded frames**. These are sampled encoder-to-send
counts, not physical glass-to-glass or rendered-display latency.

## Gates

- Stock native regression comparison: all three named gates failed, including
  the added MF first-submit check and the pre-fix host idle-status check.
- Corrected runtime: **62 passed, 5 skipped, 0 failed** in the Windows native
  Meson suite, including `encode/decode round-trip`, `capture geometry sync`,
  `host_binding` and `client session refusal`. Skips: embedded FIPS, native LAN,
  native output enumeration in SSH/session 0, private-station clipboard,
  and management pipe second local user.
- The first full run had one separate OpenH264 offline-fetch failure: the
  MSYS login shell had reset `TEMP` and `TMP` to `/tmp`, and the secure cache
  rejected an ancestor. The clean run used the lane's native Windows temp
  path; no code, cache security assertion or permissions were relaxed.
- Local FFmpeg and Windows packaging checks: **6 + 2 passed**.

Raw receipts stay in the private VM lanes; they are not part of the branch.

Cleanup: all five lane-owned console scheduled tasks were removed by the
runner and no lane-owned Windows process remained. The private Linux relay
and both throwaway bunkers exited, the relay port was closed, and throwaway
role credentials and key files were removed. No packages, firewall rules,
accounts or services were installed or changed.
