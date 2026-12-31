# Congestion-gated video pacing — December 31, 2026

macOS synthetic A/V + terminal fixture, three serial pairs alternating
`e1e2614` and `2a62170`, using the same dependencies. One-minute load across
case boundaries was 4.0–10.4. [Per-run measurements](pacer-congestion-2026-12-31.json)
are in execution order and include `uptime` and per-case load. Values below
are medians [min–max] across the three runs on each build.

| Workload | Capture → present p50, ms | Capture → present p95, ms | Host video queue p50 |
|---|---|---|---|
| 720p motion | 268.4 [268.4–297.6] → 27.3 [25.2–33.6] | 285.3 [284.6–297.6] → 27.3 [25.7–33.6] | 234.9 [234.9–251.7] ms → 7.2 [7.2–7.2] µs |
| 1080p motion | 268.4 [251.7–268.4] → 25.2 [25.2–33.6] | 274.4 [268.4–280.6] → 27.0 [25.9–34.3] | 234.9 [218.1–234.9] ms → 7.2 [7.2–7.2] µs |
| 1440p motion | 296.4 [294.8–297.1] → 33.6 [29.4–37.7] | 296.4 [294.8–297.1] → 37.7 [31.5–41.9] | 251.7 [251.7–251.7] ms → 8.2 [8.2–8.2] µs |
| 1080p static | 31.5 [23.1–33.6] → 27.3 [25.2–29.4] | 32.5 [25.2–35.7] → 28.6 [25.2–30.1] | 7.2 [7.2–7.2] µs → 7.2 [7.2–7.2] µs |

The same 67 ms latency guard rejected all three baseline runs and accepted all
three candidate runs. The baseline host, viewer and signer binaries were built
from `e1e2614`; only the benchmark assertion was backported for that check.
All case medians remained about 60 wire fps with zero viewer missing audio
blocks. Median terminal echo p95 at 1080p motion moved from 14.9 to 18.3 ms;
it improved or stayed flat in the other cases.

## Shaped routes

With the new narrow IDR fixture applied to the baseline, the 2 Mbit/s route
showed 0 of 480 offered frames and generated 10 IDRs. The 500 kbit/s route
showed 75 of 480 with 9 IDRs. On the candidate's passing shaped-route run the
same cases showed 400 and 381 frames, with 2 IDRs and 479 received frames each.
The fixture tests reference-chain delivery and presentation, not low latency
during IDR serialization. At 500 kbit/s it still observed 49 starved audio
blocks on the candidate (`md-1ujr.51`).

The passing shaped-route run delivered md-alwg with zero starved blocks and
94.8 ms p95 measured A/V skew. A standalone md-alwg run of the same candidate
also had zero starvation but failed the 100 ms skew assertion at 103.1 ms.
An earlier pacing policy waited for three outstanding audio blocks and did
not protect the first IDR before audio START; that attempt starved five blocks.
The production change keeps the sustained congestion pacing rate at 1×.

The full serial suite also passed the shaped route (zero starved md-alwg
blocks, 95.8 ms p95 skew), the high-RTT route (zero starved blocks), busy stream
with audio and terminal, and the 1 Mbit/s TLS slow link. Suite totals were
164 passed, 7 skipped, and 1 failed. The sole failure was ScreenCaptureKit
live audio (TCC preflight): `no displays found`, followed by `No valid system
PCM`. The isolated test failed identically on `e1e2614`; native live-audio
qualification remains pending in `md-1ujr.52`.
