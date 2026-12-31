# Adversarial correctness review: perf/av-streaming wave 1

Date: 2026-12-31
Diff reviewed: `git diff 4da19df 507f871` (branch based on `perf/av-streaming`)
Plan: `docs/plans/perf-av-streaming-2026-12-30.md`; evidence: `docs/perf/`
Line numbers refer to the tree at `507f871`.

## Context / scope

Six tracks were merged by a coordinator: host video, transport, files, MCP dispatch,
audio, and the viewer pipeline. There were hand-resolved conflicts in `src/core/session.c`
and the session-accept block of `src/host/main.c`. This review looks for bugs, not style,
in the priority order given:

1. Host writer and capture worker after the merge (host video + transport + files).
2. Fragment reassembly, assembly deadline, liveness and abort in `stream.c` / `packet.c`.
3. MCP handlers that now run outside `dispatch_mu`.
4. SDL callback audio playout and the viewer's 6-frame A/V reference queue.
5. Negotiation flags `video_chunks_v1` and `file_credit_window`.
6. Viewer NV12/IYUV upload, screenshot save, and frame lifetime.

Each finding was traced by reading the code. Anything that couldn't be substantiated was
dropped. I built the branch in a private build dir (macOS deps, screenshot, shell, audio
and both signers enabled) and ran these targeted suites. All pass: `packet round-trip`,
`TCP stream transport`, `session JSON + state machine`,
`client deterministic audio and A/V playout`, `viewer file transfer real stream loopback`,
`clipboard files real stream loopback`, `encode/decode round-trip`. None of the findings
below is covered by those suites.

## Findings

| # | Severity | Confidence | Location | Summary |
|---|----------|------------|----------|---------|
| 1 | High | Medium-high | `src/host/main.c:112,310,447,511,587,593` | Fragments paced at exactly the target bitrate, combined with a 3-packet video queue, turn any large IDR into a self-sustaining IDR re-request loop under continuous motion |
| 2 | Medium | High | `src/client/main.c:451-454,1868` | Any audio playout reset frees `ready_video`, discarding the newest decoded frame that was already scheduled to show; a static screen then stays stale |
| 3 | Medium | Medium | `src/core/stream.c:1413-1440`, `src/host/main.c:574` | On macOS, the per-video `SO_SNDBUF` clamp (sized from video bitrate × RTT) caps all host→viewer traffic, throttling file downloads and screenshots during `video_chunks` sessions |
| 4 | Low-medium | Medium-high | `src/host/capture_owner.c:324-329`, `src/host/main.c:1312-1322,1363-1366` | Paced copy-skip drops the newest frame before it is cached; a pending forced keyframe on IDLE then re-encodes an older frame |

### 1. IDR re-request loop from bitrate-exact fragment pacing and a 3-slot video queue (High)

**Where.**
- `HOST_VIDEO_PACKETS = 3` (`main.c:112`).
- Enqueue overflow defers the IDR request while a fragment is active (`main.c:306-312`).
- Fragments are paced at the target bitrate (`main.c:447`, `main.c:500-517`, `main.c:585-588`).
- The deferred request fires when the fragment completes (`main.c:591-595`).

**Mechanism.**
- With `video_chunks`, every video send sets
  `next_video_ns = now + bytes*8e9/video_rate`. `video_rate` is
  `min(quality.bitrate, bitrate_ctrl)`. Video is not `video_ready` until then, so a frame
  of S bytes drains in about `S*8/R` seconds, however fast the link is.
- Meanwhile the encoder keeps producing frames at the capture rate. The queue holds 3, so
  the 4th frame to arrive while an IDR is in flight clears the queue and sets
  `awaiting_idr`. The IDR request is deferred because `video_fragment_active` is set, and
  every later P-frame is dropped (`awaiting_idr && !key`).
- When the IDR's last fragment is sent, `main.c:593` calls `host_request_initial_frame()`.
  The next IDR is about the same size, so the same thing happens again.
- The encoder still encodes and rate-controls the dropped P-frames, so IDRs don't shrink.

**Failure scenario.**
- 1080p content with continuous motion (video playback, scrolling) at 60 fps and 8 Mb/s.
  A VideoToolbox/x264 IDR is commonly 100–250 KB, which takes 100–250 ms to drain. The queue
  overflows after about 67 ms (4 frames).
