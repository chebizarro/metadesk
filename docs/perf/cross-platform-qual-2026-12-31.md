# Cross-platform A/V qualification — 2026-12-31

Tested merge `c6bd91bd9e8b9f7e941879af1043b80d2da6cccd` from Git archives in private directories on the shared VMs. The suites were limited to two jobs, with separate one-job guard runs. No interactive desktop or device tests were enabled.

## Build profiles

- **Linux:** Ubuntu 24.04 aarch64, distro FFmpeg/SDL/PipeWire, GTK Manager, tools, client, screenshot, audio, shell, NIP-5F and NIP-46; no embedded FIPS SDK. The older `nostrc-master` SDK lacked `NostrDialPolicy` and the full subscription API. Switched to the already built `nostrc-agentcap-e61df51` tree, matching the repository's SDK pin; no dependency or product source changes were required for the build. Used a private `XDG_RUNTIME_DIR`.
- **Windows:** Windows 11 ARM64 via SSH, MSYS2 CLANGARM64 release build, client/tools, NIP-46, native storage and static embedded FIPS, using the existing `md-rel-final/qualified` SDK and FFmpeg prefix read-only. Shell was disabled (no vterm); `LOCALAPPDATA` and `APPDATA` were private. Plain `meson test` needed no manual DLL copies.

## Windows results

**93 pass, 0 fail, 5 skip** (98 registered). Skipped: opt-in WASAPI loopback, native FIPS LAN, native output enumeration, private-station clipboard text, and second-local-user pipe rejection. This was Session 0, not an interactive DXGI/UIA/WASAPI or ConPTY qualification.

Clipboard files, viewer file transfer and host MCP/stream file adapters each passed the serial rerun. The busy viewer, shaped A/V, high-RTT credit and 1 Mbit/s TLS guards are not registered on Windows; they are not passes or Meson skips.

The FFmpeg runtime guard verified the DLLs loaded beside the executables in the private build directory. `avcodec-63.dll` and `avutil-61.dll` came from `qualified/ffmpeg/install/bin`; `swresample-7.dll` came from `C:/msys64/clangarm64/bin`. `avcodec_license()` reported LGPL 2.1 or later. `avcodec_configuration()` reported an ARM64 mingw32 shared build with autodetect/GPL/nonfree/version3 disabled, H.264 decode/parser and NVENC/AMF/MF encoders, D3D11VA, and no libvpl.

| Loaded DLL | SHA-256 |
|---|---|
| `avcodec-63.dll` | `a4032307696c18b44595a5ffce7ff4d17811638f62b1649bcf93a2804126ba5a` |
| `avutil-61.dll` | `53db3ff5e47ca27beba8dc3e7a3c3074affb34c0b5ccb65455cba72866dfbc42` |
| `swresample-7.dll` | `b57261007be0bc9dfbe7cbd9df0b98fbf01e1cf5aaf1c00a67d521795a9fb56` |

## Linux failure and fix

The original full suite was **165 pass, 1 fail, 5 skip**. The serial rerun was **5 pass, 1 fail**: busy-stream audio/terminal, high-RTT credit, 1 Mbit/s TLS, and both file-transfer loopbacks passed. Both failures were the shaped A/V test's new 60 fps recovery profile. It received 360/360 and 359/361 video frames but presented only 226/360 and 229/361 respectively, below the 75% gate. This was presentation loss, not transport loss.

The fixture's raw TCP proxy let Nagle batching add delay on top of its explicit route schedule; the product stream endpoints already set `TCP_NODELAY`. Commit `9b95fad` sets and checks `TCP_NODELAY` on both proxy legs; it leaves deadlines, frame counts, route parameters and production code unchanged. The single-change Linux comparison presented 348/360 frames and passed, despite the measured SDL disk clock slowing from about 46 kframes/s to 43 kframes/s. No device-rate override was used.

The same shaped A/V test passed on unmodified `4da19df` with the same SDK and Linux build profile, but that revision exercises only the three older cases and cannot run the 60 fps recovery case. The fixture fix is excluded from Windows compilation; the Windows results above are from the original merge.

A fresh archive of `9b95fad` rebuilt with GTK Manager enabled and passed the full Linux suite: **166 pass, 0 fail, 5 skip**. The GTK Hosts idle coalescing and Manager tests, MCP accessibility queries, and AT-SPI native hit adapter passed. The five skips were access session e2e, opt-in Wayland action replies and first-key desktop, and the two embedded/native FIPS tests. This is private-fixture coverage, not a live Wayland desktop or screen-reader qualification.

**All six serial guards passed:** busy viewer audio/terminal (45 s, 57.31 wire fps, 1–3 ms host RTT, 4.0 ms p95 echo), shaped A/V (347/360 frames shown in the recovery profile), high-RTT audio credit, 1 Mbit/s TLS, clipboard files, and viewer file transfer.

## Linux benchmark

[`MD_PERF_LABEL=linux MD_PERF_RUNS=1`](cross-platform-qual-linux-2026-12-31.json) passed at the original merge. This is one sample per workload, not a before/after comparison. One-minute load was 0.21 at the start and 0.59 at the end.

| Workload | Wire fps | Host CPU ms/sent frame | Viewer CPU ms/present | Capture-to-present p95 |
|---|---:|---:|---:|---:|
| 720p motion | 56.85 | 2.98 | 5.76 | 10.49 ms |
| 1080p motion | 58.95 | 5.90 | 6.58 | 16.78 ms |
| 1080p static | 60.01 | 5.59 | 6.43 | 14.68 ms |
| 1440p motion | 59.96 | 10.25 | 7.88 | 25.17 ms |
