# Adversarial correctness review: perf/av-streaming wave 2

Date: 2026-12-31
Diff reviewed: `git diff 507f871 86d843d`
Previous review: `docs/reviews/perf-av-streaming-wave1-review-2026-12-31.md` (its findings are not repeated here)
Plan: `docs/plans/perf-av-streaming-2026-12-30.md`; evidence: `docs/perf/`
Line numbers refer to the tree at `86d843d`.

## Context / scope

This was a static review only. Nothing was built or run, because a latency benchmark was running on
the host. Every finding below comes from reading the code. Claims I couldn't trace end to end were
dropped or moved to "residual risks". Priority order as requested:

1. Host writer after rate control: the deadline pacer (md-1ujr.33), the byte-bounded dependent
   chain behind fragmented IDRs, scavenger file pacing (md-1ujr.16) and the payload pool
   (md-1ujr.20).
2. Rate control (`bitrate_ctrl.c`, encoder rate updates).
3. Audio credit window.
4. Viewer receive pooling.
5. First-frame changes (`prepare_direct_listener`).
6. Relay-list cache.
7. MCP. Nothing under `src/mcp*` changed in this range; only a test changed.

I also checked the four wave-1 fixes for correctness and completeness: md-bd1j, md-ttxf, md-g7yl
and md-ob6d.

## Findings

| # | Severity | Confidence | Location | Summary | Bead |
|---|----------|------------|----------|---------|------|
| 1 | High | High | `src/core/stream.c:1454-1472`, `src/core/send_queue.c:215,254-268`, `src/host/main.c:601` | Scavenger "file room" counts unACKed bytes. Downloads get no turns during live audio, continuous video, or a TCP-bound writer on any WAN RTT, and the viewer cancels them after 30 s | md-1ujr.43 |
| 2 | High | High | `src/host/main.c:510-518,737-744` | Any session with RTT ≥ 20 ms that has sent one video frame is held to 1 KiB per 150 ms (≈6.7 KiB/s) of downloads for its lifetime, whatever the bandwidth | md-1ujr.44 |
| 3 | Medium | High | `src/core/encode.c:597-618,672`, `src/core/bitrate_ctrl.c:155-160,229-230` | Every AIMD step reopens the default FFmpeg VideoToolbox encoder and forces an IDR. After one decrease, that happens every ≈3.4 s for minutes | md-1ujr.45 |
| 4 | Medium | Medium-high | `src/host/main.c:409-430,812-819,840-848`, `tests/audio_av_route.c:909` | md-bd1j is incomplete. At ≤2 Mb/s the fixed 250 ms suffix budget still overflows behind a 1x-paced IDR, so recovery loops at about 1 Hz | md-1ujr.46 |
| 5 | Low-medium | Medium | `src/client/main.c:453-457,466-497,1884,2248` | md-ttxf is incomplete. A playout reset still drops A/V-held frames, which is where the newest frame normally waits for up to 60 ms | md-1ujr.47 |

### 1. Scavenger file room counts unACKed bytes, so downloads starve (High)

**Where.**
- `md_feature_queue_take_scavenger` puts every file DATA frame in a separate lane (`send_queue.c:215`).
  That lane is used only when `!video` (that is, `video_ready` is false) and when
  `slot->len <= file_room(ctx)` (`send_queue.c:254-268`). Otherwise it sets
  `*ready_ns = now + 2 ms` and returns.
- `md_stream_file_room` (`stream.c:1454`) returns `MD_FEATURE_PAYLOAD_MAX` only when
  `SO_NWRITE == 0` (Darwin) or `SIOCOUTQ == 0` (Linux). Otherwise it returns 0.
- The host writer always uses the scavenger variant (`main.c:601`), for old peers as well as new ones.

**Mechanism.**
- Darwin `SO_NWRITE` is `so_snd.sb_cc`, and TCP keeps sent data in `so_snd` until it is ACKed.
- Linux `SIOCOUTQ` on TCP is `write_seq - snd_una`. That also includes in-flight data; the unsent-only
  ioctl is `SIOCOUTQNSD`.
- So "room" means every byte ever written has been acknowledged, not "one packet committed locally"
  as the comment says.
- Any other traffic whose interval is shorter than the RTT keeps that count above zero for good:
  - audio packets every 20 ms;
  - 60 fps video every 16.7 ms;
  - pings;
  - delayed ACKs on the viewer side.