- Steady state: the viewer only ever shows IDRs, at roughly 4–10 fps, with periodic stalls.
  Every P-frame is encoded and then discarded.
- When `md_bitrate_ctrl` lowers R under congestion, the drain gets slower and the loop is
  guaranteed. At 2 Mb/s any IDR over about 17 KB triggers it.
- Before this branch, a whole IDR was written at link speed.

**Evidence.** In `docs/perf/transport-route-2026-12-31.json`, the "after" lane offers 8–9
IDRs per run against 4–5 for "before". Frames received drop from about 239 to about 191
out of 240, and frames shown from about 105 to about 86. That is with the fixture's
unrealistically small `recovery_idr_bytes: 12000`, which is what keeps the fixture out of
the loop. Its 96 KB periodic IDR takes about 384 ms at the 2 Mb/s bottleneck, and that
already causes the overflow.

**Suggested fix.** Any one of these breaks the loop; doing several is better:
- Pace with headroom: for example `video_rate * 2`, or a link-rate estimate. Pacing only
  needs to keep audio and control off the TCP head, not hold video to its average.
- Bound the video queue by bytes rather than 3 packets while a fragment is in flight.
- Don't re-request an IDR at fragment completion when the in-flight frame was itself the
  keyframe that cleared `awaiting_idr`. Drop only until the next natural keyframe, or use
  intra-refresh.
- Add a fixture case with a realistic recovery IDR (≥100 KB) and continuous motion. Assert
  that IDRs offered stay bounded and frames shown don't collapse.

### 2. Audio reset discards the viewer's scheduled newest frame (Medium)

**Where.**
- `clear_video_clock()` now also does `av_frame_free(&ctx->ready_video)` (`main.c:451-454`).
- It runs on every playout revision change detected after an audio push (`main.c:1868`) and
  in `pump_client_audio` (`main.c:2232`).
- `ready_video` is only uploaded later, in `render_client_overlay` (`main.c:2245-2250`).

**Mechanism.**
- Before this branch, a frame scheduled `SHOW` was uploaded immediately inside
  `on_decoded`. Only the A/V-held copy could be lost on reset.
- Now `SHOW` frames sit in `ready_video` until the next render. In one receive drain, a
  video packet is decoded into `ready_video`, then an audio DATA packet triggers
  `reset_playback()`. That happens on an explicit reset flag, a timeline jump over 5 ms,
  or the first push after the callback hit more than 3 misses and cleared `due`. The
  revision change frees the frame before it is ever uploaded.

**Failure scenario.**
- The user types a character on the host and SCK delivers one changed frame. The viewer
  decodes it into `ready_video`, and an audio packet in the same drain carries a reset
  (the evidence shows 34 playout resets in 8 s on the shaped route).
- The frame is freed and the screen then goes idle. SCK delivers no more frames and the
  host doesn't re-encode on IDLE without a request, so the viewer keeps showing the old
  image indefinitely.

**Suggested fix.** Have `clear_video_clock()` release only the A/V-held frames
(`clear_held_video`) and the stamp map, and leave `ready_video` alone. The reset,
lost-VIDEO and shutdown paths already free it explicitly. Alternatively, on a revision
change, promote the newest held frame to `ready_video` instead of dropping everything.

### 3. macOS send-buffer clamp sized for video throttles all host→viewer traffic (Medium)

**Where.**
- `md_stream_budget_video_backlog()` (`stream.c:1413-1440`) runs before every video send
  when `video_chunks` is negotiated (`main.c:574`).
- On Darwin (and on Linux, only if `TCP_NOTSENT_LOWAT` fails), `send_buffer_ceiling` is set,
  so `SO_SNDBUF` is lowered to `round16K(bitrate*max(rtt,20ms)/8 + 2*chunk)`.

**Mechanism.** On BSD-derived stacks `SO_SNDBUF` holds unacknowledged as well as unsent
data, so it caps total send throughput at about `SO_SNDBUF / RTT`. The clamp is derived
from the video bitrate alone, but the same socket carries file downloads, screenshot
DATA, shell output and audio. These were tuned in the same wave: the files track moved to
64 KiB credit windows. The baseline cap was 128 KiB (`stream.c:1391`).

