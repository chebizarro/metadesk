# Current md-alwg TLS writer cost (md-1ujr.27)

On the shared macOS arm64 machine, alternated branch-point `110b0b5` and the W1 RTT-expiry candidate three times, using `MD_ROUTE_STARVATION=1 build/test_host_binding --audio-av-route` and the same SDK. Each run passed; one-minute start load declined from 10.96 to 9.30. CPU is sampled writer-thread CPU time divided by framed bytes (decimal MB).

| Metric | Branch point median [range] | Candidate median [range] |
|---|---:|---:|
| Writer CPU ms/MB | 14.79 [13.74–16.80] | 15.66 [15.06–16.08] |
| Offered frames not completed | 0 [0–1] | 0 [0–0] |
| Audio capture→playout p95, ms | 136.7 [136.4–138.8] | 136.0 [135.3–138.4] |
| Measured A/V skew p95, ms | 72.5 [71.1–76.3] | 75.0 [72.0–75.2] |

All six runs had zero starved blocks and one startup anchor. Each completed 240 video writes; the viewer received 239–240 frames, but showed only 80–88. That is predominantly presentation loss, not the prior ~49 host writes missing. Three earlier candidate-only samples at start loads 16.37–17.15 measured 25.54 [24.44–25.90] ms/MB, with zero to one offered frames not completed. The CPU ranges overlap in the interleaved comparison, and the change between load bands is larger than the observed A/B delta. No writer CPU improvement is claimed; reprofile on a quiet machine before changing the writer's scheduling path.