- Separately, when the writer is TCP-bound, `next_video_ns` floors at `sent_ns - 20 ms`. Video is
  then always ready on the next turn, so the `!video` condition never holds either.

**Failure scenario.**
- A macOS or Linux host streams to a viewer 40 ms away, with live audio on (a static screen is
  enough). The user starts a download.
- Every audio write lands before the ACK for the previous one arrives, so `file_room()` is always 0.
- The writer wakes every 2 ms for nothing. No DATA is sent.
- After 30 s the viewer gives up with "File transfer timed out" (`viewer_files.c:351`,
  `md_feature_stall_deadline` = 30 s).
- The same happens with no audio while video runs continuously and the RTT exceeds the frame interval,
  and with old viewers that have no `video_chunks`.
- `tests/audio_av_route.c` (`MD_ROUTE_DOWNLOAD`) shapes the route through a local proxy, so the
  host's kernel socket sees immediate loopback ACKs and the test can't reproduce this. It also only
  asserts ≥16 KiB in total.

**Suggested fix.**
- Measure unsent bytes instead of total queued bytes: `SIOCOUTQNSD` or `TCP_INFO.tcpi_notsent_bytes`
  on Linux. On Darwin, compare `SO_NWRITE` against a threshold of BDP plus one packet rather than zero.
- Restore the guaranteed progress floor that md-1ujr.16 promised. For example, allow one file chunk
  after N consecutive video or audio turns.
- Add a test that runs the shaper *outside* the host's kernel socket (netem, or a second host), with
  audio live.

### 2. Every WAN video session is held to ~6.7 KiB/s of downloads (High)

**Where.**
- `host_download_chunk_limit` (`main.c:510-518`):
  `foreground = frames_sent != 0 || video.count || fragment_active` (plus `audio_live`), and
  `return foreground && avg_rtt >= 20 ? 1024 : MD_FEATURE_DATA_MAX`.
- In the writer, every file DATA write under that limit sets `next_file_ns = now + 150 ms`
  (`main.c:739-744`).
- `frames_sent` is reset only in `host_start_writer` (`main.c:876`).

**Failure scenario.**
- A host on a 100 Mb/s link, viewer RTT 25 ms (an ordinary WAN or relay path). The screen is static
  and there's no audio. The user downloads a 10 MB file.
- One frame was sent at session start, so the session counts as "foreground" for the rest of its life.
- Downloads move 1 KiB every 150 ms (≈6.7 KiB/s), so the 10 MB file takes about 25 minutes.
- md-1ujr.16 replaced a fixed 512 KiB/s bucket. This is about 75x slower than the bucket it
  replaced, on exactly the routes where the bucket wasn't the limit.
- The comment says "narrow A/V routes", but only the audio branch looks at the rate.
- The evidence (loopback 0.52→7.63 MiB/s, a 2 Mb/s route) never covers a high-bandwidth route with
  RTT ≥ 20 ms.

**Suggested fix.**
- Gate the 1 KiB quantum on actual narrowness, for example
  `host_video_rate(ctx) <= 2 Mb/s` or a delivery-rate estimate, not on RTT alone.
- Drop the sticky `frames_sent` term, or decay it after video has been idle for a while.
- Add a shaped test at 25–50 ms RTT and ≥20 Mb/s that asserts download throughput while video runs.

### 3. FFmpeg VT rate updates reopen the encoder and force an IDR on every AIMD step (Medium)

**Where.**
- `md_encoder_set_bitrate` now routes `h264_videotoolbox` through `encoder_reconfigure`
  (`encode.c:672`). That creates a fresh encoder and sets `fresh->force_keyframe = true`
  (`encode.c:613`). This is the default CPU-input macOS path; native NV12 is opt-in.
- `md_bitrate_ctrl_update` increases by `headroom * 10%` with `if (step == 0) step = 1`
  (`bitrate_ctrl.c:155-160`). `md_bitrate_ctrl_update_route` probes once `≥3000 ms` has passed since
  the last change, and needs 3 consecutive 200 ms samples (`bitrate_ctrl.c:229-230`).
- The host forwards every distinct target (`main.c:5198-5204` → `capture_sync.c:152`).

**Failure scenario.**
- A single congestion event cuts the rate to 70% of max. The link then recovers.
- Getting from 0.3·max of headroom down to under 10 bps takes about 117 multiplicative steps, then
  about 10 steps of 1 bps.
- Each step is a distinct target: one encoder reopen plus one IDR every ≈3.4 s, for ≈7 minutes, on a
  healthy link.
