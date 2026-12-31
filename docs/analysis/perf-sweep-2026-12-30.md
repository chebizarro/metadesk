# Performance sweep outside the A/V hot path (md-1ujr.6, 2026-12-30)

Branch `perf/sweep-report`, based on `perf/av-streaming` at `6f0c255`. nostrc was read at
`4eb190811` (read-only). This is a static review: nothing was built or timed for it, and no
source was changed. Line numbers refer to those commits.

## 1. Scope and method

**In scope:** session setup and time to first frame (Nostr request and accept DMs, relay
discovery and subscription, signer calls, the FIPS route, TLS and bind), reconnect timing, MCP
dispatch and serialization, accessibility walks, management IPC and both Managers, host
startup, file-transfer and PTY throughput, logging, and per-event allocation. The review also
covers the nostrc code that metadesk calls on these paths.

**Out of scope:** capture, encode, decode/render, audio and the stream writer/transport.
Those are already in `docs/plans/perf-av-streaming-2026-12-30.md` §2, and none of them are
re-audited here. The TCP no-write-progress deadline and the reconnect cost it causes are
also in §2 (transport item 3).

**Evidence labels**
- **Verified:** I read the cited lines myself.
- **Verified (probe):** a read-only sub-agent reported it, and I spot-checked the main
  citation.
- **Suspected:** an inference that the code does not settle (for example, it depends on a
  library cache or on relay behaviour). Each suspected item needs its measurement first.

**Ranking:** user-visible impact (H/M/L) × confidence (H/M/L). Impact means how much a user
waits or how much throughput they lose on a realistic path, not raw CPU.

## 2. Summary table (ranked)

