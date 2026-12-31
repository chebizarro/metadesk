# Host stream binding (md-mrw)

Metadesk uses **v1 session signaling** and version-1 binary framing. The
one-use stream proof and request correlation are required; the live-grant
extension is optional. It is not a migration to a new session protocol.

1. The host records the authenticated Nostr request and its authoritative grant.
   At acceptance it rechecks the current per-client allowlist policy and computes
   `requested & entry_grant` (also applying local `--no-input`). Zero is refused.
   Legacy/malformed grants default to zero; see [grant format v1](access.md).
   Once listener/capture/backend startup is complete, it reserves a CSPRNG
   256-bit token for 30 seconds on the monotonic clock and publishes acceptance.
   Startup cannot spend the client's bind/ACK budget. Entropy failure denies
   access; there is no fallback.
2. The existing NIP-17 `session_accept` DM additionally carries `stream_token`
   and `tls_cert_sha256` (64 lowercase hex characters each). The request must
   advertise `stream_tls: "tls13-sha256"`; otherwise the host refuses before
   reserving any token. Secrets are ephemeral: never log or persist the token.
   The client completes TLS 1.3 and pins the SHA-256 DER certificate digest
   before sending any application bytes. See the [transport threat model and
   compatibility policy](../src/client/README.md#transport-encryption-md-lp7i).
   With an embedded FIPS node on either side, the request and the acceptance
   also carry `fips_node`: the npub of the sender's node, which has its own
   key rather than the account key. The account's seal on the DM is what
   ties that node to the account. The client dials the host's `fips_node`.
   A host listening on an embedded node closes, before starting the TLS
   handshake, a candidate whose authenticated mesh peer is not the
   request's `fips_node` (or, for a request without one, the requesting
   account's own key). A present but malformed `fips_node` fails the parse. The
   modes may differ between the two sides: a client with an embedded node
   whose host names no `fips_node` dials the node carrying the host
   account's own key (the host's daemon), and a daemon-mode client dials the
   `fips_node` an embedded host names instead of the host account's key.
   The field replaces no other check: token, pin and deadlines all apply.
3. A candidate TCP connection's first application packet must be
   `MD_PKT_SESSION_INFO` with exactly
   `{"type":"session_bind","v":1,"session_id":"...","stream_token":"..."}`.
   The entire JSON is bounded to 8 KiB, with a five-second total read deadline.
   Invalid, expired, duplicate and replayed proofs close the candidate.
4. The host compares the negotiated ID and token (constant-time token compare),
   rechecks that the exact grant in the acceptance is still authorized before
   consuming the token, and replies with a **token-free** `session_accept`
   containing the original grant and tree format. The client validates that ACK.
   A consumed token is not restored if sending the ACK fails.
   Only then does the host publish the connection to capture/tree/dispatch.
5. The grant belongs to that stream, not to a later accepted socket. Video
   requires `VIDEO`, tree requires `AGENT`, actions require `AGENT | INPUT`, and
   raw input requires `INPUT`. Denied dispatch and duplicate binding close the
   stream. During an active session the host rejects extra TCP connections
   without a TLS handshake (up to one per receive-loop turn).

Legacy clients that echo `session_accept` as their stream handshake are
incompatible and fail closed. Legacy hosts without tokens are not accepted by
the updated managed client. Direct unauthenticated TCP hosting is disabled,
including fallback after absent/failed signaling. Pinned TLS protects the bearer
proof and media on both direct TCP and FIPS. The identity authority is the
authenticated Nostr acceptance, not a public CA or the IP address.

On disconnect the host rearms admission: a fresh Nostr negotiation is required
for a new stream, with a new session ID and token. It never restores a consumed
grant. Wrong candidates do not consume an otherwise unexpired reservation.
Admission handles one candidate at a time with a bounded wait. The token
lifetime starts when acceptance is prepared, after capture/backend startup.

## Request correlation (md-6ns)

NIP-59 randomizes gift-wrap `created_at` up to two days in the past, so the
DM subscription's `since` must cover that window and cannot separate a live
negotiation from relay history. A relay that retains history replays earlier
requests to a new host and earlier acceptances to a new client. Correlation is
therefore semantic, inside the encrypted, seal-authenticated rumor.

