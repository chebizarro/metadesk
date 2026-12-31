# 500 kbit/s large IDR recheck (md-1ujr.51)

On macOS arm64 at `798e92e` (includes `1858d48`/`842b5c0`), ran `MD_ROUTE_LARGE_IDR=1 build/test_host_binding --audio-av-route` three times serially. The current 500 kbit/s fixture uses 32 KiB IDRs and 400-byte deltas, not the older 500-byte deltas. The 1-minute load at run starts was 13.19–17.97.

| Run | Audio blocks delivered / captured | Starved | Reanchors (including startup) | Video shown / offered | Complete video writes | IDRs |
|---|---:|---:|---:|---:|---:|---:|
| 1 | 496/499 | 0 | 4 | 406/600 | 600 | 2 |
| 2 | 496/500 | 0 | 4 | 393/601 | 600 | 3 |
| 3 | 496/500 | 0 | 3 | 402/601 | 600 | 3 |

All three runs failed the opening-anchor-only assertion; run 2 also missed the two-thirds presentation floor. The narrow link's credit starvation was not reproduced, but uninterrupted playout was **not qualified**. A separate diagnostic run also had zero starved blocks but five revisions; two nonstartup pairs occurred around 2.0 and 6.9 s, not at the fixture's periodic IDR offers. The last packets were received 15.4 and 23.5 ms before the first revision in each pair, with no logged source reset or capture gap at those points. That does not identify the callback's reset reason or prove a transport cause. No guard, buffer, or playback implementation was changed for this result.

## Final W1 round: reset reason and current A/B

After fast-forwarding to `3b9ca8c`, the reset reason is recorded with the playout revision under the existing playback lock and read by the fixture; nothing logs from the callback. The deterministic playback test checks source-reset and missing-block-limit reasons. Run `MD_ROUTE_TRACE_AUDIO=1 MD_ROUTE_LARGE_IDR=1 build/test_host_binding --audio-av-route`.

The two timing-valid branch-point runs had zero credit-starved blocks. The first showed five revisions: startup, two `missing-block-limit` resets (about 1.922 s and 7.014 s), and the subsequent two fresh anchors. The last arrival before each limit was 10.6/17.9 ms earlier, respectively, not an observed long packet gap. The disk sink was at 46,616 frames/s; source/shaper timer peaks were 4.2/1.2 ms. This was a real playout reset in the fixture, not a gross fixture scheduling failure or a source reset. It does not prove why the expected blocks missed their deadlines. The other branch-point run had only the startup anchor.

All five timing-valid candidate runs with TLS stamp/frame batching saw zero starved blocks and only the startup anchor at 500 kbit/s (one-minute start load 5.54–11.28). The two final interleaved candidate runs passed the complete large-IDR guard (403/600 and 402/600 shown); two of the three earlier candidate runs missed only the presentation floor (396/601 and 398/601). Both branch-point runs also missed the floor (387/601 and 393/601). Report the presentation issue separately; the assertion remains unchanged. There is no demonstrated independent playback fix or definitive causal attribution to batching, only non-reproduction on the candidate.