| # | Finding | Where | Impact | Conf. | Suggested fix | nostrc |
|---|---|---|---|---|---|---|
| 1 | The viewer's relay-list discovery blocks bridge creation until **every** discovery relay sends EOSE, with a 10 s cap. AUTH or rate-limited relays keep it pending. Non-configured hint URLs then get serial DNS checks, each with its own 10 s budget | `src/core/nostr.c:1757–1762`, `1662–1677`, `1732`, `1779`; `src/core/relay_plan.c:49–56,99–100` | H | M | Finish when the configured relays reach EOSE plus a short grace period, or as soon as both kind-10050 lists are in hand. Cache relay lists by `created_at`, and resolve hint hosts in parallel | no |
| 2 | The viewer decrypts up to 256 history gift-wraps per bridge, 2 signer calls each (NIP-46/5F round trips), then throws them away. The live accept waits behind the unwrap in flight and competes with the request's own encrypt and sign | `src/core/nostr.c:2165–2174`, `1009–1019`, `905–928`; `src/client/main.c:3116–3124`, `518`, `563–570` | H (remote signer) / L (local key) | H | Don't unwrap history received before the first request is published (or only unwrap it while a request is pending). See §3.2 for why plain `live_only_dms` isn't quite right | no |
| 3 | File transfer is stop-and-wait. Each side grants one 16 KiB credit, and only once the previous one is fully used, although the protocol allows a 64 KiB window. Throughput is capped at 16 KiB per RTT, and per viewer loop tick on the viewer | `src/client/viewer_files.c:374–385`; `src/host/main.c:2102–2114`; `src/core/feature_wire.h:12,14`; pump `src/client/main.c:2383` | H (for file use) | H | Keep up to `MD_FEATURE_BYTE_WINDOW` (or a BDP-sized window) outstanding: re-credit as data is consumed, not when `next == cap` | no |
| 4 | MCP tool dispatch holds `dispatch_mu` while accessibility walks run. AX walks cost 2 IPCs per node with no total-node budget, and walk elements keep the system's default ~6 s messaging timeout. One hung app stalls every MCP call on that server | `src/core/mcp_server.c:36,463–496`; `src/core/mcp_tools.c:420–434`; `src/core/a11y_axui.m:41–59,509–519,1326` | H (agents) | M | Run read tools outside `dispatch_mu` (snapshot under the lock, walk outside it). Set `AXUIElementSetMessagingTimeout` on walk roots, add a node or time budget, and use `CopyMultipleAttributeValues` for `AXChildren` too | no |
| 5 | Daemon-mode FIPS session prep polls peer readiness with a 500 ms `nanosleep` before the host answers, adding 0–500 ms (≈250 ms on average) to time to first frame | `src/host/main.c:3150–3157`; `src/core/fips_control.c:308–321,436–440`; `src/core/fips_control.h:30` | M | H | Poll with backoff starting at 25–50 ms, or ideally add a readiness event to the FIPS control protocol | partly (FIPS daemon) |
| 6 | Linux AT-SPI walk: synchronous D-Bus calls per node. Extents are never cached, and the state set is fetched twice per child (once as a child, once in its own walk) | `src/core/a11y_atspi.c:162–231` | M–H (Linux agents) | M | Reuse the child's state set, request the cache mask explicitly, and batch with `GetItems`/the cache where available. Measure first | no |
| 7 | The host's first reply to a client whose inbox relays it doesn't share needs a kind-10050 lookup (up to 2 s), a NIP-11 HTTP probe, and a fresh WebSocket+TLS per inbox relay. The plan is cached for 5 min | `src/core/nostr.c:316–336`, `1835–1866`, `1903–1940`, `1936`; `src/core/relay_plan.c:274–296` | M | M | Prewarm or cache inbox plans by client pubkey from the ACL. Persist NIP-11 results with a TTL. Keep the reply connections warm for the 5 min window | no |
| 8 | GTK Hosts page: each presence callback queues its own idle that clears and rebuilds both lists. Nothing coalesces them, so a burst of N presences means N full rebuilds, O(N²) rows | `src/manager/hosts-page.c:214–223`, `1312`, `1366–1398` | M (many hosts) | H | Coalesce like `changed()` does (`read_queued`, `:209–213`) and update the availability badge in place | no |
| 9 | Host startup is serial: the embedded FIPS rendezvous gates signaling for up to 10 s (40×250 ms), then the relays, the 10 s ACL history wait, listener/TLS, encoder and a11y init follow one after another | `src/host/main.c:4167–4177`, `4239–4266`, `4293–4396`; `src/core/a11y.c:22–39` | M | M | Start the relay pool and subscriptions during rendezvous. Initialise a11y and the encoder lazily or in parallel, keeping the readiness gates | no |
| 10 | nostrc verifies each EVENT's signature on every relay's worker **before** cross-relay dedup (N relays means N verifies), and hashes the event id again for dedup | nostrc `libnostr/src/relay.c:1661–1685`; `simplepool.c:1585–1609`; `event.c:659–685` | L–M (CPU in backfill and presence bursts) | H | Dedup by id (cheap) before verifying, and cache the validated id on the event | **yes** |

Below the top ten (§3.11–3.16): management IPC reads one byte per syscall, a full projection
per subscriber, the MCP proxy opens a new connection per request and parses JSON twice,
screenshot base64 is copied three times, MCP log arguments are evaluated even when the level
is disabled, and nostrc's reconnect starts at about 1 s.

## 3. Findings in detail

### 3.1 Viewer relay discovery barrier (time to first frame): verified; how often it's slow is suspected

- In routed mode `md_nostr_create` calls `discover_routes` before anything else
  (`src/core/nostr.c:2770–2775`). That function opens one scoped REQ for the configured
  relays and one for hint relays, starts the pool, then **waits until every relay finishes or
  10 s pass** (`:1754–1762`).
- A relay finishes on EOSE, on CLOSED, or when it drops to BACKOFF/DISCONNECTED
  (`:1647–1652`, `1662–1677`). It does **not** finish on a CLOSED carrying
  `NOSTR_POOL_RECOVERY_BACKOFF` (rate limits), or on AUTH-required CLOSED from a bootstrap
  relay (`:1669–1675`). It also stays pending if the relay is connected but slow. Any one of
  those costs the user up to 10 s before the session request is even signed.
