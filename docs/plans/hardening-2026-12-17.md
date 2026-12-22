# Metadesk connection hardening: Plan

Date: 2026-12-17. Status: plan only; nothing here is implemented. Baseline: metadesk `cdb19d1`. Reviewed once; the critique is `docs/reviews/hardening-plan-critique-2026-12-17.md` and its verified findings are folded in.

## 1. Goal

Make metadesk a robust remote desktop for Nostr over FIPS. Sessions recover quickly from network and relay faults through a fresh authenticated negotiation. Allowlist changes end or narrow live sessions. Hostile input cannot lock out authorized clients. Hosts are findable in four ways the owner controls. The GTK and macOS Managers and the Windows host get the same guarantees.

The existing session architecture stays: every connection and reconnect starts with a fresh Nostr request, negotiates a new pinned TLS 1.3 connection, and consumes a new one-use stream token.

## 2. Decisions

### 2.1 From the owner (2026-12-17, authoritative)

1. **Recovery.** Keep full renegotiation and make it faster. No resume credential. "Never restores a consumed grant" (`docs/stream-binding.md`) stays an invariant.
2. **Revocation.** Removal from the allowlist ends the active session immediately. Reduced capabilities apply live.
3. **Discoverability.** All four: private presence for allowlisted clients, opt-in public announcement (off by default), LAN discovery, easier first contact (QR, link, NIP-05).
4. **In scope.** Upstream `nostrc` changes, macOS Manager parity with GTK, Windows host and management gaps.
5. **Out of scope.** Changes to the Rust `fips` repository. Making `--fips-mode auto` the default.
6. **Follow-up answers.** Public announcement refreshes every 60 s. Private presence is shown at a glance for all saved hosts. A local removal denies only that client, and upgraded hosts keep accepting allowlisted clients. The slowest supported host upload is 1 Mbit/s.

### 2.2 Made in this plan

| Decision | Choice | Why | Rejected alternative |
|---|---|---|---|
| Blocked send | One writer thread per bound connection with bounded queues and a per-frame deadline | Socket waits leave `client_mu`, so liveness can always run | A send timeout alone: the lock is still held for up to the timeout on every stalled frame |
| Silence bound | 6 s on both endpoints (today 15 s) | Fast recovery is the owner's chosen route to durability | Keeping 15 s: every drop costs 15 s before renegotiation starts |
| Same-account takeover | One successor, held by the host until it has itself declared the old session dead | Two devices can share an account; a new request alone must not evict a live session | Evict on any new request from the same npub; or answer `busy` and let the client retry, which loses replies to rate limits |
| Write deadline | Close after 2 s without write progress, not after a fixed time per frame | A normal keyframe on a slow link takes longer than 1 s | A fixed 1 s per frame (the planning draft) |
| Completing negotiation | A matching acceptance is enough; publish `OK` is checked and reported | The acceptance proves the host got the request, even if the relay dropped before `OK` | Requiring both (the planning draft) |
| Telling a revoked client | Opted-in clients get a terminal `session_end` reason and stop retrying | Otherwise a removed client retries forever and the Manager shows Retrying | Silent close only |
| Local revocation | A per-client local deny record on the host; removing one client never affects the others. Existing hosts keep accepting allowlisted clients after upgrade (owner decision) | One removal must not lock everyone out, and an upgrade must not switch hosts off | The coarse all-clients latch from the November plan, and its "missing means disabled" default |
| Replay ledger | Keyed by (sender, request ID), with per-principal quotas, filled only after policy says the sender is eligible | A stranger cannot spend an authorized client's budget | A larger global cache: only raises the cost of the same attack |
| Refusals to strangers | None when unattended | No signature or publish per hostile request | Keep the correlated refusal: it is an amplifier |
| Relay outage and policy | Deny new remembered admissions unless policy is loaded; keep already-bound sessions at their last enforced mask | A relay outage must not become a desktop outage | Treat transport failure as revocation |
| Capability reduction | Applied live on the same stream for clients that opt in; legacy clients are disconnected | No stale authority either way | Always disconnect: needless for a reduction |
| Private presence | Client-driven query and reply in ephemeral gift wraps (kind 21059), for all saved hosts while the Hosts page is visible | Nothing stored; the host never fans out, so allowlist size and hours stay private | Periodic encrypted status pushed by the host to each client; NIP-78 storage (owner-only by design) |
| LAN identity | mDNS shows node keys only; an account match needs an account-sealed reply | An mDNS advert is unauthenticated | Publishing the account key in TXT |
| Session v2 | Not adopted wholesale; additive optional v1 fields | Correlation and binding already exist in v1 | The November plan's full v2 migration |

## 3. Current state

Read from source at metadesk `cdb19d1`. `nostrc` references come from the local checkout `f6b9e0995`, which is newer than the pins (`NOSTRC_REVISION 6f7a8d025…`, `NOSTRC_FIPS_REVISION 0d990723e…` in `.github/workflows/ci.yml:9-11`, `.github/workflows/release.yml:23-25`, `packaging/release/reviewed-source-pins.json`). Re-verify call graphs, build and export manifests against the exact pin before editing. No builds or tests were run for this plan.

### 3.1 Session lifetime and authorization

- **Admission.** A relay delivers a kind-1059 wrap to `MdNostr`. A bounded DM worker (queue 32, dedup 256; `src/core/nostr.h:174-175`) validates recipient, seal and rumor, then delivers `MdNostrDmInfo`. `host_handle_dm()` (`src/host/main.c:254-338`) applies the configured peer pin, the post-EOSE check and the authenticated timestamp check. It records the bare request ID **before** checking policy, then calls `md_host_access_auto()` or queues the request for attended approval. `host_has_request()` copies the selected `MdHostRequest` into `HostCtx`. `host_rearm_request()` releases the slot, resets negotiation and withdraws the embedded FIPS runtime peer.
- **Binding.** The host requires `stream_tls` (`src/host/main.c:682`, `:1211`), starts the listener and backends, then reserves the 30 s token (`src/core/session.h:207`). The client correlates the acceptance, dials the authenticated route, pins the certificate and presents the bind proof. The token-free ACK must match the acceptance. Capture and dispatch see the stream only after binding. JSON signaling and binary framing are separate contracts.
- **Backpressure.** `on_encoded()` holds `client_mu` across `md_stream_send()` (`src/host/main.c:144-170`). `write_exact()` waits for `WANT_WRITE` with no deadline (`src/core/stream.c:303-320`). Keepalive and the silence check need the same lock. By code reading, a full send buffer during a silent partition can stall the host past its silence bound. This is a hypothesis until reproduced: the existing black-hole case (`tests/direct_ip_session.py:246-259`) never proves the send buffer is full.
- **Liveness.** 5000 ms × 3 = 15 s (`session.h:44-47`). The host pings every 1 s. Any received packet counts.
- **Replay and refusals.** The cache has 256 entries (`src/host/main.c:64`), is global, is keyed by request ID alone, and keeps entries until `expires_at` + 30 s. The poisoning requests are authenticated Nostr messages from **unauthorized** principals. An expected-client pin, when configured, filters other principals first; the vulnerable case needs no pin. The refusal path can sign and wait for publication under `g_host_request_mu`. Bridge deduplication does not replace a host admission ledger.
- **Busy.** While the slot is occupied the host answers `request_refused`, the same reason it gives an unauthorized client. A client cannot tell "busy" from "not allowed", and the same account cannot replace its own dead session.
- **Policy ownership.** `MdNostr` validates and applies the winning private NIP-51 list under `allowlist_mu` (`src/core/nostr.c:1098-1142`); `acl_version` and `allowlist_cv` expose changes. `MdHostAccess` owns request, slot and management revision state under its own mutex and records provenance only as `human`. `md_nostr_allowlist_wait_change()` (`src/core/nostr.h:350`) can coalesce versions, so it cannot enforce every applied removal on its own. `src/host/mcp_nostr_acl.c:69` is a useful lifecycle pattern.
- **Local edits already revoke.** `management_ipc.c:237-251` calls `md_host_access_revoke_peer()` after **every** successful `access.set` or `access.remove`, including an increase or a no-op. So "next session only" (`docs/access.md:177-178`) describes remote changes, not all local behavior. `docs/metadesk-spec.md:423` promises immediate revocation. The two documents disagree.
- **Recovery.** `connect_client_stream()` may wait for the account's daemon route before it learns the host's embedded node key. `negotiate_session()` arms correlation before sending but starts its answer wait after publication. Later stages mix request-start and separate timeouts. A bound client reuses its bridge and retries at 1 to 30 s without jitter (`src/client/main.c:2090-2200`). The host's first daemon route failure exits the process (`src/host/main.c:2036-2052`). A bounded `md_nostr_wait_history()` failure does not exit; the host logs and continues live-only. A built-in FIPS rendezvous reporting `FAILED` is terminal for that node run.

