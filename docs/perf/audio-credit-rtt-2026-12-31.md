# md-1ujr.31: Live audio credit at high RTT

The viewer advertises `audio_credit_window` on the session request. An upgraded host echoes it in the live-audio ready state and admits up to 50 packets of cumulative credit. Without the echo the viewer grants eight; without the request flag the host enforces eight. The viewer advances the grant on each accepted packet. The fixed one-second ceiling covers abrupt reverse-path RTT spikes from startup without waiting for a smoothed measurement. It does not change the host audio queue, age pruning, audio priority, or the viewer jitter buffer.

## Encoded jitter reproduction

Ran `MD_ROUTE_ENCODED=jitter test_host_binding --audio-av-route` with the test file from `547c69d` and `MD_ROUTE_BASELINE` on both builds (original rate controller). Compared branch base `f351899` with the audio credit patch, alternating before/after three times. The candidate fixture advertised the capability and used the host's ready state to select its grant. The local macOS rig used VideoToolbox H.264 and SDL disk output, with a 2 Mbit/s TLS link and a programmed 50–500 ms base RTT; ping RTT included serialization/queueing. This is not a cross-internet or hardware-output test.

| Run | 1-min load | Ping RTT (ms) | SDL-marker p95 (ms) | Playback-clock p95 (ms) | Absolute A/V skew p95 (ms) | Starvation gaps | Clock resets after startup |
|---|---:|---:|---:|---:|---:|---:|---:|
| Before 1 | 123.27 | 54–592 | 2518.6 | 241.9 | 844.0 | 66 | 75 |
| After 1 | 123.76 | 52–597 | 329.2 | 340.5 | 53.2 | 0 | 0 |
| Before 2 | 124.56 | 53–585 | 265.2 | 235.9 | 184.0 | 56 | 69 |
| After 2 | 128.15 | 54–594 | 293.0 | 302.0 | 73.0 | 0 | 4 |
| Before 3 | 123.09 | 54–568 | 927.0 | 245.7 | 791.9 | 46 | 71 |
| After 3 | 107.16 | 51–601 | 267.1 | 299.0 | 57.2 | 0 | 4 |

The paired runs consistently eliminated credit starvation under heavy concurrent load. Treat the latency and skew magnitudes with caution: the SDL detector measured only 37–44 markers before, versus 79–86 after, and markers repeat every eight tones. The playback-clock p95 rose as playback covered more of the workload; these runs do not establish an overall latency reduction. The encoded route can still reanchor without a credit starvation gap (md-1ujr.39).

The dedicated shaped-route guard, `MD_ROUTE_AUDIO_HIGH_RTT=1 test_host_binding --audio-av-route`, uses the same delay schedule with the existing shaped fixture's synthetic video. The focused run delivered 394/399 blocks with no starvation and only the startup clock anchor, SDL-marker p95 148.0 ms, playback-clock p95 155.6 ms, and skew p95 26.3 ms. Legacy clean, stalled, congested and md-alwg scenarios retain their original bounds and do not advertise the larger window.