- Next, `md_relay_plan_build` canonicalises every URL. For non-configured URLs that includes
  a public-host DNS check (`src/core/relay_plan.c:49–56`) with a 10 s plan deadline
  (`:99–100`, `nostr.c:1779`). The checks run one URL at a time inside four plan builds
  (`nostr.c:1780–1787`).
- On the good side, the session request goes out immediately after the bridge is up. Nothing
  waits for the inbox REQ's EOSE (`src/client/main.c:871–873`; nostrc `subscription_open`
  queues without waiting, per the probe: `simplepool.c:2411–2418`).

**Measure:** stamp `MD_LOG_I` (or the planned `MD_PERF_REPORT` stage histograms) at bridge
create start, discovery done (also record `d.pending` at exit), plan done, request published,
accept received, TLS done and first frame. Run against (a) the configured relays only,
(b) one rate-limited or AUTH relay added, (c) a hint relay that never sends EOSE (a fixture
relay that holds EOSE). Compare the p50/p95 discovery share of time to first frame.

### 3.2 Viewer history gift-wrap backlog: verified

- The inbox filter asks for kind 1059, `#p`=us, `since = now − 2 d − 300 s`, `limit 256`
  (`src/core/nostr.c:2165–2174`).
- Only bridges created with `live_only_dms` skip decrypting history (`:1010–1019`). The host
  sets it (`src/host/main.c:4226`); the viewer config does not (`src/client/main.c:3116–3124`).
- Every queued wrap costs two `md_signer_nip44_decrypt_cancellable` calls (`nostr.c:841,853`)
  on one `dm_worker` (`:905–928`). The code comment says so: "each queued wrap costs two
  signer calls" (`:948–950`). Live entries jump the queue (`:962–970`), but the unwrap
  already running is not pre-empted.
- The viewer discards history content anyway. Pending replies require `info->live`
  (`src/client/main.c:518`), and accepts are matched against the current request id and time
  window (`:563–570`, md-6ns).
- With a NIP-46 bunker this means up to 512 remote RPCs per viewer launch or peer switch.
  They compete with the request's own `nip44_encrypt` and `sign` (`nostr.c:3251,3273`). If
  the signer prompts the user per operation, they are user-visible prompts too.
- **Caveat on the fix:** a plain `live_only_dms = true` would drop an accept that reaches a
  relay before that relay's EOSE. Today that accept is still delivered as history and matched
  by request id (`main.c:563–570`). A safer fix is to drop (validate only) history wraps
  **received before the request was published**: none of those can answer it. Alternatively,
  defer history unwraps while a request is in flight.

**Measure:** count signer calls per launch (instrument `md_signer_nip44_decrypt_cancellable`)
and time request publish → accept unwrap, with a NIP-46 signer against an account that has
about 200 stored wraps. Run before and after.

### 3.3 File transfer: stop-and-wait credit: verified

- Download (viewer to host credit): the viewer sends a new CREDIT only when
  `flow->next == flow->cap` (`src/client/viewer_files.c:375–376`), for at most
  `MD_FEATURE_DATA_MAX` = 16 KiB (`:379`; `src/core/feature_wire.h:12`).
- Upload (host to viewer credit): the host grants only when `flow->cap == r.next_offset`, also
  16 KiB at a time (`src/host/main.c:2102–2114`).
- `md_feature_credit` accepts windows up to `MD_FEATURE_BYTE_WINDOW` = 64 KiB
  (`feature_wire.h:14`; `feature_wire.c:235–245`). The terminal already uses the full window
  (`src/client/terminal_protocol.c:147`).
- So throughput is at most 16 KiB per RTT: about 320 KB/s at 50 ms RTT, 80 KB/s at 200 ms.
  On the viewer it is also at most one chunk per `md_viewer_file_pump` call, which runs once
  per render-loop iteration (`src/client/main.c:2383`). At a 16 ms loop that is about
  1 MB/s even on loopback.