### 3.2 Relays

- `MdIdentity` resolves account identity and keeps relay hints separate from the key. `MdRelayPlan` tracks configured versus automatic provenance and caps the connection union.
- HTTPS discovery checks the actual socket address (`src/core/discovery_http.c:38-99`). WebSocket selection and pool admission only preflight DNS; `nostrc` then dials the hostname (`libnostr/src/connection.c:1044-1093`). This is `md-dc2m`.
- Client routing supports kind 10050 and NIP-65. Host replies use configured relays only (`md-nsze`). One positive relay `OK` counts as sent.
- nostrc reconnect backoff is 1 s to 300 s with jitter (`libnostr/src/relay.c:2582-2583`). WebSocket ping is 25 s, hangup 55 s (`connection.c:716-723`). `nostr_relay_reconnect_now()` exists (`libnostr/include/nostr-relay.h:535`) and only wakes disconnected or backoff relays. Metadesk does not call it.
- macOS release apps cannot verify any public relay: OpenSSL's CA path is the build machine's (`md-egkl`, P1, blocks alpha.6).
- The default relay does not advertise NIP-40, so embedded rendezvous cannot use it (`md-nw4a`, P1).

### 3.3 Discovery, Managers and platforms

- No host presence event exists. Users need an npub, nprofile, hex key, NIP-05 name or saved host (`docs/host-resolution.md`). Only the embedded FIPS node publishes an advert, under its own node key (`src/core/fips_embed.c:68-118`), with `policy: configured_only`.
- The C FIPS mDNS engine owns the DNS-SD cache, interface changes, TTL and goodbye processing and dial pacing (`fipsd/src/mdns/`). Config keys: `node.rendezvous.lan.enabled` (default false), `.service_type`, `.scope` (`fipsd/README.md:2404-2433`). TXT keys: `npub`, `scope`, `v` (`fipsd/src/mdns/advert.h:23-25`). ABI 5 (`fipsd/include/fips/node.h:87`) has a status lookup for a known node key, not a list of LAN peers. An advert is a node-key hint; Noise authenticates the node and the metadesk DM authenticates the account-to-node link. Windows builds select `mdns_unsupported.c`.
- GTK resolves hosts in a `GTask` and applies results on the UI thread with a generation check. Its FIPS preferences load and validate at launch (`src/manager/hosts-page.c:627-629`, `src/manager/prefs.c`); there is no preferences page (`md-yqcl.16`).
- macOS builds `MdManagedLaunch` in `launchConfig:review:error:` (`src/macos_manager/hosts_model.m:691-707`) and never fills `fips_*` (`src/core/managed_launch.h:29-37`). Both Managers have QR paths. Neither address-book sync state nor `lastConnected` measures current availability.
- Launch protocol is version 2 with 17 phases (`managed_launch.h:14`, `:46-50`).
- Saved-host fields: `label`, `notes`, `nip05`, `relay_hints`, `requested_caps`, `tree_format`, `port` (`src/core/managed_store.c:653`).
- Unix management has same-user authentication, bounded v1 JSON, subscriptions and generation/revision fences. Windows stubs the whole transport (`src/core/management_ipc.c:496`, `:515`; `md-wmo6`) although `ipc_win32.c:98-127` builds a current-user DACL for MCP. Its overlapped timeout and blocking flush paths are not usable as cancellation primitives unchanged. Windows FIPS control returns unsupported (`src/core/fips_control.c:823-825`; `md-m1we`). No Windows session E2E is registered (`md-oht6`). CI builds Linux and macOS only (`md-fjgl`).
- A durable latch already exists but the host does not use it. `md_managed_store_unattended()` and `md_managed_store_set_unattended()` (`src/core/managed_store.c:910-924`) keep `local-unattended` through the store's atomic writer and disable in memory before writing. A missing value reads as disabled. The store refuses a host-role binding (`tests/test_managed_store.c:456-461`), and the November plan also defaults `unattended_enabled` to false (`docs/plans/management-ux-2026-11-14.md:445`) and names the method `host.set_unattended` (`:716`).
- Both Managers already run a client-account Nostr bridge in process, through `MdStoreController` (`src/core/managed_store_controller.c:246-251`, opened at `src/manager/hosts-page.c:221` and `src/macos_manager/hosts_model.m:577`). It is in managed-document mode. Neither Manager links a FIPS node.
- `MdHostAccess` has eight observer slots (`src/core/host_access.h:31`); each management subscription takes one (`src/core/management_ipc.c:305`).

### 3.4 Protocol facts checked