Correlation fields (still `"v":1`):

- `session_request` adds `request_id` (fresh CSPRNG 128-bit value, 32 lowercase
  hex characters, per negotiation and per reconnect), `issued_at` and
  `expires_at` (integral Unix seconds). The client sets the window to its own
  wait for an answer, capped at 180 seconds. Entropy failure aborts the request.
- `session_accept` (the DM) echoes the request's `request_id`. The token-free
  stream ACK and `session_bind` are unchanged.

Host rules, before the allowlist and before latching its single negotiation:

1. Only **live** requests are answered: the gift wrap must arrive after its
   relay subscription's EOSE, in that subscription's ordered delivery
   (`nostr_simple_pool_get_callback_live_since`). Stored history and
   post-reconnect catch-up are ignored. A usable relay can deliver live traffic
   even if another is still catching up. A ten-second startup history wait is
   diagnostic; its timeout neither establishes readiness nor closes subscriptions.
2. The request must carry `request_id`/`issued_at`/`expires_at`, with
   `0 < expires_at - issued_at <= 180`, `issued_at <= now + 30`,
   and the rumor's own (non-randomized) `created_at` within 30 seconds of
   `issued_at`. Admission also requires `now < expires_at`: clock-skew
   tolerance does not extend the host's admission deadline.
