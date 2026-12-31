# SDL callback skew qualification (md-1ujr.19)

Run `meson test -C build -j1 'client deterministic audio and A/V playout' -v`.
The fixture calls the production SDL callback with virtual deadlines and 512-frame
buffers, at 47,760, 48,000 and 48,240 frames/s. Each arm delivers all 6,000 encoded
20 ms blocks at nominal cadence over 120 virtual seconds. Short callback counts
exclude the first second; encoded-ring and missing-block counts cover the whole run.

| Device skew | Missing-block decisions (including PLC exhaustion) | Hard overflow skips (blocks) | Short callbacks / zero-fill frames |
|---|---:|---:|---:|
| −0.5% | 0 | 9 | 0 / 0 |
| nominal | 0 | 0 | 0 / 0 |
| +0.5% | 181 | 0 | 25 / 11,238 |

No network packets were dropped. The callback can consume a block before its
arrival on the fast arm; PLC and subsequent rebuffer can amplify the effects.
The slow arm rendered continuously but reclaimed unread slots. The existing
rate matcher is unchanged; md-1ujr.54 tracks these sustained-skew failures.
Zero fill in the application callback is not a native device xrun. This fixture
has no hardware clock or backend xrun counter; native underruns were not measured.

## Sustained clock correction (md-1ujr.54)

The matcher now integrates occupancy error on successfully decoded blocks,
resets its estimate on a playout revision, and bounds the rate correction to
±1%. All three 120-second simulated runs now finish with zero missing blocks,
overflow skips, and short callbacks. The deterministic playout and viewer
video-hold tests passed. This still does not measure native xruns.

Three interleaved runs per arm on macOS: `MD_ROUTE_ENCODED=clean
build/test_host_binding --audio-av-route`. A used the pre-change host-binding
binary and B the rebuilt one. All six passed the clean-route assertions. One-minute
load at the start ranged 14.04–17.58 for A and 13.31–17.05 for B.

| Metric (ms), median [min–max] | A | B |
|---|---:|---:|
| Capture → SDL output p95 | 114.2 [112.6–117.5] | 112.4 [111.6–116.1] |
| Absolute A/V skew at presentation p95 | 42.4 [37.9–45.2] | 40.9 [40.9–43.1] |

Neither p95 median regressed; the spreads overlap.
