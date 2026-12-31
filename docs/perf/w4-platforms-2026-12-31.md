# Wave 4 Windows and Linux qualification

Base: `110b0b5`. Both VMs were shared; no reboot, dependency install, or change to the logged-in desktop was made.

## md-1ujr.8 — DXGI sparse readback: inconclusive

Reviewed `origin/perf/dxgi-dirty` at `354b2a2`. It reads final pixels at move destinations (not old move sources), bounds the number and area of copy commands, seeds the canvas with a full image when switching from mapped staging, and retains full-copy handling for scaled, rotated and overlapping outputs. Its Session 0 harness rebuilt and passed on Windows ARM64, including synthetic layout, pointer and scaler checks; Session 0 has no attached duplication output.

The active console was already running `metadesk-host` in session 1. I did not repaint or take over that desktop, so no new interactive A/B or capture-to-present sample was collected. The earlier 1024×768 run (three interleaved pairs/workload, guest load 5–59%) measured small-patch CPU ms/frame 19.899 → 16.927 and capture-acquire p50 46.137 → 41.943 ms; whole-screen CPU ms/frame 9.731 → 12.931 and acquire p50 46.137 → 46.137 ms. Those are prior bead results with overlapping per-run ranges, not new measurements or presentation latency. The candidate was not cherry-picked. Acceptance still needs an exclusive console slot and interleaved host and viewer `MD_PERF_REPORT` runs for both workloads.

## md-1ujr.36 — D3D11-native MF input: blocked on this VM

The Windows ARM64 VM reports a Red Hat VirtIO GPU DOD display adapter (22.7.38.43). In Session 0 a native probe used `MFTEnumEx` with the H.264 output type and the packaged wrapper's hardware or synchronous flags, plus `SORTANDFILTER`. There were zero hardware encoders and one synchronous encoder, `H264 Encoder MFT`, matching product `hw_encoding=0`. Activating that transform succeeded; `GetUINT32(MF_SA_D3D11_AWARE)` returned `0xc00d36e6` (attribute not found). The same transform accepted system-memory NV12 and H.264 output types at 1280×720/30. No DXGI manager or texture path was enabled on that transform. Packaged FFmpeg already has D3D11 frame submission code, but its presence does not mean this MFT supports it. To qualify native capture-to-encode performance, use an ARM64 system with an H.264 MFT that advertises D3D11 awareness and compare it with the retained CPU path.

## md-1ujr.49 (MF) — native live update demonstrated; wrapper not implemented

The same software H.264 MFT returned `S_OK` for `ICodecAPI::IsSupported(CODECAPI_AVEncCommonMeanBitRate)` and `E_NOTIMPL` for `IsModifiable`. After processing 90 frames, `SetValue(VT_UI4, 1000000)` returned `S_OK`; `GetValue` returned `VT_UI4` and `1000000`. The transform, input/output types and stream were not reopened. No clean-point flag appeared on the first output at or beyond the update PTS, and both runs had three clean points in that segment. This is sample-flag evidence, not an IDR NAL inspection.

Probe recipe: enumerate and activate as above, set CBR and 2 Mbit/s initial mean, negotiate NV12/H.264 1280×720 at 30 fps, begin and start streaming, submit 180 deterministic noisy NV12 frames (neutral chroma, luma from an LCG seeded with 1), and consume `ProcessOutput` after each `ProcessInput`. Skip the property update in the control. Bin outputs by sample PTS, not submission index. Both runs produced 89 samples before the midpoint and 80 after; no EOS drain was performed. The second segment carried 1,455,682 bytes at the unchanged setting and 583,446 bytes with the live update (−59.9%).

This proves rate response on the direct synchronous software MFT, not Metadesk's packaged wrapper. The wrapper still configures the property at open, uses its existing reopen policy, and needs a tested runtime acknowledgment/failure path. Do not interpret absence of `IsModifiable` support as rejection on this MFT, or a successful `SetValue` on this MFT as a guarantee for other transforms.