3. The host only records eligible requests in its bounded replay ledger. An
   unattended request with no eligible grant gets no signed reply. See
   [admission limits](host-management.md#admission-limits).

Client rule: only an acceptance from the pinned host, addressed to the client
(NIP-17 recipient validation), whose `request_id` equals the current pending
request, carrying a token, `session_id` and a non-zero grant within the
requested capabilities, and whose rumor is not older than `issued_at - 30`, is
taken. It is matched at most once. Replays of earlier sessions' acceptances,
answers to another request, and uncorrelated acceptances are ignored and
logged without the token. Late answers after the client's deadline are ignored.
Other clients' acceptances are addressed and encrypted to them, so they are
never delivered. Event-id deduplication across relays/reconnects remains in
`nostr.c` (md-70v.1), with one refinement. A wrap or rumor id seen only as
history (for example during one relay's post-reconnect catch-up) is delivered
again, exactly once, when its first live copy arrives from any relay.
Otherwise a history copy from one relay would suppress the live copy from
another, dropping a legitimate request. Every other repeat is a duplicate, and
the handlers are idempotent on replay.

Compatibility: as with md-mrw, host and client must be upgraded together. A
legacy client's request (no `request_id`) is ignored by an updated host as
`uncorrelated`, and the client times out. An updated client ignores a legacy
host's acceptance (no `request_id`) and times out. Both fail closed, without
granting a stream. The host requires the client to request after the host is
listening. A request published before the host's subscription reached EOSE is
history. Clock skew beyond 30 seconds fails closed.

## Live grants and revocation

`session_request` and the acceptance DM may carry the optional boolean
`live_grants`. Absent means false. A supporting host echoes true only for a
client that requested it. The bind and its initial ACK do not change. Peers
that support binding and correlation but not `live_grants` still connect with
an initial grant. A new host disconnects an older client on a reduction; a new
client connected to an older host cannot claim live enforcement.

When negotiated, the host sends control messages in `MD_PKT_SESSION_STATE`:

```json
{"type":"session_grants","v":1,"session_id":"<exact session id>","revision":1,"granted":["video"]}
{"type":"session_end","v":1,"session_id":"<exact session id>","reason":"revoked"}
```

Each grant update is the complete new nonzero capability mask in canonical
order, not a delta. Revisions start at 1 and may skip values; the maximum is
9,007,199,254,740,991. A current update cannot add a capability. The client
ignores valid older updates and identical repeats, and closes on conflicting
same-revision state, a malformed update, a wrong session ID or an update
without opt-in. The host enforces policy independently of update delivery.
When policy removes remembered authority from a bound session, the host
tries to send `session_end` before closing. Receiving it stops automatic retry;
without that notice the client may see ordinary transport loss. The notice is
not sent to legacy peers. See [live access policy](access.md#how-policy-changes-affect-a-session).

## Transport limits and recovery

- Application writes close after **2 seconds plus four measured RTTs** without
  write progress, capped at 6 seconds total. For TLS, progress is bytes accepted
  by the socket, not just handed to TLS. The host sheds queued video and requests
  a keyframe 500 ms before this deadline if video is queued; it cannot withdraw an
  in-flight packet. This is not a limit on a whole media frame's duration. Grant updates and the
  revocation notice use a fixed two-second write deadline. Bind and ACK writes
  are bounded too; the client's bind must also fit its remaining stage budget.
- The host uses one writer per bound connection, outside the capture/control
  lock. Control goes first between complete packets. There are at most 32
  queued control packets and 3 video frames, with a 16 MiB byte limit for each
  queue. If control cannot be queued, the stream closes; video overflow drops
  the queued video and waits for a fresh keyframe. For host send backlog, Linux
  uses a 128 KiB `TCP_NOTSENT_LOWAT` where available (fallback: 256 KiB of kernel
  send-buffer accounting). Darwin also sets `TCP_NOTSENT_LOWAT` on TCP and
  retains the 128 KiB `SO_SNDBUF` cap; other platforms request a cap of 256 KiB.
  On an embedded FIPS socketpair, only the local send-buffer cap applies; it
  does not bound the embedded TCP queue. These settings do not make control
  overtake bytes already handed to TCP.
- `video_chunks_v1` is an optional boolean in the session request. The host
  echoes it in the acceptance and bind ACK only for a viewer that offered it
  and received video. Without both sides opting in, video uses the original
  unfragmented packet. No protocol-version or binding-proof change is needed.
  In chunk mode, each `0x26` payload carries little-endian frame length and
  byte offset (32 bits each), then up to 8184 bytes of video. A zero length
  and offset with no video aborts an in-progress frame. Control and audio may
  interleave. The receiver permits one contiguous assembly of at most 16 MiB,
  with a whole-frame deadline, and exposes only completed frames. The frame
  uses the final chunk's sequence, with any audio clock stamp immediately
  preceding that chunk. The writer budgets and paces fragments using the
  encoder target bitrate and measured RTT; the socket budget is local and
  cannot constrain downstream queues.
- The host pings every second. Both updated endpoints close after **6 seconds
  without a complete inbound frame** on a bound stream, or sooner on terminal
  I/O failure. A complete, valid negotiated video chunk counts as a frame for
  this timer. An incomplete chunk does not renew it. Recognized unchunked
  payloads on authenticated TLS streams can renew on progress, but have an
  absolute per-frame deadline; feature payloads do not replace keepalives.
  Each peer enforces its own timeout.
- An eligible remembered request from the same account can be held as one
  successor to a bound remembered session. It cannot evict the live session.
  Once the host has detected loss and torn down the old session, it checks
  the successor's policy and expiry again before promoting it. A second
  successor, or one that expires while held, may get `busy` subject to reply
  limits. Allow Once gives no automatic successor.
- The client starts its answer deadline just before publication:
  `min(2 × --timeout, 180 s)`, covering signing, relay work and the answer wait.
  The request lifetime is the same budget rounded up to whole seconds. A
  matching acceptance suffices without the request's relay `OK`; publish
  outcomes are still checked, and failure on all usable routes can end the
  attempt early. A delayed `OK` never extends the deadline.
- The client checks local daemon health before signaling when using a daemon
  route, not reachability of the host account key. From receipt of acceptance,
  a separate 10-second deadline covers route convergence, dial, TLS and bind
  ACK. Each dial has at most one second and bind at most five, subject to time
  remaining and the host's 30-second token expiry.
- After a bound connection is lost, the client retries with fresh signaling
  and a new proof. The first delay is randomized from 250 to 500 ms, then the
  upper bound doubles to 10 seconds, choosing between half and all of the
  bound. A successful bind resets it. Observed inbox recovery can shorten one
  delay per outage. An initial `busy` gets one automatic retry; it does not
  grant access. Older clients may ignore `busy` and time out. A new client can
  keep retrying during reconnect if an older host sends the ambiguous
  `request_refused` reason; on the initial attempt it is a refusal, not `busy`.
  Cancelling an abandoned attempt targets only its request ID.

## Local Manager launch protocol

The GTK and macOS Managers use a private inherited channel to start and track
`metadesk-client`. Its **version 3** is independent of the v1 network session
protocol above. The channel carries bounded JSON configuration with `"v":3`,
followed by typed status and control messages, not signer credentials. Linux
uses two status/control bytes (version, message); macOS still packs the
version in the high three bits and message in the low five bits of one byte.

After the first successful handoff, a lost stream puts the managed client in
`MD_LAUNCH_RETRYING` (18) once per recovery period. Both Managers keep
**Disconnect** available. A new `MD_LAUNCH_CONNECTED` is sent only after a
fresh successful bind and ACK, and records another connected outcome. Failed
individual retries do not become failed launches. Disconnect stops retries.

After a successful handoff, the terminal messages are:

| Message | Manager text |
|---|---|
| `MD_LAUNCH_ENDED` (14) | Video session ended |
| `MD_LAUNCH_REVOKED` (19) | The host removed access |
| `MD_LAUNCH_REFUSED` (20) | The host declined the connection |
| `MD_LAUNCH_FIPS_UNAVAILABLE` (21) | The FIPS route is unavailable |

A child exit with no terminal reason after handoff is shown as a generic
session end. The access-removal reason depends on receipt of the network
revocation notice; an ordinary transport loss is not proof of revocation.
Before handoff, failures retain their launch-stage diagnostics.

Install the Manager and video client together. A v3 Manager receiving a v2
child status displays “The Manager and video client versions do not match.
Install them together.” This is a local reader result, not a wire message.
A v3 child rejects v2 configuration before using it. Neither side negotiates
a downgrade.

## Correlation test evidence

Coverage: `session correlation retaining private relay` runs three host/client
bridge negotiations on one retaining private relay. It uses the real
`host_on_dm`/acceptance path and the client's acceptance rule, plus live decoy
acceptances for another request and an uncorrelated one. It also runs a
two-relay case: the request is history on relay 1, and the identical wrap
arrives live on relay 2 and is answered once. The opt-in Linux
`access session e2e` runs a second real host/client process pair on the same
relay.

Protocol review (`nostr-protocol-smells`, A–J, diff-scoped):

- Liveness is the ordered EOSE boundary, not a timer or `since`.
- The host's 10-second history wait is a readiness bound. It closes no
  subscription.
- The client's wait is the request's own deadline, woken by DM events.
- Publish success still requires relay `OK`; a matching acceptance can
  complete client negotiation before that acknowledgement arrives.
- Filters are unchanged.
- The tests wait on callbacks, with deadlock bounds only.

The one finding (history-first dedup suppressing a later live copy) is fixed
above.

Standalone MCP stdio/HTTP mode takes a separate startup branch, with its own
local/HTTP authentication and backend-readiness capability checks; it cannot be
reached through a TCP session packet. This change does not turn an MCP HTTP
credential into a Nostr session or change standalone MCP authorization policy.
TCP action dispatch is gated before calling the shared agent action handler.

## Diff-scoped Nostr protocol review

Reviewed the changed host/client signaling calls, session/stream helpers and
private tests against `nostr-protocol-smells` A–J. No new relay polling,
timeout-based subscription closure, ignored relay frames, broad filters,
queue wrappers, capability assumptions or sleep-based relay tests were added.
Acceptance publication still checks the existing Nostr API's success result;
relay OK/EOSE/CLOSED/AUTH handling stays in the unchanged Nostr layer. Token
expiry and TCP admission deadlines are authorization/transport limits, not
substitutes for relay events. Successful binding is one-use and replay-safe.
Request correlation is the md-6ns section above. Its own protocol review is
recorded there.

`host_binding` uses private ephemeral IPv6 loopback sockets, the real host
candidate/capture/dispatch functions, and instrumented desktop boundaries. It
never creates a capture session, input backend or accessibility bus connection.