**Failure scenario.** macOS host, WAN RTT 50 ms, the bitrate controller at 2 Mb/s. The
clamp is 12.5 KB + 16 KB, rounded to 32 KB, which caps everything at about 5 Mb/s. A file
download that ran near 20 Mb/s under the 128 KiB cap now gets what's left after video,
roughly 3 Mb/s. The clamp also never relaxes when video stops or the window is idle,
since it is only re-evaluated on a video send.

**Suggested fix.**
- Size the clamp from total demand: add file, screenshot or shell bytes queued in
  `w->feature`/`w->files`, or skip the clamp while bulk feature traffic is active.
- Or on Darwin rely on `TCP_NOTSENT_LOWAT` plus poll readiness for the unsent backlog, and
  keep `SO_SNDBUF` at the baseline.
- Add a loopback test with a simultaneous file download and video under shaped RTT.

### 4. Paced copy-skip loses the newest frame for forced keyframes on IDLE (Low-medium)

**Where.**
- `acquire_frame()` releases a same-geometry CPU frame when `host_skip_copy()` says the
  pacing slot is closed (`capture_owner.c:324-329`). This happens before `cache_frame()`.
- `capture_thread_func` re-encodes `host_capture_owner_cached()` on `MD_CAPTURE_IDLE` when
  `initial_frame_requested` is set (`main.c:1363-1366`).

**Mechanism.**
- Before this branch every delivered frame was copied into the cache and paced only inside
  `host_encode_frame`. A forced frame that was paced out re-armed
  `initial_frame_requested` (`main.c:1167`), and the IDLE path then encoded the latest
  pixels.
- Now a skipped frame never reaches the cache. `host_skip_copy()` also doesn't look at
  `initial_frame_requested`.

**Failure scenario.**
- A burst of screen changes delivers F1 (encoded and cached) and then F2 inside the same
  frame slot (skipped, never cached). The screen then goes idle.
- A keyframe is requested: queue overflow, `host_shed_write_backlog`, or a viewer recovery.
- On IDLE the host encodes the cached F1 as the IDR, so the viewer shows F1 without the
  last change until the next damage.
- With screenshots enabled the skip is off, and native NV12 frames are never skipped.
  macOS CPU-path hosts without screenshot policy are affected. The non-forced variant of
  this staleness existed before.

**Suggested fix.**
- Don't skip while `initial_frame_requested` is set, or while `quality_pending` is set.
- More robust: on skip, retain the sample's `CVPixelBuffer` (or the native frame) without
  copying it, and copy lazily when the IDLE or forced path needs it.

## Areas checked and found consistent

- **Writer ownership of `pending_video`.**
  - Freed exactly once on every exit: `done_unlocked`, completion, and abort.
  - The permit-fail branch (`main.c:476`) doesn't free the pending buffer.
  - The early abort check runs under `client_mu` before any pop. `host_pty_stream_pump`
    and `md_feature_queue_take` run under the same lock, so grants can't change between
    the two permission checks.
  - `host_stop_writer` joins before clearing queues.
- **Epoch, grant and geometry checks on the fragment path.** A resumed fragment is
  rechecked each loop for `host_send_permitted` and the output geometry floor, and aborted
  with an all-zero chunk. New frames go through the existing permit check. An output
  switch clears the queue (`main.c:1294`).
- **Sequence numbers.**
  - Each fragment consumes one wire sequence.
  - Geometry commit, `video_seq_end`, and the audio `video_clock` stamp use the last
    fragment's sequence. `stamp_seq + 1 == seq`.
  - The viewer reports the assembled frame with the last chunk's header
    (`stream.c:1638-1642`), so input mapping and A/V pairing agree.
- **Abort chunk.**
  - It is sent only when `video_offset != 0`, so the viewer always has an assembly in
    progress. `md_video_assembly_add` treats an abort without an assembly as invalid; a
    correct host can't produce one.
  - Send failures inside `send_packet` close the stream (`stream.c:1324`), so the
    abort-path `goto done_unlocked` without an explicit close is safe.