- There are other per-chunk costs, but they are minor: one `EVP_DigestUpdate` and one
  `source.read` per chunk (`viewer_files.c:363`). The host `fsync` happens only at finish
  (`src/host/file_root_posix.c:491`).

**Measure:** time a 100 MB upload and a 100 MB download over loopback and over a 50 ms / 200 ms
shaped route (the existing slow-link fixture). Report MB/s against the window size.
Acceptance: throughput scales with the window until the file bandwidth bucket
(`md_feature_file_take`, `host/main.c:2110`) becomes the limit.

### 3.4 MCP dispatch lock and accessibility walks: lock verified; AX details verified (probe)

- `dispatch_mu` is per server and is held across the whole `dispatch_message`
  (`src/core/mcp_server.c:463–496`). Read tools acquire or query the a11y snapshot inside it
  (`src/core/mcp_tools.c:420–434`). Screenshots and shell hand off to workers (probe:
  `src/host/screenshot_service.c:207–225`, `src/core/mcp_context.c:540–545`), but a11y reads
  do not.
- macOS walk: one `AXUIElementCopyMultipleAttributeValues` for nine scalars, plus a separate
  `AXChildren` copy per node (`src/core/a11y_axui.m:509–519`). The caps are depth 32 and
  256 children per node, with **no total-node budget** (`:41–45`). The 1 s messaging timeout
  is set only on observer-registration elements (`:57–59,1326`); walk elements keep the
  system default (about 6 s per call, per the code comment at `:57–58`). There is no
  cross-call tree cache, and observer notifications don't invalidate the ID registries
  (probe: `:642–658,1276–1290,1738–1764`). md-h3sy (`a26bea4`) already narrowed find,
  windows and the desktop subtree to the frontmost app by default; `scope=all` still walks
  every GUI app.
- Windows UIA already uses CacheRequest subtree prefetch (`src/core/a11y_uia.cpp:380–432,
  800–814`), so no finding there.

**Measure:** per-tool wall time and node count for `find`/`windows`/`subtree` with
`scope=all` on a desktop with Xcode, Safari and Slack open. Then the same with one app SIGSTOPped
(simulates a hung app), while a second agent issues `screenshot`; record its queueing delay
behind `dispatch_mu`.

### 3.5 Daemon FIPS peer-readiness poll: verified

`host_prepare_session` calls `md_fips_control_wait_peer_ready(..., MD_FIPS_CONTROL_DEFAULT_PEER_POLL_MS)`
(`src/host/main.c:3153–3157`), with the poll interval at 500 ms (`src/core/fips_control.h:30`).
The loop sleeps with `nanosleep` between `show_sessions` requests (`src/core/fips_control.c:436–440`,
`308–321`). The viewer side already uses a 100 ms→2 s backoff (`src/client/main.c:1084–1107`).
The comment at `src/client/main.c:1078–1080` notes that the control protocol has no
readiness event.

**Measure:** in daemon mode, measure request received → accept sent with the peer already up
and with the peer converging. Expect a quantised 0/500/1000 ms distribution.

### 3.6 AT-SPI per-node round trips: suspected (depends on the libatspi cache)

Per node, `walk_accessible` calls `get_role_name`, `get_name`, `get_state_set`, the component
interface and `get_extents`, then `get_child_count`. Per child it calls `get_child_at_index`
plus another `get_state_set` for the defunct check, and the child's own walk fetches its state
set again (`src/core/a11y_atspi.c:162–231`). Extents are never cached by libatspi, so they cost
at least one synchronous D-Bus round trip per node. The other calls depend on whether the app
supports the cache.

**Measure:** run `dbus-monitor --session` plus a timer around `md_a11y_snapshot` on
GNOME (Files, Firefox). Count method calls per node and the walk time against node count.

### 3.7 Host reply on uncached client inbox relays: verified; real-world frequency suspected