- Each reopen runs VT session creation on the capture thread (first-IDR traces of about 100 ms in
  `docs/perf/README.md`) and discards the frames the old FFmpeg session still held.
- At ≤2 Mb/s each forced IDR can also hit finding 4's suffix overflow and add a recovery IDR.
- Toggling the audio ceiling (`host_video_ceiling`, ×0.9) causes reopens too.
- The rate-control evidence runs last 6–12 s at 640×360, too short to show the creep. The candidate
  lane already shows more IDRs than the baseline: 2 vs 1 on the clean route, 4 vs 1–3 on the congested
  one.

**Suggested fix.**
- Add hysteresis before applying a target: ignore changes under about 5–10%, and snap to max when
  headroom is under about 5%. Or quantize targets to coarse steps.
- Consider applying VT reopens only for decreases, or rate-limiting them to one every few seconds.
- Don't force a keyframe for a reconfiguration that only changes the rate.

### 4. md-bd1j fix incomplete: recovery still loops at about 1 Hz on narrow routes (Medium)

**What the fix does.**
- Behind a fragmented IDR (`video_extended`), the queue admits dependent P-frames up to
  `rate/32` bytes at ≤2 Mb/s (`rate/20` above that) (`main.c:409-416`). Once that is exceeded the
  suffix is rejected, the prefix is kept, and `awaiting_idr` is set (`main.c:417-424`).
- When a large IDR completes, the next request is pushed back 150 ms (`main.c:812-819`).
  `host_request_video_recovery` allows at most one request per second.

**Why it is incomplete.**
- The IDR still drains at 1x the target rate, while the encoder keeps producing P-frames at roughly
  the rest of that rate. Once the IDR's drain time is more than about 250 ms divided by the P-frame
  share of the rate, the suffix overflows.
- Assuming about 80% of the rate goes to P-frames, that means:
  - IDRs larger than about 75 KB at 2 Mb/s;
  - about 38 KB at 1 Mb/s;
  - about 20 KB at the controller floor (`max/16` = 500 kb/s).
  Those sizes are routine for 1080p.
- In continuous motion the viewer shows the IDR and about 250 ms of P-frames, then freezes until the
  next recovery IDR about a second later. Each recovery IDR overflows again.
- The admitted 250 ms suffix also becomes standing latency.
- `host_shed_write_backlog` (`main.c:840-848`) still clears the whole queue, including the valid prefix
  behind an in-flight IDR.
- The new `large_idr` fixture (`tests/audio_av_route.c:909`) uses an unshaped link at the default
  8 Mb/s. Its budget is 400 ms against a 164 ms drain, so it never exercises the narrow case that
  wave-1 flagged.

**Suggested fix.**
- Size the suffix budget from the in-flight IDR's remaining drain time
  (`video_pending_bytes*8/rate`) plus a margin, not a fixed 250 ms.
- Have shed spare the prefix when `video_fragment_key` is set.
- Add large-IDR route cases at 2 Mb/s and 500 kb/s that assert frames shown and the IDR count.

### 5. md-ttxf fix incomplete: a playout reset still drops the newest held frame (Low-medium)

**Where.**
- `clear_video_clock` now leaves `ready_video` alone, but still calls `clear_held_video`
  (`client/main.c:453-457`).
- `md_audio_video_schedule` returns HOLD whenever the video stamp is ahead of the audio clock, for up
  to `JITTER` = 60 ms (`audio_playback.c:12,306`). That is the normal case for a fresh frame, because
  audio playout adds latency. Frames move to `ready_video` only in `present_held_video`.

**Failure scenario.**
- This is the same as wave-1 finding 2, through the held queue instead. A keystroke produces one SCK
  update. Its decoded frame is held while the audio clock catches up.
- An audio push or pump in the same 60 ms window bumps the playout revision (`main.c:1884`, `2248`),
  for example on a reset, a timeline jump or a miss streak. The evidence shows 34 resets in 8 s on the
  shaped route.
- `clear_held_video` frees the frame, and the screen then idles. The viewer keeps the old image until
  the next damage.
- After a reset the audio clock is unknown, so SHOW would have been the correct action.

**Suggested fix.** On a revision change, promote the newest held frame to `ready_video` before
clearing the rest.

## Wave-1 fixes: verdicts