- Kind 21059 is an ephemeral gift wrap; relays must not store it ([NIP-59](https://github.com/nostr-protocol/nips/blob/master/59.md)).
- Kinds 78 and 30078 are meant to be served only to their authenticated owner ([NIP-78](https://github.com/nostr-protocol/nips/blob/master/78.md)).
- Expiration is advisory; clients should not send it to relays that do not advertise NIP-40 ([NIP-40](https://github.com/nostr-protocol/nips/blob/master/40.md)).
- NIP-11 has `supported_nips` but no field that says a relay accepts a given ephemeral kind.
- No kind for a device or remote-desktop host was found in the `nips` repository. Unmerged proposals were not checked.

## 4. Design

### A. Bounded stream I/O and recovery of the session slot

**Transport.** Add `md_stream_send_until(stream, type, sequence, payload, length, deadline_ms)` for nonblocking TLS streams. The deadline is one absolute 64-bit monotonic timestamp covering header, payload, partial progress, interruptions and both OpenSSL WANT directions. Keep `md_stream_send()` for low-level callers; negotiated application paths must not use its unbounded behavior. Preserve OpenSSL's same-buffer retry rule and the 50 ms `WANT_READ` slice, clipped to the remaining budget. Invalid arguments fail before writing. An I/O failure or deadline closes and wakes the transport through `md_stream_close()`, even after a partial frame; no sender continues on that framing. `close` is idempotent and interrupts waits. Destruction stays with the owner after I/O has stopped. Bind and ACK use bounded writes too.

**Host writer.** One writer per bound connection, owned and joined by the host session loop.

- The binder is the only writer before handoff. The serve loop stays the only receiver.
- The writer assigns wire sequence numbers, updates send accounting and serializes TLS writes.
- Capture and control producers enqueue immutable owned buffers tagged with the connection epoch and required capability mask.
- `client_mu` protects publication, enqueue eligibility and capture/control state. It never covers socket waits, writer joins or backend calls.
- Audit every host `md_stream_send*` call site: clipboard (`main.c:2432`), tree (`:2445`), action replies (`:868`, `:888`), quality and output state (`:445`, `:501`, `:563`), ping and pong (`:901`), capture (`:165`).
- Move geometry and sequence bookkeeping to the writer's actual video send. A dropped frame is never counted as sent.

Queues: control FIFO, at most 32 packets and 16 MiB; video FIFO, at most 3 frames and 16 MiB. Control has priority between complete packets. A control enqueue that cannot be honored fails the connection. On video overflow, discard queued video, drop video until a new IDR and coalesce the existing IDR request. A frame above the payload limit is a producer error and closes the connection. A single maximum-size frame may fill the video byte budget; that is intended. No retry after a failed write. The client keeps its single application writer and needs no queue in the first release.

**Write deadline.** Close the stream when no byte has been accepted for 2 s. There is no fixed time per frame: a 300 KB keyframe at 2 Mbit/s takes about 1.2 s and must not end the session. The same rule covers the client's pong, input and clipboard writes. (The planning draft used a fixed 1 s per frame; corrected after review.) The minimum supported link rate is open (§8).

**Kernel backlog.** Control priority only works for bytes still in user space. The slowest supported link is 1 Mbit/s of host upload (owner decision), twice the 500 kbit/s video floor (`src/host/main.c:2410`). Keep at most about one second of that link unsent in the kernel: `TCP_NOTSENT_LOWAT` of 128 KiB where available, and `SO_SNDBUF` of 256 KiB elsewhere. A ping then waits behind at most about 1 s of kernel data plus the frame being written. That frame can itself take longer than 6 s; the receive rule below accounts for payload progress. The slow-link gate in §7 runs at 1 Mbit/s.

**Liveness.** Host pings stay at 1 s. Either endpoint declares loss after 6 s without receive progress, seeded at bind. A recognized complete inbound packet renews the deadline. After bind, authenticated TLS payload bytes for a recognized, size-checked packet also renew it. Header fragments and raw TCP bytes do not count. A partial packet has an absolute budget of 6 s plus its advertised payload size at 1 Mbit/s; progress cannot extend that budget. Terminal I/O failure is immediate. The deadline is evaluated independently of capture or send progress. A timeout closes the stream even without a FIN.

**Extra connections.** Remove active-session TLS handshakes from the receive loop (`main.c:2452-2456`). Add a raw reject operation to the `MdStreamServer`/acceptor seam (`src/core/stream.h:91-102`) that drains at most one extra connection per turn without TLS. Keep the bounded candidate path for real negotiation. Check the acceptor's timeout contract first. Raw rejection applies only while no successor token is outstanding; once one is, leave new connections in the backlog until promotion so the successor's dial is not dropped during teardown.

**Replacement.** A fresh, currently authorized request from the same account may reserve **one successor**, only after terminal I/O or the full silence deadline.

- A new request alone, or three missed pings, never displaces a live session.
- The host owner declares death, not the DM callback.
- A fresh same-account request that arrives while the old session still looks alive is **held** as the single pending successor. The host promotes it when it declares the old session dead. If the request expires first, the host sends one `busy`. A second same-account request while one is held replaces nothing and gets `busy`.
- The client keeps one request outstanding per attempt and cancels exactly that one.
- Once the old epoch is terminal, any eligible request can take the idle slot after teardown, but cannot evict a reserved successor.
- An Allow Once session grants no automatic replacement.
- Recheck successor freshness, policy and account ownership on promotion.
- Teardown order: withdraw the old stream, close it, stop producers, join writer and tree work, release inputs and clipboard, withdraw FIPS admission, then promote.
- If a native job cannot be interrupted, keep the old epoch closed and report teardown pending. Never overlap backends or reuse authorization.
- Old callbacks and releases carry the old request ID and epoch and cannot alter a successor.

### B. Bounded admission before any external effect

The replay key is `(authenticated sender hex, request_id)`. After identity, live-delivery, freshness, strict host expiry and request shape checks, obtain a coherent effective remembered grant. Then use separate budgets.

- **Remembered.** Up to 4,096 tracked principals, 32 unexpired IDs each. The quota comes from the retry schedule in §4D: with request lifetime capped at the answer budget (10 s by default) an ID lives about 40 s, in which one device makes at most about eight attempts, so 32 covers four devices on one account. An old client retrying every 1 to 30 s with 180 s requests stays under 16. (The planning draft had eight, which two devices in a retry burst could exhaust.) Allocate principal slots lazily, reclaim only after the last entry expires, and keep tombstones across removal and re-addition. Record eligible IDs before busy, refusal or reservation handling. An exhausted principal is dropped silently until it has space and cannot use another principal's entries. If the principal budget is exhausted, keep existing entries and fail closed for new principals. This does not protect against thousands of independently authorized principals.
- **Attended.** A separate 256-entry ledger; one pending request per sender; at most the existing 16 pending (`MD_HOST_ACCESS_LIMIT`). Record only requests actually inserted in the inbox, atomically with insertion. Without queue or ledger capacity, drop without a signed response. Never evict an unexpired approval tombstone. Entries survive cancel, bind failure and disconnect and expire after the freshness-plus-skew window. A request never admitted, queued or answered has acquired no authority.

Replies:

- Unattended strangers, invalid DMs and replay or overflow drops get no signed reply and no per-request production log line. Use aggregate, rate-limited diagnostics.
- An attended explicit Deny still sends a correlated `request_refused`.
- Eligible busy requests may get a new `busy` reason. Reserve a bounded refusal work slot first. At most one signed busy reply per principal per 2 s and eight per second globally; drop the excess. A full reply queue never blocks admission. Because the same-account successor is held rather than refused (§4A), this limit does not slow recovery.
- Client handling of `busy` as retryable ships in P1.3, with the first host that sends it.
- No signer call, relay publish, FIPS operation or blocking callback runs under `g_host_request_mu` or the access mutex.
- NIP-17 ingress bounds stay. This does not remove the cost of authenticating an incoming wrap.

### C. Live policy at the host

**State.** Add `MdHostGrantSource` to `MdHostRequest`: `NONE` (pending), `ONCE`, `REMEMBERED` (auto, and successful Remember). It replaces the `human` branch in admission. The active slot stores the originally negotiated ceiling, the current effective mask and the applied ACL version. Management snapshots keep generation and revision; `granted` is always the current mask. Replace unqualified slot release with a request-ID-qualified release. `md_host_access_bound()` returns success or failure for the exact still-valid request and mask. Update `host_has_request`, acceptance, bind, rearm and `tests/test_host_access.c`.

**Projection hook.** `MdNostr` gets a host-only synchronous policy projection hook, installed before the ACL REQ starts.

- It runs for **every applied winner**, including acknowledged local commits and a newer unreadable or review-only policy, before the policy transaction is released.
- It receives the version and a borrowed grant lookup against that exact winner.
- It must not call bridge APIs, copy the policy, do I/O or wait for a worker.
- Lock order is `allowlist_mu → MdHostAccess.mu`, everywhere: auto reservation, Remember completion, final admission and bind checks. Never take the ACL lock inside an access critical section.
- It updates the current remembered slot and any approved Remember or successor record, then wakes through the existing nonblocking access observer.
- `md_nostr_allowlist_wait_change()` stays for readiness and diagnostics, not ordered enforcement.
- Stop and drain the bridge, including projections, before destroying access state.

**Transitions.**

| Input | Host behavior |
|---|---|
| Winning removal, zero effective grant, or a newer accepted unreadable or review-only policy | Invalidate the remembered reservation or active slot inside the apply transaction. Wake and close without waiting for a keepalive, relay ACK or Manager. A later re-add cannot clear the revocation. |
| Winning nonzero reduction before bind commit | Abort that negotiation. Never bind or ACK a mask that differs from the acceptance. The client negotiates again. |
| Winning nonzero reduction after bind commit | Apply `current & new_policy & currently_supported`. No packet or dispatch uses lost bits. Send the reduced mask on the same stream to an opted-in client. |
| Increase, duplicate or stale event | Never widen a live grant. Do not resend unchanged state. |
| Relay loss, AUTH recovery or terminal `CLOSED` without a newer policy | Deny new remembered admissions unless readiness is `LOADED`. Keep the last enforced mask on bound streams. Make no remote revocation claim during a partition. A genuine new winner still applies while readiness changes. |
| Allow Once | Unrelated list changes, including to the same principal's remembered entry, neither rewrite nor end the grant. Exact cancellation, kick, local stop-sharing, owner invalidation and normal loss still end it. |
| Role invalidation or shutdown | Deny new admission and close all live and negotiating streams, including Allow Once. |

**Cutover and binding.** Fence acceptance at token reservation and fence bind again at the commit that consumes the token. A losing bind closes the candidate; a consumed proof stays consumed. Bind commit fixes the exact initial ACK mask. Send the ACK first, never publish producer access for a revoked slot, and make the first post-ACK state announce any intervening reduction.

The writer and dispatch take a short authorization permit per packet or backend operation against the current slot and epoch. That permit is the commit point: committed work may finish, and no later operation starts with the old mask. On loss of bits:

- Drop queued frames, trees and clipboard data that need them; cancel outstanding jobs where supported.
- INPUT: release locally held keys and buttons.
- MONITOR: stop monitor controls.
- CLIPBOARD: destroy clipboard state without a final read or write.
- A started TLS frame may finish within its write deadline; otherwise abort the stream.

Neither revocation nor TLS can retract bytes already sent or undo an OS action already dispatched.

**Capability update contract.** Add optional boolean `live_grants` to the v1 `session_request` and acceptance DM. Absent means false; echo true only when both sides support it. Bind and initial ACK shapes are unchanged. Updates use the existing `MD_PKT_SESSION_STATE` envelope with `type:"session_grants"`, `v:1`, the exact `session_id`, a positive safe-integer grant revision starting at 1, and the canonical nonzero capability array. Use a bounded parser separate from quality and output state.

- The host sends the latest complete mask, not bit deltas.
- Updates may skip revisions and never add a bit.
- The client processes them on its receive/UI owner before later input or UI work. It ignores older or identical updates. A conflicting same-revision state, an invalid mask or a wrong session closes the stream.

**Terminal reason.** Before closing a session for removal, the host sends an opted-in client `type:"session_end"`, `v:1`, the exact `session_id` and `reason:"revoked"` on the same envelope, within the write deadline. The client stops automatic retry and reports it; the Manager shows the reason instead of Retrying. A legacy client gets the plain disconnect and keeps retrying into silence. The peer is authenticated in this session and already knew it had access, so this discloses nothing new.

**Local revoke.** In management, `access.remove` and `access.set` to `none` mean local revocation of remembered authority.

1. Validate generation, revision and the supplied policy version.
2. Deny that client in memory, revoke its remembered slot, and persist a local deny record for it, all **before** reporting success or starting remote publication.
3. Then sign and publish the list change.

Owner decisions (2026-12-17): the deny is **per client**, and existing hosts keep accepting allowlisted clients after upgrade. These replace the November plan's coarse `unattended_enabled` latch and its default of false.

- The record is a set of denied client keys, at most 256, in a host-role settings record keyed by the host account. Reuse the atomic writer behind the existing `local-unattended` code (§3.3), and remove that unused client-role latch in the same change.
- A denied client gets a zero grant at admission, at bind and in presence replies, whatever the relay policy says. Other clients are unaffected.
- A missing record means nobody is denied, so an upgrade changes nothing. An unreadable or invalid record denies all remembered admission, with a diagnostic, until it is repaired; Allow Once still works.
- A deny record is cleared in two ways only: a winning policy newer than the deny no longer lists the client (removal confirmed), or the owner explicitly re-allows the client with a nonzero `access.set` on this host. A re-add that arrives from another device does not clear it.
- Management snapshots list locally denied clients with `removal_unconfirmed` for each, so a Manager can show the state. Both Managers add the re-allow flow on the Access page.
- Storage failure leaves the client denied in this process and reports that restart durability was not confirmed.
- Publish failure keeps the deny record and shows "removed here; removal not confirmed on relays".
- Add `access.revoke_local` (`v`, method, generation, revision, peer) for when policy is unavailable. It claims no remote removal.
- No automatic retry of a stale remote edit.
- A nonzero `access.set` flows through the normal projection. Remove the unconditional `md_host_access_revoke_peer()` at `management_ipc.c:251`.
- Headless `access remove` remains a remote policy edit, not an offline local deny.

### D. Signaling and route recovery

**Host startup.**

- First and later requests share one admission failure and cleanup path.
- Retry transient bridge startup failures with cancellable bounded backoff. Tell invalid configuration, account ownership and unsupported builds apart from a network failure; do not retry every `NULL`.
- Keep a created bridge through outages. Expose a degraded or waiting state. A timeout alone never announces readiness.
- Accept live requests once a usable relay has reached EOSE and the authorization path is available. Other subscriptions stay open.
- A per-peer FIPS readiness failure rejects or times out that negotiation, rearms, and leaves the process alive.
- A built-in FIPS node with permanently unsuitable relays reports degraded and needs corrected configuration and a restart. It never opens direct TCP as a fallback.
- Track FIPS relay suitability separately from DM readiness.

**Client attempt.**

- Before negotiation, do only local daemon health checks. Do not wait for the account-key route.
- Negotiate first, then choose the exact target from the acceptance or the pinned account key.
- One answer budget from just before publish: `min(2 × --timeout, 180 s)`, covering signer and relay work and the wait.
- A matching acceptance completes negotiation, even if no `OK` arrived for the request. `OK false`, `CLOSED` or an AUTH failure on **every** route ends the attempt early. Every publish result is still checked and reported.
- Reconnect requests set their lifetime to the answer budget, not the 180 s maximum.
- From acceptance receipt, a separate 10 s monotonic ceiling covers route convergence, dial, TLS, bind and ACK. Each dial gets at most 1 s; TLS and bind use the rest, bind capped at 5 s. The host's 30 s token expiry stays authoritative.
- Clear IDs, tokens and FIPS admission on every failure or cancel. Best-effort cancel only the exact abandoned request.
- Reuse embedded event waits and daemon control snapshots. No relay health polling.

**Retry.**

- After loss, the first delay is uniform in 250 to 500 ms. Double the upper bound to 10 s; choose each delay between half and all of the bound. Reset after a successful bind.
- A real recovery event may wake a delay once per outage. It never creates a retry loop.
- Upstream: an opt-in per-relay reconnect policy for metadesk session routes: 500 ms initial, 15 s maximum after jitter, WebSocket idle ping 10 s and hangup 25 s. Other consumers keep their defaults.
- Call `nostr_relay_reconnect_now()` only on a positively observed network recovery or an explicit Retry, coalesced to one wake per relay per 5 s.
- Never bypass NIP-42 AUTH or server rate-limit deadlines. Preserve reconnect subscription generations and the history-first, live-second wrap deduplication.

**Replies and redundancy (`md-nsze`).**

- Keep configured relays as the compatibility reply path. Additionally reply through the client's validated kind-10050 inbox.
- Discover that author's metadata with bounded scoped REQs on configured discovery routes, never from request-supplied URLs. Start configured publication without waiting for the lookup.
- Reuse `md_relay_metadata_offer()`, `MdRelayPlan` and one signed wrap ID across both paths.
- Cache at most 64 author plans for 5 minutes, scoped to the bridge generation. Only eligible requests populate it.
- At most eight reply-only relay connections within the existing union budget. Never evict an ACL or host inbox connection for them. Peer-only routes get no host AUTH signature.
- Deduplicate canonical URLs. Bound the send by the correlation window. Keep fan-out to already-started routes if one `OK` arrives early.
- No quorum and no guaranteed cross-relay replication.

**Dial safety (`md-dc2m`).**

- `nostrc` gets an additive connection-options constructor, carried through pool and relay construction for the initial dial and every reconnect. Old constructors behave as before.
- The option supplies a cancellable resolver and policy that returns copied numeric destinations for one dial generation.
- Metadesk reuses the actual-address classifier in `discovery_http.c` for automatic WSS routes. Resolve off the shared LWS service thread with bounded workers and deadlines. Reject empty or mixed public and non-public answers. Dial only the checked numeric candidates.
- Keep the original hostname for HTTP authority, SNI and certificate verification, and put the checked numeric address in `ci.address` only. Today nostrc sets `ci.address`, `ci.host` and `ci.origin` all to the hostname (`libnostr/src/connection.c`, same at the pinned revision). **Tested 2026-12-17 on libwebsockets 5.1.0** (the macOS release pin): with a numeric `address` and the hostname in `host`, the client sent the hostname as SNI and `Host`, verified the certificate against it, and did no DNS lookup; a wrong hostname failed with "hostname mismatch", an untrusted CA failed, and a numeric address in both fields failed with "IP address mismatch". The Flatpak pin, 4.3.3, was checked by source only: it takes the SNI and verification name from the same host header. Run the same test on 4.3.3 as part of P3.4. Never redial the hostname after preflight.
- Disable proxy and redirects for automatic routes. Never reuse a pooled connection opened under weaker provenance. Only exact operator-approved URLs are exempt.
- Test the destination decision without a public service.

**macOS release trust (`md-egkl`).** Bundle a versioned, reviewed CA bundle in both released apps. Resolve it relative to the installed app resources, not the build prefix or working directory, and pass it explicitly to relay WSS and HTTPS discovery in packaged builds. Developer builds keep system trust. Missing packaged trust gives an actionable TLS error, with no bypass and no fallback to build-machine paths. Pinned desktop-stream TLS does not use this bundle.

### E. Four discovery mechanisms; none is authority

**E1. Private presence.**

- Presence at a glance (owner decision, 2026-12-17): the Hosts list shows availability for every saved host without the user asking.
- Trigger: the Manager queries all saved hosts when the Hosts page becomes visible, when its relays reconnect, and on manual refresh. While the page stays visible it re-queries a host only when that host's last reply has expired. Nothing is sent while the window is hidden or closed. There is no host push fan-out.
- This sends events on a schedule; it does not poll relays. The reply subscription stays open for the life of the bridge and is never closed and reopened on a timer.
- Privacy cost of the glance mode: relays see the client address every saved host at once, about every five minutes while the Manager is open. That reveals roughly how many hosts the client knows and when the Manager is in use. The disclosure preview says so.
- Owner in the Managers: the client-account bridge that `MdStoreController` already runs (§3.3), extended with the presence purpose. No client child process and no launch-protocol change.
- Signer cost: each query signs and encrypts with the client account, so a refresh costs a few signer calls per saved host. With a signer that would need interaction, or a remote signer (NIP-46), skip automatic queries, show Unknown, and offer **Check availability** per host instead; never prompt for a status check.
- Cancellation: the store controller owns the query. Window close or account switch cancels it and bumps the generation.
- Transport: a small recipient-scoped sealed rumor in a kind-21059 ephemeral gift wrap, not a stored 1059 session DM.
- Routing: queries go to the host's kind-10050 inbox relays, falling back to its configured relays; replies go to the client's inbox through the P3.5 reply path.
- The host keeps one **live** `REQ` for kind 21059 with `#p` set to its own key while the switch is on, re-issued after reconnect and after NIP-42 AUTH. Ephemeral events reach only open subscriptions. The filter has no `since`: NIP-59 randomizes the wrap timestamp, so freshness comes from the rumor's authenticated window.
- `presence_query` v1: fresh 128-bit nonce, 10 s authenticated validity window. `presence_reply` v1: echoes the nonce and carries only `available_to_request`, valid 300 s from issue. The Manager shows the age of the answer ("Available, checked 3 min ago").
- Subscribe before sending. Require post-EOSE delivery. Check `OK`.
- The host replies only for a currently loaded, positive remembered grant with no local deny record, and rechecks policy immediately before replying.
- The host switch is off until enabled.
- Replies carry no grants, port, label, occupancy, ACL size or schedule. There is no negative reply and no "offline" inference: expired, refused, legacy or unreachable all show **Availability unknown**.
- Relays still see addressed `p` tags, timing and approximate size.
- An optional node field is sent only when LAN sharing is also enabled.
- Bounds: a separate purpose queue and dedup namespace on the existing signer, envelope validation and DM scheduling. Kind 21059 never reaches session handlers. At most 64 saved hosts are queried per refresh, sent at no more than eight per second, one outstanding per host; hosts beyond 64 are checked on demand. The responder sends one reply per principal per 30 s and eight per second globally. Rumor at most 1 KiB. Target the exact bound account and match the pending nonce. Ignore duplicates, stale replies and wrong signers.
- Presence never consumes session writer, request ledger or ACL subscription capacity.
- **Correction to the planning draft:** it required NIP-11 evidence of kind-21059 support. NIP-11 has no such field (§3.4). Rely on NIP-01 ephemeral semantics and the relay's `OK`: a rejecting or silent relay yields "unknown". Never fall back to stored gift wraps.

**E2. Public announcement.**

- Host-local opt-in, default false.
- One addressable event, proposed kind **37474** (see §8), `d=metadesk-host-presence`, content `{"v":1}`, NIP-40 `expiration=created_at+180`. Keep the symbolic kind in one registry entry.
- Refresh every 60 s while ready for live requests (owner decision). The event is addressable, so a relay keeps only the newest one per host; the refresh costs one write a minute and no storage growth. The 180 s expiry lets two refreshes be lost before the host stops showing as announced. On disable or role loss, stop scheduling at once and cancel unstarted sends.
- Publish only to explicitly configured announcement relays that advertise NIP-40. Check `OK`.
- Managers browse a configured relay set on request, with exact kind and `#d`, a bounded recent window and `limit:64` per relay. Saved-host lookups also filter exact authors.
- Validate signature, address, version, bounded timestamps and expiry locally. Deduplicate and apply normal replaceable ordering.
- No peer tags, grants, route, node key, label, contact list or occupancy.
- It publicly exposes the host account and approximate uptime. Turning it off cannot erase copies; the last announcement may display until expiry. "Announced" is not "connectable". A public author is never promoted to a saved host or dialed on sight.

**E3. LAN discovery.**

- Opt-in embedded C FIPS mDNS. Keep the service type, node-key TXT and Noise.
- `libfipsnode` ABI 6 adds `fips_node_lan_snapshot(node, out)`: returns `0`, `ENOTSUP` or a lifecycle or argument error; writes nothing on error; fixed-size versioned output. At most 64 resolved nodes with four on-link endpoints each, generation-stamped; scoped IPv6 addresses preserved.
- Append `FIPS_EVENT_LAN_CHANGED` without changing `fips_event` size. Consumers reread the snapshot on change **and on overflow**, drain on a single event-fd owner, and never read or close the descriptor themselves.
- The mDNS fiber keeps owning records and protocol deadlines. Endpoints go on goodbye, expiry or interface loss.
- The Managers use a browse-only, no-auto-dial mode in a per-process embedded browser: no STUN, Nostr, responder or long-lived identity. Report-only mode never feeds unconfigured candidates into dial pacing. This makes both Managers link `libfipsnode` for the first time; gate it at build time and show **LAN discovery unavailable** without it.
- A node hint matches an account only through an account-sealed private reply (E1) or a separately confirmed, explicitly shared association. The first release uses the private reply. No account association goes in QR, public presence or multicast TXT.
- After a valid acceptance names its node, the client may try current checked on-link endpoints for that **exact** node within the same route budget as configured rendezvous, through `fips_node_peer_connect()` and normal peer events. Revalidate on-link scope on dial. Keep Noise and embedded host peer filtering. Never relax transport ACLs.
- Unknown LAN nodes are not shown as hosts. No LAN address or node-to-account mapping is persisted or exported. No session without signaling.
- Unsupported builds show **LAN discovery unavailable**: no raw TCP and no open FIPS admission.
- An old library offers no snapshot; an old host provides no account mapping. Legacy mDNS wire interoperability is kept.
- Windows: port multicast membership, interface index and scope, and net-change events in C `fipsd`. Do not add a second DNS-SD implementation.

**E4. First contact.**

- Keep `nprofile` QR and `nostr:nprofile` copy.
- Add **Copy connection link**: `metadesk://connect/<nprofile>`. OS open and paste both enter the existing review flow.
- Parse one bounded path component only: no credentials, port, query, fragment, escapes or nested URL.
- Accept the existing NIP-05 input. Use `MdIdentity` and full-pin review before saving or connecting.
- Profile hints keep automatic relay provenance. Export optional relay hints only after explicit selection and preview.
- Review identity and fingerprint before saving, launching or signing to a discovered relay.
- Links and QR never carry a grant, token, direct route or credential. A NIP-05 pin mismatch stays a hard stop; "replace saved key" stays a distinct verified action.
- Older apps keep using the standard QR and address text.

### F. Managers and Windows

**Status in both Managers.** Reuse GTK `completed()` generation fencing and the macOS model's immutable projections. Overlay transient status by full host key: `Unknown`, `Private available`, `Publicly announced`, plus a separate `Seen on LAN` mark when matched. A local expiry timer only removes stale observations and never refreshes relay subscriptions. Clear transient state on account or relay change and on window teardown; cancel outstanding checks and discard late callbacks by generation. Keep last-connected history distinct.

**Owner controls.** The running host owns these settings, so the Managers change them through management IPC: a new `host.set_discovery`, fenced by generation and revision, and add the three flags to the snapshot. `MdHostAccess` has eight observer slots; a subscription that cannot get one is refused with an error, and the projection and serve-loop wake-ups use reserved slots. Both Managers show the same controls and a disclosure preview. Each flag is explicit, host-local and default-off: `private_presence_enabled`, `public_announcement_enabled`, `lan_discovery_enabled`, stored in host-role settings, not in the saved-host exchange. Announcement relays use existing configured relay settings. Enabling public announcement with no eligible relay shows unavailable, not published.

**FIPS preferences (`md-yqcl.16`).** Extract validation and application into a GLib-free shared C helper used by GTK `prefs.c` and macOS `launchConfig:review:error:`. GTK keeps GSettings and keyfile storage. macOS uses app-local preferences: `fipsMode` (`daemon` default), `fipsStunServers` (empty array), `fipsConfig` (empty path). The validator ignores mesh preferences for explicit direct routes, accepts `daemon|embedded|auto`, and enforces the absolute-path and STUN mutual-exclusion rules. Inapplicable stored fields do not block a daemon launch; invalid applicable fields block launch with an actionable error. FIPS preferences never enter address-book sync.

**Reconnect status.** Add `MD_LAUNCH_RETRYING` (18) and bump the launch protocol from 2 to 3. Keep the Darwin one-byte layout. Update all readers and writers together. Report Connected once on handoff. On post-bind loss report Retrying once, keep Disconnect available, and show Connected again only after a fresh ACK. Do not record failures for individual automatic retries; a successful rebind records a new connected outcome. Cancel, disconnect or child exit ends retries. Initial nonrecoverable errors keep their phase mappings. Mixed launch versions reject before configuration is accepted; Managers and children ship together.

**Windows management (`md-wmo6`).**

- Extract v1 JSON schema and dispatch, snapshot production and CLI handling from the Unix-only block. Unix transport and authentication are unchanged.
- Use a local byte-mode named pipe with a deterministic per-user, per-host-key name, first-instance exclusivity, a current-user DACL and `PIPE_REJECT_REMOTE_CLIENTS`.
- Server: verify the connecting token's user SID by impersonate and revert before dispatch. Read at most the bounded first frame beforehand if the API needs it.
- Client: verify the pipe server's user SID from its process token before writing commands. Any ambiguity fails closed. A PID or pipe name alone is never identity.
- Keep `--host-key` endpoint derivation. `--socket` on Windows accepts only the local named-pipe namespace and passes the same checks.
- Never cast a `HANDLE` to `int`. Keep `md_management_connect()` and Unix UID helpers platform-local; use the cross-platform `md_management_call()` and subscription interfaces.
- Reuse the DACL builder from `ipc_win32.c`, not its wait and flush behavior. Use overlapped connect, read and write, a 5 s complete-frame deadline, at most eight worker connections and a shutdown event. Cancellation drains the `OVERLAPPED` completion before releasing buffer, event or handle. Never flush synchronously on stop.
- Subscription workers wait on an access observer event, pipe EOF or extra input, and the nearest request expiry, and unwatch before closing handles.
- On stop: stop new operations, stop the bridge, then join workers that might be waiting on relay publication.
- Managed or attended startup fails explicitly without a secure endpoint. Unattended optional-management behavior is unchanged.

**Windows FIPS control and CI (`md-m1we`, `md-fjgl`, `md-oht6`).** The C `fipsd` already has a Windows control endpoint: a TCP listener on `127.0.0.1`, port 21210 by default (`node.control.socket_path` holds the port), with the same request and reply schema as the Unix socket (`fipsd/src/control/control.c:158-183`, `control.h:23-29`; identical at the pinned revision). No upstream work is needed for the endpoint. Add a bounded loopback TCP transport for it in `fips_control.c`. The endpoint has **no ACL**: any local user can connect, and when the daemon is not running any local process can bind the port. So treat its answers as hints only: they may speed up or explain a connection, and never replace the pinned TLS, the token or the account check. Where possible confirm that the listening process is the `fipsd` service before trusting a readiness answer, and never treat unsupported or unreachable control as ready. A same-user check in the upstream control server is an optional follow-up, not a blocker. Never add a Rust daemon dependency. Ship Windows direct pinned-TCP management and session coverage independently of daemon and LAN capability. Add a native Windows push/PR build and a real loopback host/client test with disposable account and signer fixtures. If Unix fixture protocols cannot run on Windows, port the fixture transport, not the production signer's authentication requirements. Native relay and pipe coverage is not desktop capture qualification. Tested live on 2026-12-17 on the Windows VM (Windows 10.0.26300, ARM64) with `fipsd` 0.2.0 built at the pinned revision `0d990723e`: the daemon listened on `127.0.0.1:21210` within 500 ms; `show_status`, `show_peers` and `show_sessions` sent in metadesk's existing one-line JSON framing all returned `status: ok`, and the status reply carries `npub`, `state` and `peer_count`; an unknown command and a malformed line each returned `status: error`. The port was unreachable through the VM's LAN address and from another machine, and a second bind was refused while the daemon ran. With the daemon stopped, connections were refused and an ordinary process could bind the port, which is why answers stay hints. Build notes for P6.4: the recipe in `fipsd/README.md` works with `-DGO_WARNINGS_AS_ERRORS=OFF`, and `fipsd.exe` needs `libnostr-json.dll` (built under `libjson/`) beside it or on `PATH`, otherwise it exits at once with no output. Not tested: a second local user connecting (the no-ACL statement is from source), Wintun/TUN, readiness with a real peer, and metadesk's own client, which still reports unsupported on Windows.

## 5. Wire and version compatibility

| Change | New host, old client | Old host, new client |
|---|---|---|
| `input_edges` (optional, v1) | No offer, no echo; legacy combined clicks and key combos. | No echo; send only legacy combined clicks and key combos. |
| `live_grants` (optional, v1) | Initial grant as today. A reduction disconnects the client cleanly. | Initial grant only. The client must not claim live enforcement. |
| `busy` refusal reason | Old clients may ignore it and time out as today. | New clients treat the old generic refusal as "refused", not "busy". |
| `session_end` reason | Sent only when `live_grants` was echoed. An old client gets a plain disconnect and keeps retrying. | Never sent; the client retries as today. |
| No reply to strangers | An unlisted old client times out instead of reading a refusal. | Unchanged. |
| 6 s silence bound | Each side enforces its own bound. | Same. |
| Reply on kind-10050 inbox | Old clients still receive on the configured overlap. | New clients keep their compatibility subscriptions. |
| Presence (21059), announcement | Ignored by old peers. | Status shows Unknown. |
| Launch protocol 3 | Rejected before launch; Manager and client ship together. | Same. |
| `libfipsnode` ABI 6 | LAN status is gated at build and run time; mDNS wire format unchanged. | Same. |

Release gate: verify both baseline v1 parsers tolerate the new optional members before any emission. The binary frame version is unchanged. No allowlist, saved-host or binding-token migration is needed.

## 6. File-by-file impact

Where a build or platform entry point is not named, find the owner by symbol, test registration or pin before editing.

| Paths | Changes |
|---|---|
| `src/core/stream.{c,h}`, `src/core/session.{c,h}`, `src/host/main.c`, `src/client/main.c` | Deadline send, raw extra-connection rejection, interruptible teardown, shared liveness budget, host writer and epoch, replay ledger, successor, stage budgets, retry, `live_grants`, `busy`, grant-state parsing. Land stream and host writer together. Land capability publication and enforcement together. |
| `src/core/host_access.{c,h}`, `src/core/nostr.{c,h}`, `src/core/management_ipc.{c,h}` | Grant provenance and ceiling, conditional bind and release, ordered ACL projection, readiness notification, reply routing, presence, latch commands. Incoming and locally committed winners share policy transaction logic. `src/host/mcp_nostr_acl.c` keeps its own transport policy. |
| `src/core/relay_plan.{c,h}`, `src/core/discovery_http.{c,h}`, `src/core/identity_resolver.{c,h}` | Reply and presence routes; expose the address classifier for dial policy; connection-link normalization ahead of key and NIP-05 resolution. Pin enforcement unchanged. |
| `src/core/fips_embed.{c,h}`, `src/core/fips_control.{c,h}`, `src/core/ipc_win32.c`, `src/core/ipc.h` | LAN capability detection, browser-mode handle, copied snapshot, exact-peer LAN path, Windows FIPS control over loopback TCP, cancellable pipe primitives for management. LAN needs ABI 6; Windows direct TCP does not. |
| New `src/core/host_presence.{c,h}` | Bounded v1 presence codecs and transient status projection for host and Managers. Transport stays `MdNostr`. |
| `src/core/managed_store.{c,h}`, new host-role settings record, `tests/test_managed_store.c`; `src/core/managed_launch.{c,h}`, `src/manager/launch.c` | Remove the unused client-role `local-unattended` latch; reuse its atomic writer for a host-role record holding the local deny list and the discovery booleans; shared FIPS preference application; launch version 3. The saved-host schema and `metadesk-hosts/1` exchange format do not change. |
| `src/core/managed_store_controller.{c,h}` | Presence query and announcement browse on the Managers' existing client bridge, with cancellation. |
| `src/manager/hosts-page.c`, `src/manager/prefs.{c,h}`, `src/manager/window.{c,ui}`, `src/manager/org.metadesk.Manager.gschema.xml`, `.desktop` | Presence and LAN view, sharing controls, link handling, reconnect status, shared FIPS validation, preferences page. Follow the GNOME HIG (`AdwPreferencesPage`). |
| `src/macos_manager/hosts_model.m`, `hosts_page.m`, `hosts_launch.m`, `host_qr.m`, `Info.plist.in` | Transient status, FIPS and sharing controls, URL scheme registration and review, reconnect display. QR rendering and bounded image scanning stay. |
| `nostrc/libnostr/include/nostr-connection.h`, `libnostr/src/connection.c`, `libnostr/src/relay.c`, pool declarations and construction sites | Opt-in dial and reconnect options applied to every dial generation. Defaults unchanged. `libgo/src/hash_map.c` is not a prerequisite. |
| `nostrc/fipsd/include/fips/node.h`, embedded node build and export files, `fipsd/src/mdns/{mdns.c,mdns.h,mdns_unsupported.c}`, platform socket and netmon files | ABI 6 snapshot, event, report-only mode; Windows multicast. Control server changes only if the Windows endpoint is missing. Update upstream version sources and `VERSION_MANIFEST.md` in the same commits. |
| `.github/workflows/{ci,release}.yml`, `packaging/release/reviewed-source-pins.json`, `packaging/macos/{build-deps.py,deps.lock.json}`, macOS and Flatpak assembly manifests | Windows gate, packaged trust, pin advances. Move SDK and FIPS pins independently to exact reviewed commits, with matching cache keys, SDK builds and lockfile. Do not jump both to the local checkout. |
| `tests/direct_ip_session.py`, `tests/test_stream.c`, `tests/test_host_access.c`, `tests/test_capability_grants.py`, `tests/nostr_acl_fixture.py`, `tests/nostr_routes_fixture.py`, `meson.build` | The matrix in §7. Extend `account_startup_fixture.py` only for reusable hooks. Presence, LAN and Windows management tests go in native suites, not only codec unit tests. |
| `docs/access.md`, `docs/stream-binding.md`, `docs/host-resolution.md`, `docs/host-management.md`, `docs/host-lifecycle.md`, `docs/metadesk-spec.md`, `README.md` | Record these decisions. Resolve the revocation contradiction (§3.1). Supersede the November plan's full-v2 and disconnect-on-reduction requirements; keep its Allow Once and durable-local-revoke policy. |

## 7. Verification

Use temporary identities, private relays and explicit frame, callback or backend barriers. A deadline is a watchdog or protocol limit, never evidence of readiness. Report native, simulated, skipped and unrun checks separately. Red tests land before their fixes as Meson `should_fail` tests, and flip to normal tests in the commit that fixes them, so the default branch stays green.

| Gate | Required evidence |
|---|---|
| **Red first: saturated send** | Extend the host binding and capture fixture with deterministic encoded output and small socket buffers, using the byte-proxy pattern in `tests/direct_ip_session.py`. Stop draining while holding sockets open. Assert the sender reaches `WANT_WRITE` before the watchdog. On baseline, show the host cannot reach timeout and rearm. After the fix, assert bounded close and rearm, intact framing on a healthy path, and a newly bound session. Keep the low-traffic black-hole case. Add a slow-link case (rate-limited proxy, large keyframes) that asserts no false loss on either side. |
| **Red first: replay exhaustion** | On an unattended host without `--npub`, deliver more than 256 distinct, live, well-formed requests from ungranted test accounts, then a legitimate one. Drive delivery with barriers, not a burst that only fills the 32-wrap bridge queue. On baseline, show that the legitimate request reached `host_handle_dm` and was rejected by the full cache; a wrap dropped by the bridge queue would pass for the wrong reason. After the fix, require no stranger reply or TCP attempt, then a successful bind. Also: same ID across senders, a principal hitting its own quota, expiry boundaries, rewrapped replay, attended queue separation. Update the direct-IP fixture's old stranger-refusal assertion. |
| **Recovery and binding** | FIN/RST, silent loss, write saturation, live same-peer non-takeover, one dead-session successor, a different peer unable to evict, cancellation and owner invalidation at each stage. Assert a fresh request ID, session ID, token and ACK; old proofs fail. First-route failure followed by reuse of the same host process. A delayed `OK` cannot reset the attempt deadline. |
| **Live policy** | Inject winning, stale and duplicate signed events. Force remove then re-add before a waiter could run. Stage a negative-OK edit and a reflected pre-OK event. Hold acceptance and bind at barriers and let removal win on either side. For reductions, test output suppression and dispatch denial per bit, client UI gating, input release and clipboard disposal. Cover Allow Once, outage versus unreadable winner, failed deny-record write, failed publication, restart with a deny record present, other clients unaffected by one local removal, re-allow clearing the record, and legacy reduction disconnect. A removed opted-in client receives `session_end`, stops retrying and reports it; a legacy client is only disconnected. |
| **Relay, TLS, discovery** | Disjoint inboxes and configured fallback; silent, disconnected, AUTH-refusing and reconnecting relays; history-then-live dedup. Assert hostname verification with numeric dial destinations; reconnect revalidates and cannot inherit a weaker connection. Test the assembled macOS app with relocated resources, trusted and untrusted certificates and missing CA data. Inspect private and public wire disclosure, filtered queries, no storage fallback, a relay without NIP-40, expiry and default-off behavior. For LAN, use the upstream in-memory I/O seam for goodbye, expiry, interface churn, forged hints and overflow, then a native two-peer Noise and session smoke. |
| **Managers and Windows** | Launch round-trip with every FIPS mode and direct-route bypass; mismatched launch versions rejected; QR, link and parser parity; NIP-05 pin mismatch; cancellation; stale worker completion after account switch. On Windows: same-user success; distinct-SID, remote and duplicate-endpoint denial; stalled requests and stop during accept, read, write and subscription; then a real authenticated TCP reconnect and management kick. Unsupported or skipped is not a pass. |

Commands: `meson test -C build` for the suite; `meson test -C build 'TCP stream transport' 'session JSON + state machine'` for targeted runs; `python3 tests/direct_ip_session.py` through its Meson registration (`NIP-5F host session quoted seal`). Run the sanitizer profile in `docs/testing-sanitizers.md` for A, B and C. Run the `nostr-protocol-smells` review before merging any relay-touching phase (AGENTS.md).

## 8. Open questions

1. **Kind for the public announcement.** 37474 is still a proposal. On 2026-12-17 a query for kind 37474 returned no events from nine public relays (relay.damus.io, nos.lol, relay.primal.net, nostr.wine, relay.snort.social, offchain.pub, relay.sharegap.net, purplepag.es, nostr.mom; relay.nostr.band did not connect), and the kind is not in the `nips` registry. That shows no visible use today, not a reservation: unmerged NIP proposals and private relays were not checked. Record the kind in one registry entry before any release publishes it.

Resolved on 2026-12-17, and folded into the sections above: announcement refresh (60 s, §4E2), presence at a glance (§4E1), per-client local deny with no change for upgraded hosts (§4C), the 1 Mbit/s slowest link (§4A), the Windows FIPS control endpoint (§4F) and libwebsockets address pinning (§4D). The Windows endpoint was then confirmed against a live daemon (§4F). One check remains inside its work item rather than as a question: the pinning test on libwebsockets 4.3.3 (P3.4).

## 9. Risks and rollback

- A rollback build ignores local deny records, so a locally removed client whose removal never reached the relays can connect again. Confirm remote removal before rolling back.
- Old hosts do not enforce live remote changes. The new client must not claim they do.
- Public announcements and earlier relay or network observations cannot be erased.
- The writer thread changes send ordering and teardown. Land it with the saturated-send test and the sanitizer run.
- A 6 s bound may cut sessions on links with long stalls. Watch the E2E matrix across NAT before release.
- Move only the relevant upstream pin when rolling back an upstream feature, and keep the matching consumer and build contract.
- Missing new settings preserve existing behavior, except that discovery stays off.

## 10. Execution index

Phases ship independently. All items are filed in beads under the epic `md-84ok` and land on the `hardening` feature branch; each item is built in its own worktree and merged there once its "Done when" holds.

"Q1" in Depends on refers to the open question in §8.

**Status on 2026-12-18 (branch `hardening`).** Built item by item in separate worktrees and merged after each item's tests passed on the merged tree.

- **Merged:** every item in the table below except P0.2. The nostrc changes (P3.3a, the upstream half of P3.4, P5.3a, P6.5 and the recovery-filter option) are on branch `metadesk-hardening` in nostrc at `79950243`, pushed but not merged into nostrc `master`; both Metadesk pins point at that revision.
- **P0.2:** the separate fails-first run on unpatched code was not done; the lockout case is covered by the limit-filling tests merged with P1.3.
- **Owner decisions after the first pass:** kind 37474 is adopted for the public announcement and a NIP is to be drafted (`md-84ok.24`), which closes Q1 in §8; a user-requested **Check availability** may prompt the signer; a second local Windows account was created for the management-pipe test and removed afterwards.
- **Deviations from this plan in the merged code:** Darwin caps the send buffer at 128 KiB, not 256 KiB (§4A); the host has no retry around bridge creation at startup (§4D); the private presence reply carries an optional FIPS node key, which §4E3 requires for the LAN mark although §4E1 says the reply carries only availability; Metadesk's Windows build does not use embedded FIPS, so LAN discovery is not available there even though the library now supports mDNS on Windows (P6.5).
- **Release item 4 follow-up:** `md-84ok.23` now exercises two 960 KiB frames over pinned TLS at 1 Mbit/s; the original watchdog closed before the first frame completed. `md-84ok.28` keeps the newest 16 pending presence wraps and paces unwraps independently of the reply limit. The loopback queue test answers the query that the old policy discarded.
- **Release item 4 shutdown and mixed-mode follow-up:** `md-84ok.33` now checks for clean SIGINT exit from an embedded host with a bound session. Both the Linux VM reference build and the patched build exited cleanly with an unavailable bus and with a fresh, isolated session bus. Host shutdown stops the runtime before releasing its listener, removing the pinned library's synchronous live-stack unlisten from that path. B2's exit 137 still has no captured stack; stage logs distinguish desktop backend, runtime, listener and signaling teardown on a recurrence. The mixed-mode fixture (`md-84ok.26`) now checks the acceptance, dial and stand-in boundaries separately and waits for the forwarding connection to end before the next case. These checks do not establish a cause for either historical failure.
- **Checks still open:** the native GTK Manager on a Linux desktop (hosted Linux CI builds and tests it); the opt-in Linux access e2e (P0.3); hosted macOS CI fails one test that also fails before this work (`md-yuvn`); the mixed embedded-and-daemon FIPS test fails intermittently (`md-84ok.26`); bracketed IPv6 literals in discovered relay URLs are rejected by the SDK before resolution (`md-dc2m`).

| # | Work item | Bead | Goal | Done when | Key files | Depends on | Size |
|---|---|---|---|---|---|---|---|
| P0.1 | Red: saturated send | `md-84ok.1` | Reproduce or refute the stall | `should_fail` test fails on baseline with the sender proven at `WANT_WRITE`, or the hypothesis is recorded as disproved | `tests/direct_ip_session.py`, `tests/test_stream.c` | none | S |
| P0.2 | Red: replay exhaustion | `md-84ok.2` | Reproduce the lockout | `should_fail` test shows the legitimate request reached `host_handle_dm` and was rejected by the full cache | `tests/test_session_history.py` (registered at `meson.build:1399`) | none | S |
| P0.3 | Stale history assertion | `md-b5nm` | Opt-in access e2e passes again | Assertion matches `live_only_dms` behavior | `tests/access_session_e2e.py` | none | S |
| P1.1 | macOS release trust | `md-egkl` | Released apps verify public relays | Assembled app completes a verified TLS handshake from relocated resources | `packaging/macos/`, relay and discovery TLS setup | none | M |
| P1.2 | Bounded send and host writer | `md-84ok.3` | No lock held across socket waits | P0.1 passes; slow-link case passes at 1 Mbit/s; all host send sites audited; `md-0ilz` close-ordering race fixed; sanitizers clean | `stream.c`, `host/main.c` | P0.1 | L |
| P1.3 | Admission ledger and quiet refusals | `md-84ok.4` | Strangers cannot lock out clients | P0.2 passes; no signer or publish under `g_host_request_mu`; client treats `busy` as retryable | `host/main.c`, `host_access.c`, `client/main.c` | P0.2 | M |
| P1.4 | Embedded rendezvous relay | `md-nw4a` | Embedded mode works out of the box or says why | NIP-40-capable rendezvous relays chosen explicitly, or an unsupported-configuration report; the general signaling default is not silently changed | `fips_embed.c`, README | none | S |
| P2.1 | Access state and ACL projection | `md-84ok.5` | Ordered enforcement of every winner | Unit and private-relay tests for all §4C transitions | `host_access.c`, `nostr.c` | P1.3 | L |
| P2.2 | Live grants and terminal reason on the wire | `md-84ok.6` | Reductions apply live; removals disconnect and say why | Mixed-version matrix in §5 passes | `session.c`, `host/main.c`, `client/main.c` | P2.1, P1.2 | L |
| P2.3 | Per-client local deny | `md-84ok.7` | A local removal survives relay failure and restart, and affects only that client | Failed-write, failed-publish and restart cases pass; other clients unaffected; snapshot fields and re-allow flow in both Managers; old client-role latch removed | `managed_store.c`, `management_ipc.c`, both Access pages | P2.1 | M |
| P2.4 | Liveness, held successor, unified admission | `md-84ok.8` | 6 s detection; same-account replacement of a dead session | Recovery and binding gate passes, including the client-notices-first case | `host/main.c`, `client/main.c`, `session.h` | P1.2, P1.3 | L |
| P3.1 | Client stage budgets and retry | `md-84ok.9`; `md-yqcl.17` item 4 | Fast, jittered renegotiation; no wait for the account-key route | Budgets asserted; acceptance without `OK` completes; delayed `OK` cannot extend an attempt | `client/main.c` | P2.4 | M |
| P3.2 | Host startup resilience | `md-84ok.10` | Host survives relay and route faults at start | First-route failure then successful session on the same process | `host/main.c`, `host/lifecycle.c` | none | M |
| P3.3a | nostrc reconnect policy and wake | `md-84ok.11` (nostrc) | Relay recovery in seconds, not minutes | Upstream tests pass; `md-n7j6` fixed or verified | nostrc `relay.c`, `connection.c` | none | M |
| P3.3b | Adopt the nostrc pin | `md-84ok.12` | Metadesk uses the reconnect policy | Pin, cache keys and lockfile advanced together; `nostr.c` opts in | `.github/workflows/`, `packaging/`, `nostr.c` | P3.3a | S |
| P3.4 | Dial policy | `md-dc2m` | No rebinding window | Rebinding-resolver fake test passes at the new pin; pinning test repeated on libwebsockets 4.3.3 | nostrc `connection.c`; `relay_plan.c`, `discovery_http.c` | none | M |
| P3.5 | Inbox replies | `md-nsze` | Answers reach the client's kind-10050 relays | Disjoint-inbox test passes; strangers cannot make the host dial | `nostr.c`, `relay_plan.c` | P1.3 | M |
| P4.1 | Shared FIPS preferences | `md-yqcl.16` | macOS parity and a GTK preferences page | Launch round-trip with every mode on both Managers | `managed_launch.c`, `prefs.c`, `hosts_model.m` | none | M |
| P4.2 | First contact | `md-84ok.13`; `md-7c86` item 4 | Link, QR and NIP-05 through one review flow | Parser parity tests on both Managers; URL scheme registered | `identity_resolver.c`, `hosts-page.c`, `host_qr.m`, `Info.plist.in` | none | M |
| P4.3 | Reconnect status | `md-84ok.14` | Managers show Retrying or the end reason | Launch protocol 3 round-trip; mismatched versions rejected | `managed_launch.{c,h}`, `hosts_launch.m`, `src/manager/launch.c` | P3.1, P2.2 | S |
| P5.1 | Private presence at a glance | `md-84ok.15` | The Hosts list shows which hosts are available | Wire-disclosure inspection passes; default off; no signer prompt; nothing sent while hidden | `host_presence.{c,h}`, `nostr.c`, `managed_store_controller.c`, both Managers | P2.1, P2.3, P3.5 | L |
| P5.2 | Public announcement | `md-84ok.16` | Opt-in public findability | Expiry, NIP-40-off relay and default-off cases pass | `host_presence.c`, `nostr.c`, both Managers | Q1 | M |
| P5.3a | LAN snapshot upstream | `md-84ok.17` (nostrc) | ABI 6 with report-only mode | Upstream in-memory tests pass | nostrc `fipsd/include/fips/node.h`, `fipsd/src/mdns/` | none | L |
| P5.3b | Adopt the FIPS pin | `md-84ok.18` | Metadesk builds against ABI 6 | FIPS pin, cache keys and lockfile advanced together | `.github/workflows/`, `packaging/` | P5.3a | S |
| P5.4 | LAN in metadesk | `md-84ok.19` | Seen-on-LAN mark and exact-node LAN dial | Two-peer native smoke passes; Managers build with and without `libfipsnode` | `fips_embed.c`, both Managers | P5.1, P5.3b | M |
| P6.1 | Windows CI | `md-fjgl` | Compile gate on push and PR | Job green on the default branch | `.github/workflows/ci.yml` | none | M |
| P6.2 | Windows management | `md-wmo6` | Authenticated management pipe | SID, remote and duplicate-endpoint denial tests pass | `management_ipc.c`, `ipc_win32.c` | P6.1; land after P2.3 so the dispatch extraction carries the new methods | L |
| P6.3 | Windows session E2E | `md-oht6` | Reconnect and keepalive proven on Windows | Loopback host/client test registered and passing | `tests/`, `meson.build` | P6.1, P1.2 | M |
| P6.4 | Windows FIPS control | `md-m1we` | Daemon mode on Windows | metadesk's own client reaches a real `fipsd` on the Windows VM (endpoint itself confirmed 2026-12-17); real-peer readiness, missing-daemon and missing-peer negatives; answers treated as hints | `fips_control.c` | P6.1 | M |
| P6.5 | Windows mDNS | `md-84ok.20` (nostrc) | LAN discovery on Windows | Native gate passes; unsupported stub retired | nostrc `fipsd/src/mdns/` | P5.3a | L |
| P7 | Docs | `md-84ok.21` | One consistent contract | Files in §6 updated; spec and `access.md` agree | `docs/`, `README.md` | each phase | S |

Related open beads, not redefined here: `md-yqcl.17` items 1 to 3 (mixed-mode rendezvous qualification) stay a separate qualification task. `md-yqcl.12` (node-key storage hardening) and `md-8xlg` (macOS on-screen qualification, blocked on signing `md-wdi3`) stay separate. `md-iut9` is closed and remains the compatibility workaround.

## 11. References

- `docs/stream-binding.md`, `docs/access.md`, `docs/host-resolution.md`, `docs/host-lifecycle.md`, `docs/host-management.md`, `docs/metadesk-spec.md`
- `docs/plans/management-ux-2026-11-14.md` §3.8 to §3.10; `docs/reviews/nip42-session-adoption.md`; `docs/reviews/slop-audit-nostr.md`
- `docs/testing/e2e-matrix.md`, `docs/testing-sanitizers.md`
- NIPs: [01](https://github.com/nostr-protocol/nips/blob/master/01.md), [11](https://github.com/nostr-protocol/nips/blob/master/11.md), [17](https://github.com/nostr-protocol/nips/blob/master/17.md), [40](https://github.com/nostr-protocol/nips/blob/master/40.md), [59](https://github.com/nostr-protocol/nips/blob/master/59.md), [78](https://github.com/nostr-protocol/nips/blob/master/78.md)