`publish_fanout` publishes to the configured routes and, in parallel, starts
`discover_reply_routes` (`src/core/nostr.c:442–461`). On a cache miss (`:1909–1915`) that runs
a kind-10050 lookup with a 2 s cap (`:1838`). For each eligible inbox relay,
`publish_one_thread` then does a NIP-11 HTTP probe with up to 3 s
(`:323`; `src/core/relay_plan.c:274–296`) and a **fresh** WebSocket connect and handshake
(`nostr.c:326–332`), and frees it after one publish (`:352–353`). The plan is cached for 5 min
(`:1936`); the connections are not. This only matters when the viewer listens solely on inbox
relays the host isn't configured with.

**Measure:** a test fixture where the client's only DM inbox relay is not in the host's
configured set. Time host accept-sent → relay OK, for the first and the second request.

### 3.8 GTK Hosts page rebuild per presence: verified

`presence_changed` queues one idle per callback (`src/manager/hosts-page.c:219–223`) and calls
`render`. `render` runs `clear_list` on Saved and Quick and recreates every row
(`:1366–1398`), with a linear `member_index` per host (`:1383`). Document changes, by
contrast, are coalesced with `read_queued` (`:209–213`). The AppKit Hosts page already
updates only the availability column (probe: `src/macos_manager/hosts_page.m:418–426`).

**Measure:** a GTK Manager with 200 saved hosts and a presence burst from 50 hosts. Count
`add_host_row` calls and main-loop stall time (`G_DEBUG`/sysprof).

### 3.9 Serial host startup: verified (probe), main ordering spot-checked

- The embedded FIPS rendezvous loop (`src/host/main.c:4167–4177`) runs before the relay
  bridge is created (`:4221–4229`).
- Then come the ACL history wait (up to 10 s, event-driven; `src/core/nostr.c:1071–1093`),
  listener/TLS, the encoder, input and a11y init in order (probe: `host/main.c:4293–4396`;
  `src/core/a11y.c:22–39`).
- Daemon mode adds two serial `show_status` calls of up to 5 s each (probe: `host/main.c:3898–3921`).
- All of these are bounded and event-driven, but they add together before "ready".

**Measure:** stamp each phase with `MD_LOG_I` timestamps, embedded and daemon mode, cold and
warm. Report host process start → "ready to accept".

### 3.10 nostrc: verify before dedup, id hashed twice: verified (probe), dedup end spot-checked

Signature verification runs in each relay's message loop before the event is queued (probe:
`relay.c:1661–1685`). Dedup happens later in `pool_collect_event`, which calls
`nostr_event_get_id` (re-serialise and hash) instead of reusing the validated id
(`simplepool.c:1589`, read). With N relays carrying the same backfill or presence events,
that is N Schnorr verifies plus 2N hashes. The parser itself is custom and not deep-cloned,
but each frame is copied twice (probe: `connection.c:331–380`, `relay.c:1615–1625`).

**Measure:** perf/Instruments on the viewer during discovery and inbox backfill with 4
relays. Look for the `secp256k1_schnorrsig_verify` share and the `nostr_event_get_id` count
per delivered event. File it as a Manifest task (`repo:cascadia/nostrc`).

### 3.11 Management IPC: one byte per syscall, full projection per subscriber: verified

- The synchronous `read_json` does a `poll` plus a 1-byte `recv` per byte, for replies up to
  about 40 KiB (`src/core/management_ipc.c:145–156`). That is up to about 80k syscalls per
  call.
- Each Unix subscriber builds its own full projection before revision dedup. The policy
  projection is serialised twice: once for the 8128-byte size check, once to send (probe:
  `:127–152,199–293,614–656`).
- GTK assembles and parses frames on the main loop and `cJSON_Duplicate`s each new snapshot
  (`src/manager/host-client.c:190`). AppKit parses each frame twice (Jansson, then
  Foundation; probe: `src/macos_manager/access_model.m:401–406`).
