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

## md-1ujr.30 (MF / VAAPI / NVENC) — software evidence only

In the direct MFT A/B above, the largest second-segment sample fell from 186,761 to 134,226 bytes; maximum bytes in an aligned 100 ms PTS bin fell from 403,112 to 191,219. Both runs reached 1,395,774 bytes in a first-segment bin. A lower burst after the rate change is not an enforced short-window bound: at 1 Mbit/s, 100 ms of nominal payload is only 12,500 bytes. PTS bins are not on-wire time windows, sample flags do not identify all keyframes, and there was one pair under shared load. No hardware MF MFT or encoding-capable VAAPI device was available on the two shared VMs. The cross-platform qualification brief lists no reachable Spark; the release notes record a prior owner-run Spark session but provide neither current access nor rate/burst results. NVENC was not run. Hardware qualification needs a reachable capable device, the packaged backend, and packet/keyframe and wall-time burst samples.

## md-1ujr.40 — Windows owner-private relay cache

Windows now opens the viewer cache under `%LOCALAPPDATA%/metadesk/relay-discovery` using the existing owner-only, no-link Windows storage helpers. Writers serialize through a byte-range lock and merge signed winners before atomic snapshot replacement. Reads and writes are capped at the same 256 KiB as POSIX, and both platforms use the same cache context, signature/winner admission and live subscription code. If the private directory cannot be opened, discovery uses the existing cold path. This leaves bootstrap versus hint authority, EOSE, AUTH, and wire messages unchanged.

The Windows ARM64 routed-bridge fixture passed cold seeding and warm recovery with silent relay metadata, including a requirement that live relay AUTH still precede warm route use. The fixture isolates `LOCALAPPDATA`; owner-only ACL enforcement is delegated to the production storage helpers, not inferred from emulated POSIX permission bits. The serial rerun also passed encrypted management storage and the host file adapters (which had crashed once during the parallel full run).

## md-1ujr.9 — PipeWire DMA-BUF to VAAPI: blocked by GPU capability

On the shared Linux aarch64 VM, `/dev/dri/renderD128` was openable for read/write as the test user and bound to VirtIO. A direct libva-drm probe opened that node with `O_RDWR`, called `vaGetDisplayDRM` and `vaInitialize` (VA-API 1.20, `virtio_gpu_drv_video.so`, status 0), then called `vaQueryConfigProfiles`. The only advertised profile was `-1` (`VAProfileNone`): no H.264 profile to query for encoding. There were no `/dev/nvidia*` nodes. No DMA-BUF import path or CPU-drop claim is made. Qualification requires a Linux PipeWire session on hardware with H.264 VAAPI encoding and a compatible DMA-BUF format/modifier; a render node alone is insufficient.

## md-1ujr.25 — full GTK Manager builds; desktop presence burst not qualified

The Linux VM already had `libavcodec` development files (`pkg-config` 60.31.102), GTK 4.14.5 and libadwaita 1.5.0. Built `metadesk-manager` in a private checkout against the pinned `nostrc-agentcap-e61df51` SDK with `-Dmanager=true`; no packages were installed. The full suite passed GTK Hosts idle coalescing, `manager-ui`, `manager-access-ui`, `manager-hosts-offline`, the address book scoped relay controller, the private presence recovery fixture and the AT-SPI native hit adapter. The UI tests use a private bus/Xvfb. These checks do not drive a relay presence burst through the real GTK Hosts page while an active screen reader and focused host row are observed. The shared seat was left untouched. This still needs a dedicated desktop fixture with a test address book/account, a controlled presence-producing relay, and screen-reader event capture.
