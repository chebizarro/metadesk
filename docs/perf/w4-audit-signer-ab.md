# Controlled audit signer latency (md-1ujr.41)

Three interleaved A/B pairs using the first-frame waterfall method: same macOS arm64 binaries, 720p-motion, private loopback relay, dummy viewer display and audio, persistent NIP-5F worker. A injects no delay; B adds 100 ms only to the host's session-log `sign_event` requests. No production changes or remote-signer measurements. Reproduce with `MD_PERF_CASE=720p-motion MD_PERF_RUNS=1 MD_PERF_LABEL=<arm-pair> MD_PERF_HOST_AUDIT_DELAY_MS=<0-or-100> meson test -C build --benchmark --no-rebuild -j1 'stream performance'`.

| Metric, median [min–max] | A | B |
|---|---:|---:|
| REQUEST service, ms | 0.35 [0.30–0.66] | 105.42 [101.27–105.68] |
| ACCEPT service, ms | 0.19 [0.15–0.34] | 104.24 [103.80–105.32] |
| CONNECT service, ms | 0.16 [0.14–0.27] | 105.09 [103.63–105.30] |
| Host TCP/TLS ready → bind, ms | 0.69 [0.48–1.73] | 105.61 [104.42–105.69] |
| Viewer entry → first present, ms | 392.26 [276.76–796.89] | 526.15 [517.09–619.32] |
| Steady-state capture → present p95, ms | 31.46 [27.26–37.75] | 37.04 [33.55–37.75] |
| One-minute starting load | 15.24 [11.72–17.04] | 17.34 [15.04–18.07] |

All six runs held audio and terminal. First-present pairs (ms) were 796.89/526.15, 392.26/619.32, 276.76/517.09; the shared machine was busy, and the first-present effect is not isolated. The TCP/TLS → bind interval, however, shifts by about the CONNECT service time without overlapping ranges. All runs observed host audit RPCs in REQUEST, ACCEPT, CONNECT, DISCONNECT order; these observations are not evidence for cancellation, signing failure, or durable shutdown semantics of a background queue.

Keep production audit signing synchronous until an ordered, failure-reporting handoff is validated. A background worker sharing the signer may still contend and is not exercised here. The simulation alters only service time inside the private signer fixture, never relay frame handling, waiting, subscription scope or shutdown.