- Impact is low today (small payloads), but it grows with remembered clients.

**Measure:** time `md_management_call` and count syscalls (`dtruss`/`strace -c`) with 0, 50
and 500 remembered clients.

### 3.12 MCP proxy and HTTP: verified (probe), spot-checked

- Each POST creates and destroys a curl handle (`src/host/mcp_proxy.c:288–304`), and the
  server replies with `Connection: close` (`src/core/mcp_http.c:275`).
- The proxy blocks on `curl_easy_perform` per request, so stdin requests are serial.
- Each request is JSON-parsed in the proxy and again in the server, and each reply is
  re-printed by the proxy (probe: `mcp_proxy.c:95–123,396–430`).
- It's loopback, so the cost is low, but each tool call pays a connect, a parse ×2 and a
  print ×2.

**Measure:** p50 of a no-op `tools/list` round trip through the proxy, compared with direct
HTTP keep-alive.

### 3.13 Screenshot result copies: verified (probe)

PNG to base64 is one buffer. It is then validity-scanned, copied into a cJSON string,
serialised, and copied again into the HTTP reply (probe:
`src/core/mcp_context.c:688–697,745–756,906–930`; `mcp_http.c:941–961`). That is roughly 4×
the base64 size in transient memory for a 4K PNG. The cost is low to medium.

**Measure:** peak RSS and time around a 4K-screenshot tool call.

### 3.14 Logging: verified (probe)

`MD_LOG_*` checks the level before `vsnprintf` (`src/core/log.c:43–65`), but the macros
evaluate their arguments unconditionally (`src/core/log.h:47–50`). No hot-loop logging was
found outside the A/V paths. The DM-rejection log is per event but at DEBUG for history and
duplicates (`src/core/nostr.c:933–935`). Impact is low. Making the macros check the level
inline is a cheap hygiene fix.

### 3.15 Reconnect timings: verified

- The viewer retry uses full jitter from a 500 ms ceiling, doubling to 10 s
  (`src/client/attempt.h:11–14,44–47`), and is cancellable (`src/client/main.c:1060–1074`).
  Fine.
- The embedded and daemon FIPS dial backoff is 100 ms→1 s/2 s (`main.c:1084–1145`). Fine.
- nostrc relay reconnect starts at 1 s ±25% and doubles to 300 s (probe: `relay.c:1802–1835`).
  A relay drop during negotiation therefore costs at least about 1 s.
- The reconnect-to-first-frame cost from the stream deadline is in plan §2.

### 3.16 PTY: no finding

Reads are 16 KiB bursts into a ring with two `memcpy`s and one `vterm_input_write`
(`src/host/host_pty.c:412–437`). Output credit uses the full 64 KiB window
(`terminal_protocol.c:147`). Nothing stands out compared with the A/V items.

## 4. Recommendations (proposed beads, in order)

1. **Discovery barrier** (3.1): early completion with a grace period, cached relay lists,
   parallel DNS. Add time-to-first-frame stage stamps first (these belong with the Wave-0
   instrumentation).
2. **History-wrap filter on the viewer** (3.2): a small change with a large payoff for
   remote signers.
3. **Windowed file credit** (3.3): a small change. Add a throughput test on the slow-link
   fixture.
4. **MCP a11y off the dispatch lock + AX timeouts and node budget** (3.4).
5. **FIPS readiness backoff** (3.5): a one-line constant/backoff change on the host side.
6. **AT-SPI walk round trips** (3.6): measure first.
7. **GTK presence coalescing** (3.8).
8. **Host reply-route prewarm** (3.7) and **parallel host startup** (3.9).
9. **nostrc**: dedup before verify, reuse the validated id (3.10). File it in Manifest.
10. Hygiene: buffered management reads (3.11), MCP proxy keep-alive (3.12), screenshot copies
    (3.13), lazy log arguments (3.14).

Every bead should follow the plan's acceptance rule: before/after numbers from the
measurement above, written to `docs/perf/`.