| Bead | Verdict |
|------|---------|
| md-bd1j (IDR loop) | **Partially fixed.** The high-rate case is fixed (fixture-covered). The narrow-rate loop remains (finding 4), and rate-change IDRs make it worse (finding 3). |
| md-ttxf (ready_video) | **Partially fixed.** `ready_video` survives. Held frames don't (finding 5). Every disconnect path still frees `ready_video`: `client_stop_writer` is always followed by `reset_client_video`, there is a lost-VIDEO path, and shutdown frees it. |
| md-g7yl (send buffer) | **Correct.** Bulk sends and bulk-op-active video turns restore `send_buffer_ceiling`. `chunk_bytes == 0` leaves `TCP_NOTSENT_LOWAT` untouched. Old peers never call the budget. Narrow-route scavenger downloads deliberately keep the clamp. An open shell op disables the clamp for its whole life; that is a design trade-off, not a bug. |
| md-ob6d (pacing skip) | **Correct and complete.** `host_skip_copy` checks `initial_frame_requested`. More importantly, a skipped BGRA/RGBA SCK frame now retains its `CVPixelBuffer` as `deferred`, and `host_capture_owner_cached` copies it lazily. That covers the wave-1 scenario where the request arrives *after* the skip. `gpu_handle` is now set on CPU SCK frames, but `cache_frame` nulls it in the cache for non-native frames, so `release_surface` never over-releases. `deferred` is released on fence, invalidate, destroy, the next acquire and successful promotion. |

## Areas checked and found consistent

- **Payload pool (md-1ujr.20).**
  - Every pooled buffer has exactly one owner: the producer's `owned`, a queue slot, the writer's
    `pkt` or `pending_video`, or a spare slot.
  - `on_encoded` takes outside `client_mu` by `atomic_exchange`. Returns are serialized under
    `client_mu`. That includes `host_switch_output`, shed, enqueue overflow, writer exits (including
    the `rc` path, which returns only when `!more_video`; otherwise `done_unlocked` returns
    `pending_video`) and `host_stop_writer`.
  - Size classes are computed from `len` at both take and return.
  - `host_stop_writer` sets `started = false` before join, so late returns are freed, and it drains
    the spares under `client_mu` after join.
  - Data from a previous session is never sent: only `len` freshly copied bytes go out.
  - No double free or use-after-free across shed, abort, teardown or reconnect.
- **Deadline pacer.**
  - Banked credit is bounded at 20 ms (40 ms for a keyframe on paths of 10 ms RTT or less).
  - No overflow (`bytes ≤ 16 MiB`, `×8e9` fits in 64 bits).
  - The pacer is skipped without `video_chunks`.
- **Sequence and geometry.**
  - Up to two chunks per turn consume consecutive sequences.
  - The final turn always carries exactly one chunk, because `fragment_bytes` is capped to
    `chunk_max` when it equals `remaining`. So the `video_clock` stamp `pkt_seq+1` is the final
    sequence, and the geometry commit and `video_seq_end` use `final_seq`.
  - The abort chunk takes its own sequence.
- **Wake suppression (`w->waiting`).**
  - `waiting` is set and cleared under `client_mu` around the wait, with no unlock between the
    readiness check and the wait.
  - Suppressed video wakes only happen while a fragment or queued video already makes the writer
    wait on `next_video_ns`. No lost wakeups.
- **Grant and epoch on new paths.**
  - The retained IDR prefix and pooled buffers are still checked per pop by `host_send_permitted`.
  - A resumed fragment is checked again each loop.
  - The suffix-reject path never bypasses the permit.
- **Old peers.**
  - No `video_chunks`: 3 slots, no pacing, no `video_extended`, no socket budget.
  - No `audio_credit_window`: the credit stays at 8 on both sides.
  - No `file_credit_window`: unchanged.
  - Only finding 1 also hits old peers.
- **Rate control.**
  - `backlog_ms` is guarded against rate 0, and `host_video_ceiling` is at least
    `MD_ENCODER_MIN_BITRATE`.
  - RTT-bin rotation is wrap-safe in `uint32` arithmetic, and `delay = rtt - floor` with
    `floor ≤ rtt`.
  - `rc_buffer_size` math stays within 32 bits up to 100 Mb/s.
  - With no RTT samples, the controller never backs off on backlog. That matches the old behaviour,
    which also required RTT.
  - Issues outside finding 3 are oscillation concerns, not correctness bugs.
