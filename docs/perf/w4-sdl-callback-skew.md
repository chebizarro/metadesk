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
