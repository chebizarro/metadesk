# 500 kbit/s large IDR recheck (md-1ujr.51)

On macOS arm64 at `798e92e` (includes `1858d48`/`842b5c0`), ran `MD_ROUTE_LARGE_IDR=1 build/test_host_binding --audio-av-route` three times serially. The current 500 kbit/s fixture uses 32 KiB IDRs and 400-byte deltas, not the older 500-byte deltas. The 1-minute load at run starts was 13.19–17.97.

| Run | Audio blocks delivered / captured | Starved | Reanchors (including startup) | Video shown / offered | Complete video writes | IDRs |
|---|---:|---:|---:|---:|---:|---:|
| 1 | 496/499 | 0 | 4 | 406/600 | 600 | 2 |
| 2 | 496/500 | 0 | 4 | 393/601 | 600 | 3 |
| 3 | 496/500 | 0 | 3 | 402/601 | 600 | 3 |

All three runs failed the opening-anchor-only assertion; run 2 also missed the two-thirds presentation floor. The narrow link's credit starvation was not reproduced, but uninterrupted playout was **not qualified**. A separate diagnostic run also had zero starved blocks but five revisions; two nonstartup pairs occurred around 2.0 and 6.9 s, not at the fixture's periodic IDR offers. The last packets were received 15.4 and 23.5 ms before the first revision in each pair, with no logged source reset or capture gap at those points. That does not identify the callback's reset reason or prove a transport cause. No guard, buffer, or playback implementation was changed for this result.
