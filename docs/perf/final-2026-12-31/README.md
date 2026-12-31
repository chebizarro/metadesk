# Final end-to-end stream benchmark — perf/av-streaming vs ab1ce4c

Three interleaved pairs (base, head, base, head, …) on the M4 Max with a
one-minute load of 4.0–4.4. Head is perf/av-streaming after md-1ujr.48
(congestion-gated pacer). Medians from `tests/perf_compare.py`. Histogram
buckets are 1/8 octave, so p50 differences under ~4 ms at these latencies
are within one or two buckets.

| Case | capture→present p95 base → head | first frame | viewer CPU ms/frame | host video_queue p50 |
|---|---|---|---|---|
| 720p motion  | 30.7 → 29.4 ms | 1288 → 222 ms | 13.6 → 9.0 | 7.2 → 7.2 µs |
| 1080p motion | 31.2 → 30.5 ms | 1266 → 228 ms | 9.1 → 9.1  | 7.2 → 7.2 µs |
| 1440p motion | 28.1 → 37.7 ms | 1303 → 205 ms | 11.7 → 10.3 | 7.2 → 8.2 µs |
| 1080p static | 37.7 → 28.9 ms | 1309 → 214 ms | 8.5 → 8.2  | 6.1 → 7.2 µs |

Before md-1ujr.48 the same head measured 268–300 ms capture→present p50
on every motion case (1× target pacing held a ~250 ms standing queue).
Reproduce: see docs/perf/README.md; raw runs are in this directory.