- **Audio credit window.**
  - Negotiation is gated end to end: the viewer request flag, then the host's
    `ctx->audio_credit_window`, then `op->audio_credit_window` with `ready` STATE, then viewer
    adoption.
  - `envelope_valid` caps audio credit at 50. `md_feature_admit` enforces 8 unless the op negotiated
    the window.
  - Host-side staleness is still bounded by the 8-packet, 160 ms local queue drop
    (`send_queue.c:108,201`). The credit allows sending; it doesn't add playout depth.
  - The flag is cleared in `host_rearm_request`.
- **Viewer receive pooling.**
  - Padding is zeroed at `data+size`, and `submit_ref` checks
    `buffer->size ≥ size + AV_INPUT_BUFFER_PADDING_SIZE`.
  - The decoder takes the ref only after validation. The main loop unrefs any ref it didn't consume,
    and no other `free(payload)` exists in the loop.
  - A pool that grows is replaced with `av_buffer_pool_uninit`, which defers the free until
    outstanding refs drop. `md_stream_destroy` does the same, so frames held across reconnect stay
    valid.
  - Header validation still requires `recv_video_chunks` and ≤8 KiB, so the 8 KiB scratch can't
    overflow, and it is never handed to the caller.
  - The plain-recv path (`client/main.c:1031`) runs only before video can arrive.
  - The matrix and range selection in `decode.c` and `render.c` agree: libyuv uses the swapped-UV YVU
    constants for ABGR output, and full-range BT.709 falls back to RGBA.
- **First frame (`prepare_direct_listener`).**
  - It skips only the pre-listener request wait.
  - The accept loop's `!ctx.session_requested → host_next_session` still needs a fresh authorized
    request, prepare and accept before `host_binding_pending` can be true. Before that, the listen
    socket is open but never accepted from.
  - `host_prepare_request` sets `quality_pending = capture_ready` (`main.c:3563`), so the viewer's
    quality is still applied.
  - Encoder and input failures go to `shutdown` with `session_requested == 0`, so nothing is
    rejected spuriously.
  - Moving accessibility setup to the first agent-granted bind reuses the existing reconnect path,
    which handles a NULL `a11y`.
- **Relay-list cache.**
  - Every cached event is revalidated on read through `md_relay_metadata_offer`: kind, author, and
    `nostr_event_validate` (id and signature). Future timestamps more than 30 s ahead are rejected.
  - The directory must be 0700, owned by the user, and opened with `O_NOFOLLOW`. Files must be
    private regular files. Writes go to a temp file under `flock`, then `fsync` and `rename`.
  - The file is merged under the lock with newest-wins semantics, so two viewers can't downgrade it.
  - The cache name hashes own key, peer, the configured relays and the hint set, so hint-sourced data
    can't cross scopes.
  - The original provenance rule (own lists only from configured relays) is kept by `cache_save`.
  - Nostr behaviour: discovery stays REQ- and EOSE-driven. Subscriptions remain open for live
    refresh (no timer polling). AUTH is registered only on configured relays. CLOSED handling keeps
    AUTH and backoff recovery whenever a dedicated pool exists.
- **MCP.** No `mcp_server` changes in range.

## Residual risks (not filed: not substantiated end to end)

- **Stale warm routes.** With a warm cache, the viewer builds this bridge's operational routes from
  cached metadata and doesn't wait for discovery. If the peer or the user has just changed a kind
  10050 list, this launch publishes to and listens on the old relays. The fresh list only applies on
  the next launch. Whether the request still succeeds depends on the host's reply routing, which I
  didn't trace.
- **Old-peer recovery delay.** The 1 s recovery gate also applies to old peers' 3-slot overflow. A
  second overflow within a second now freezes video for up to 1 s, where before an IDR was requested
  immediately. This is deliberate rate-limiting, but it is a latency regression for old viewers.
- **A/V DROP rule (pre-existing).** `md_audio_video_schedule` returns DROP for a frame more than
  100 ms behind the audio clock, even if it is the newest frame. With 1x IDR pacing at ≤2 Mb/s
  (finding 4), an IDR can arrive more than 100 ms behind audio and is then never displayed on a static
  screen.

## Recommendations (priority order)

1. Fix the scavenger room test and restore a progress floor (finding 1). Gate the 1 KiB quantum on a
   real narrow-rate signal (finding 2). Together these make downloads unusable on WAN sessions today.
2. Add hysteresis to rate targets before they reach the FFmpeg VT reopen path (finding 3).
3. Size the IDR suffix budget from the remaining drain time, and add the narrow large-IDR fixture
   cases (finding 4).
4. Promote the newest held frame on a playout reset (finding 5).
