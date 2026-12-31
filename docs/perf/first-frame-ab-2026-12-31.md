# Loopback first frame (md-1ujr.29)

Three serial A/B/A/B/A/B pairs on macOS arm64, using the 720p-motion busy-stream benchmark, VideoToolbox, SDL dummy drivers, private relay with normal EOSE, and private NIP-5F Unix socket signers. A is `128a429` plus instrumentation; B adds pre-arming for a direct TCP host whose local policy already pinned and armed capture. Each arm uses the same dependencies and fixture. The one-minute loads at the start of each run were A1 9.22, B1 8.92, A2 8.98, B2 10.35, A3 9.42, B3 9.30; other jobs ran on the machine. This is not a native-capture or hardware display measurement.

Run one arm at a time with `MD_PERF_CASE=720p-motion MD_PERF_LABEL=<arm-and-run> meson test -C build --benchmark --no-rebuild -j1 'stream performance'`. The report preserves each process's `timeline_monotonic_ns` and the run's uptime/load. Milestones are first observations, not a correlated trace across retries or different peers. The timestamps are comparable across processes **on the same machine**. REQ measures registration with the pool, not its wire send. Host receive measures arrival into the live DM queue, before decryption; viewer accept receive is after decryption and validation. Accept publish measures dispatch to relay fanout; OK measures successful acknowledgment, not delivery. The host's accept API returns after both TCP accept and TLS; the viewer splits the two.

The [paired samples](first-frame-ab-2026-12-31.json) retain all measured setup milestones relative to viewer entry and both uptime readings per run.

## Waterfall

Median [min–max] milliseconds across the three runs per arm. Some rows overlap and cannot be added (especially host encoder startup in B).

| Interval | Before | After |
|---|---:|---:|
| Host entry → capture start | 56.89 [52.99–65.26] | 53.04 [52.73–53.86] |
| Host capture start → usable frame | 0.51 [0.51–0.62] | 0.54 [0.50–0.56] |
| Host capture ready → signer pubkey | 41.62 [36.57–43.79] | 37.51 [33.77–45.85] |
| Host signer pubkey → REQ registered | 3.33 [2.92–3.79] | 3.02 [2.96–4.13] |
| Host REQ registered → EOSE (includes relay setup) | 91.71 [91.68–93.95] | 91.65 [89.08–94.09] |
| Viewer entry → signer pubkey | 34.17 [34.09–36.88] | 34.28 [33.96–38.14] |
| Viewer REQ registered → relay connected | 2.93 [2.80–3.23] | 3.08 [2.79–4.08] |
| Viewer relay connected → discovery EOSE | 0.67 [0.48–0.69] | 0.65 [0.53–0.68] |
| Viewer EOSE → SDL/window init start | 0.57 [0.50–0.65] | 0.53 [0.51–0.61] |
| Viewer SDL/window and overlay init | 45.79 [43.38–46.87] | 46.38 [45.13–47.36] |
| Viewer request prepare → publish | 155.81 [150.79–156.69] | 156.37 [149.92–159.51] |
| Request publish → positive OK | 0.47 [0.43–0.47] | 0.41 [0.36–0.46] |
| Request publish → host live DM queue | 0.61 [0.56–0.64] | 0.55 [0.54–0.61] |
| Host live DM queue → validated unwrap | 192.87 [183.96–199.50] | 180.91 [178.26–187.81] |
| Host `session_pending` preparation through OK | 214.90 [212.63–224.33] | not sent |
| Host validated unwrap → negotiated policy (includes pending in A) | 214.98 [212.71–224.41] | 0.06 [0.05–0.07] |
| Host encoder init | 174.72 [171.42–217.29] | 180.06 [164.98–206.65] |
| Viewer entry → host encoder ready | 814.48 [813.52–885.70] | 145.58 [129.86–171.84] |
| Negotiated policy → accept prepare | 175.73 [172.53–218.37] | 10.16 [5.38–14.14] |
| Accept prepare → publish | 155.73 [152.92–179.71] | 203.10 [201.41–210.03] |
| Accept publish → positive OK | 0.54 [0.51–0.89] | 0.52 [0.51–0.60] |
| Accept publish → viewer validated accept | 183.41 [180.34–196.84] | 187.26 [179.54–193.11] |
| Viewer TCP connect | 0.15 [0.12–0.21] | 0.16 [0.14–0.19] |
| Viewer TCP connect → pinned TLS ready | 1.07 [1.05–1.36] | 1.09 [1.05–1.14] |
| Viewer TLS ready → bind ACK validated | 61.74 [61.10–64.44] | 61.69 [59.45–62.35] |
| Host bind → first encoded keyframe | 68.05 [67.92–74.75] | 70.35 [68.93–72.33] |
| First encoded keyframe → viewer first video packet | 19.83 [18.58–19.85] | 18.81 [17.90–18.87] |
| First video packet → first decode | 2.47 [2.34–2.84] | 2.88 [2.40–3.32] |
| First decode → first present | 4.70 [4.01–4.90] | 4.24 [4.03–4.54] |
| **Viewer entry → first present** | **1315.93 [1305.30–1423.24]** | **993.61 [960.16–999.78]** |

All six benchmark runs held audio and terminal. Median wire FPS 52.01 → 51.72, max RTT 4 → 2 ms, terminal echo p95 11.4 → 8.2 ms. The calibration benchmark reports FPS without imposing the separate busy-stream guard's FPS threshold.

## Correctness gates

Full macOS suite: 160 passed, 4 failed, 6 skipped. Shaped-route A/V, slow-link TLS, quality policy and encrypted preferences, file transfer, and the screenshot probe passed. The busy-stream FPS guard failed at 51.57 fps (minimum 55), despite holding both audio and terminal. The two co-host failures reported a capability-host desktop lock; AppKit controller actions failed its fixture identity-add assertion. The A/B benchmark and the full correctness suite are separate results. A diagnostic baseline FPS guard and a smoke run after rebuilding the final telemetry-only change both stopped before signaling because the desktop lock was held; the baseline FPS guard outcome remains unknown.

## Interpretation

The 322 ms improvement comes from avoiding the startup notice when capture is already armed for a locally pinned source, and overlapping host listener/encoder setup with viewer startup and signaling. The normal authorized-request loop still rechecks grants and freshness before minting a one-use token. Capture that requires startup/consent, viewer-selected capture, and FIPS paths keep the existing pending/readiness path. No message formats, subscriptions, OK/CLOSED/AUTH processing, TLS pin checks or bind proof checks changed. The Nostr protocol review of the diff found no new smells: Nostr changes only observe existing API/callback boundaries; there are no new waits, filters or publishes.

The 500 ms target was not met. Request preparation, host unwrap, accept preparation, and viewer unwrap together account for about 727 ms in B; relay OKs are sub-ms. Encrypt must precede signing the encrypted seal; the outer wrap must be opened before its inner seal. Those dependencies should not be removed. The measured durations are **not** a lower bound for production: this test launches `access_signer_fixture` per RPC (a separate eight-call pubkey-helper spot check was about 30 ms median, 29–93 ms range). Synchronous host audit signing also shares the signer; CONNECT logging precedes bind in the measured 62 ms interval. The 203 ms accept preparation got slower despite the overall improvement; contention is plausible but not isolated by these marks. Follow-up `md-1ujr.32` tracks comparison against a persistent signer and audit serialization without losing signed records. The remaining ~70 ms from bind to first keyframe is an aggregate, not evidence of an IDR timer; TCP, TLS, decode, and capture warm-up did not explain the original delay.
