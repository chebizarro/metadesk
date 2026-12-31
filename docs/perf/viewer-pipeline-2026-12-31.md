# Viewer pipeline, 2026-12-31

Base: `ab1ce4cc27641386757dead6fc30fe5dbec93a47`, separately built from a Git archive with the same dependencies. macOS synthetic loopback, SDL dummy video/audio with simulated vsync. A five-second sample during 720p found 871 software triangle-blit samples (849 under the main-loop overlay), and 671 main-loop samples under present, mostly in simulated-vsync delay. Receive mostly waited and event polling scarcely registered. These are stack samples, not CPU-time attribution. This fixture does not measure the native renderer.

The attempted sequence was A1/B1/A2/B2/A3/B3. Desktop host-lock contention prevented a complete series. Only A3, B2, B3 produced reports. A3 began at load `9.64 14.66 13.01`; B2 at `9.83 16.09 13.34`; B3 at `10.47 13.94 12.87`. The table uses A3 vs B median (B min–max); only A3/B3 is a complete adjacent pair. All times are milliseconds.

| Case | CPU ms/frame A → B | Capture→present p50 A → B | Capture→present p95 A → B | Interval jitter A → B |
| --- | ---: | ---: | ---: | ---: |
| 720p motion | 9.42 → 9.03 (8.98–9.08) | 23.07 → 13.63 | 25.17 → 17.30 (15.73–18.87) | 0.00 → 15.73 (14.68–16.78) |
| 1080p motion | 14.82 → 9.94 (9.92–9.97) | 20.97 → 16.78 | 41.94 → 23.07 | 18.87 → 16.78 |
| 1440p motion | 12.62 → 11.02 (10.92–11.12) | 33.55 → 22.02 (20.97–23.07) | 37.75 → 30.41 (23.07–37.75) | 6.29 → 17.83 (16.78–18.87) |
| 1080p static | 8.56 → 8.42 (8.37–8.47) | 37.75 → 15.73 | 37.75 → 26.21 (25.17–27.26) | 0.00 → 16.78 |

Values without B ranges had identical B results. Jitter is p95 minus p50; equal buckets can yield zero even on a slow cadence. Jitter did not improve consistently. The 1080p motion A3 viewer presented fewer frames (612 vs 780–783), influencing CPU ms/frame. In B2/B3, conversions matched new presents in all four cases, with 73–159 fewer conversions than decodes. Slice-threading impact was not isolated. The dummy benchmark exercises the RGBA fallback, not GPU YUV conversion. The benchmark binaries preceded the focused hold regression and explicit default-vsync hint; the benchmark already overrides the hint to enable simulated vsync.

The viewer still uses timed TLS receives and periodic UI refresh, not a combined socket/SDL wait. Follow-ups: `md-1ujr.17` for native rendering and readiness/decode-thread evaluation, `md-1ujr.18` for padded receive pooling and packet ownership transfer.