- **Write-pressure callback.** `host_shed_write_backlog` takes `client_mu`. Its only
  callers are `send_packet` progress sends on the writer thread, made with `client_mu`
  released and without `ssl_mu` (`packet_write_wait` sits outside `ssl_io`). The callback
  is installed before `pthread_create` and cleared after join. No inversion.
- **Reassembly bounds.**
  - Strictly contiguous chunks, a size ≤ 16 MiB, per-chunk length ≤ 8 KiB at header time.
  - A whole `VIDEO_FRAME` is rejected while an assembly is active.
  - The deadline is enforced at entry, before a chunk is appended, and on timeout.
  - The assembly is freed on error and in `md_stream_destroy`.
  - Chunks count toward liveness only while an assembly is open.
  - Viewer receive timeouts are always ≥ 1 ms, so the bounded `packet_timeout` can't turn
    an infinite wait into a spurious timeout.
- **Old peers.**
  - No `video_chunks`: `chunks` is false, so there is no fragmenting, pacing or socket
    clamp.
  - No `file_credit_window`: the limit is `MD_FEATURE_DATA_MAX` with credit only at
    `outstanding == 0`, and DATA is written immediately on receipt, as before.
  - The new viewer's larger download credits are within the old host's
    `MD_FEATURE_BYTE_WINDOW` validation. Upload chunks stay at the old host's exact
    credit (buffer = 16 KiB).
- **Negotiation.** Both flags round-trip through request JSON. `video_chunks` round-trips
  through accept/ACK JSON and is gated by the VIDEO grant on both sides
  (`session.c:422`). The viewer only enables reassembly after a validated ACK. The session
  is memset on reset, and `file_credit_window` is cleared in `host_rearm_request`. The
  conflict resolutions in `session.c` and the accept block look correct.
- **File credit staging.**
  - Writes have a single submitter, the host thread.
  - Staged bytes stay within the 64 KiB window and under `MD_MCP_FILE_CHUNK_MAX`.
  - Credit is computed from the committed offset, so `added` can't underflow
    (`md_feature_file_credit` returns true only when `window > outstanding`).
  - `write_pending` is freed on every retire, detach and cancel path.
- **MCP.**
  - Lock order is consistently `input_mu` → `dispatch_mu`; `input_mu` is never taken under
    `dispatch_mu`.
  - The fenced early return releases `input_mu`.
  - Fence/quiesce never waited on `dispatch_mu`, even before this branch, so handler
    lifetime is still bounded by the transport threads.
  - The thread-local binding replaces the shared `active_*` fields with equivalent
    semantics for caps/features and request-sink routing.
  - The a11y backends serialize walks internally (`walk_lock`, AT-SPI op queue), so
    concurrent reads and the `query_desktop` call that bypasses the snapshot lock are safe.
- **Audio callback.**
  - The first push always bumps the revision, so `step` is initialized to 1.0 before
    playout.
  - Decoder state is touched only by the callback in device mode.
  - The callback discards its output on a revision race.
  - `md_audio_playback_destroy` closes the device before destroying the mutex and decoder.
- **Viewer frames.**
  - Held and ready frames are refcounted clones.
  - `client_stop_writer` clears held frames before `reset_client_video` and decoder
    replacement, so `md_decoder_rgba` never sees a NULL `video_decoder`.
  - The YUV upload falls back to RGBA and permanently disables a failing format.
  - The host BT.601 matrix (libyuv, SCK `colorMatrix`) matches SDL2's default BT.601 YUV
    mode.
  - The viewer screenshot-save path didn't change.
- **Native capture screenshots.** NV12→BGRA conversion runs under `owner->mu` against the
  retained `CVPixelBuffer`. The crop origin is chroma-aligned. VT submit retains the
  buffer through `av_buffer_create`.

## Recommendations (priority order)

1. Fix finding 1 before shipping `video_chunks_v1` beyond the fixture. It degrades exactly
   the high-motion case the plan targets. Add the realistic-IDR fixture case.
2. Make `clear_video_clock` leave `ready_video` alone (one-line fix, finding 2).
3. Re-derive the Darwin send-buffer clamp from total demand, and add a mixed
   video-plus-download regression (finding 3).
4. Don't skip copies while a forced keyframe is pending (finding 4).
