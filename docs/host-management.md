# Host approval and local management (md-trex / W13)

## Policy and ownership

Default hosting remains **allowlist-only, fail closed**. A missing, empty,
unreadable, legacy/public, or unavailable policy never opens the host. Explicit
`--attended` additionally permits an operator to approve unlisted requests through
local IPC. Starting a management client, connecting a socket, or opening a GUI
never enables attended admission implicitly. Listed clients retain existing
private-policy auto-admission; `--attended` is not a new unattended safety latch.
Use `session kick` to end an active session without changing policy. To block
future remembered admission from that client, remove its access instead (see
[local denial and live policy](access.md#remove-access-on-this-host)). There is
no all-clients unattended switch.

### Admission limits

The replay ledger keys requests by authenticated sender and request ID; entries
survive cancellation and disconnection until request expiry plus the clock-skew
window. Remembered admission records only eligible requests: up to 4,096
client accounts with 32 unexpired IDs each. Full quotas drop new IDs without
evicting other clients' entries. For attended approval there is a separate
256-ID ledger, filled only when a request is queued. The inbox holds at most
16 requests, one per sender and no duplicate pending ID even across senders
(the management command selects by ID). The host does not queue new attended
requests while its session slot is occupied or a successor is held.
Expected-client pin mismatches and relay history do not reach the inbox. Multiple pending senders may coexist, but only one
request can be approved/remembering or occupy the slot at once.

An unattended stranger, a replay, or an overflow gets no signed reply.
An operator's explicit Deny can send a correlated `request_refused`. An eligible
request blocked by occupancy may get `busy`, a retryable result, with no more
than one reply per client every two seconds and eight per second across the
host. If the reply worker is occupied, the host can drop the reply instead of
blocking admission. A [held successor](stream-binding.md#transport-limits-and-recovery)
is not an eviction or an approval.

Transitions:

- Pending → approved once → reserved session → authenticated one-use bind.
- Pending → remembering → approved only after private publication succeeds.
- Remember publication failure → pending (no grant); explicit operator action
  is required to retry. The operator must reconcile relay policy first.
- Pending/remembering/approved → removed on authenticated `session_cancel`, deny,
  or strict `expires_at` expiry (no skew grace for a local approval).
- Cancel or kick of a reservation/session → revoked → main-loop close and reset.
- Every mutation advances a generation-scoped revision. Host restart changes the
  unpredictable generation. Stale decisions never substitute another request.

Approval requires an explicit nonzero **exact** selection within requested known
bits and local restrictions (`--no-input` removes INPUT). There is no implicit
input/agent grant or default selection in the CLI. Core stream gates remain:
video needs VIDEO, tree needs AGENT, actions need AGENT+INPUT, raw input needs
INPUT. The acceptance DM and bound TCP ACK carry the effective grant. Capture
failure still refuses before creating a usable stream proof. Only the host
thread mutates sessions/tokens; management and Nostr callbacks only change
admission authority and wake it. Approve-once never edits policy.

Remember uses `md_nostr_allowlist_add` with the selected canonical scope: the
saved host signer self-encrypts the NIP-44 private list, and success requires a
positive relay OK plus the unchanged-base check. Legacy/mixed policy requires
explicit `access migrate`, not implicit conversion. Signer/history/write failure
never becomes approval. If cancellation/expiry wins while publication is in
flight, that request cannot be admitted, **but an acknowledged remembered policy
can already be durable**. The response says `cancelled_or_expired_after_publish`;
reread `access list` before deciding whether to remove the grant. A lost OK or
conflicting replacement can likewise already have reached storage. One OK is
not a multi-relay quorum. No automatic retries are performed.

## Process owner

See [host lifecycle](host-lifecycle.md) for `--managed`, session boundaries,
status fields, supervisor registration and exit/restart policy. Managed Unix
startup can recover a checked, refused stale endpoint under a lifetime lock;
interactive startup retains the no-unlink behavior described below.

Saved signer verification happens before the host opens its management
endpoint. A failed restore therefore appears in host/supervisor logs, not
in a live host snapshot. Managed startup leaves retries to the existing
supervisor policy: exit 1 for transport or unconfirmed delivery, and exit 78
for a typed signer refusal or confirmed identity mismatch. Builds with the old
signer SDK treat their unclassified RPC failure as restartable. An existing
signaling bridge can survive a relay outage, but an unverified signer cannot
start a bridge or advertise the host.

Both Managers receive typed **client** launch outcomes via launch protocol 5;
update Manager and client together. Neither Manager receives a typed host
launch result from the platform supervisor. A same-user host startup status
handoff before management IPC opens is tracked in `md-et80`. See
[remote signer recovery](accounts.md#restore-a-remote-signer-after-a-restart).


On macOS, `host.permissions` is a read-only extension to the v1 wire protocol.
It is available in every macOS host build, including the default build without
`-Dmacos_manager`, so the companion and host can be built independently. Older
v1 hosts and non-macOS hosts reject the method as `invalid`; clients can fall
back to `management.snapshot` with unknown permission state. The new request
takes no parameters and returns the same snapshot as `management.snapshot`, plus `permissions` with
boolean `screen_recording` and `accessibility` fields. These are prompt-free
preflights of the responding host process only. No capture, AX tree query or
input test runs. They do not advance the revision, authorize a session, or
indicate capture/input readiness. Recheck explicitly; this is not a permission
subscription. See the [native companion](plans/management-macos.md).

## Startup and CLI

```sh
# Host: choose a short absolute socket path under a canonical, owner-only dir.
# /private/tmp is canonical on macOS; /tmp on Linux.
mkdir -m 700 /private/tmp/my-metadesk-host
metadesk-host --attended --management-socket /private/tmp/my-metadesk-host/control.sock \
  --relay "$RELAY"

metadesk-host requests --socket /private/tmp/my-metadesk-host/control.sock list
metadesk-host requests --socket /private/tmp/my-metadesk-host/control.sock \
  approve REQUEST_ID GENERATION REVISION video
metadesk-host requests --socket /private/tmp/my-metadesk-host/control.sock \
  approve REQUEST_ID GENERATION REVISION video,agent,input --remember
metadesk-host requests --socket /private/tmp/my-metadesk-host/control.sock \
  deny REQUEST_ID GENERATION REVISION
metadesk-host session --socket /private/tmp/my-metadesk-host/control.sock list
metadesk-host session --socket /private/tmp/my-metadesk-host/control.sock \
  kick SESSION_ID GENERATION REVISION
```

Read generation/revision/IDs from the JSON list output. Mutations require those
**exact** values; conflict is an instruction to reconcile, never to blindly retry.
Endpoint options precede the verb. Instead of `--socket PATH`, use `--host-key
LOWERCASE_64_HEX` to select the default endpoint; no account or signer override is
needed to manage a running host. Syntax errors exit 2, operational/conflict errors
exit 1, success exits 0. List output is JSON, including the coherent requests and
session snapshot, not a plaintext token or a promise against later mutations.

The host attempts a management listener even in allowlist-only mode, so
sessions can be listed/kicked. If the default runtime endpoint is unsafe or
unavailable, allowlist-only hosting warns and continues without management;
`--managed`, `--attended` or explicit `--management-socket` instead makes this startup error
fatal. No attended inbox is exposed without a working authenticated endpoint.

### Endpoint and peer trust

- Linux: `$XDG_RUNTIME_DIR/metadesk/host-<host_hex>.sock`; the runtime directory
  must be canonical, user-owned and owner-only. Server verifies `SO_PEERCRED.uid`
  equals its effective UID on every accepted connection.
- macOS: same XDG path if explicitly configured; otherwise
  `/private/tmp/metadesk-<effective_uid>/host-<host_hex>.sock`. Darwin's long
  per-user temp directory plus a full host key exceeds `sockaddr_un.sun_path`,
  hence this short, owner-checked private directory. Server verifies `getpeereid`.
- An explicit path must be absolute and fit the platform's Unix socket bound;
  its canonical parent must be user-owned/owner-only, without symlink aliases.
  Socket mode is 0600. Client verifies directory/socket ownership, type and
  permissions **and** server kernel credentials before sending a command.
- Both attended and managed Unix hosts can reclaim a stale same-user mode-0600
  socket while holding the endpoint's private `.lock`. The host requires a
  refused connection and an unchanged inode; it never replaces a live listener,
  a non-socket, or an endpoint with the wrong owner or mode. The empty lock file
  remains across restarts so competing hosts use the same inode. SIGINT, SIGTERM
  and SIGHUP use the normal shutdown path, which removes only the bound socket.
- No TCP listener, remote management command, key import, signer operation,
  arbitrary event publishing, or generic RPC forwarding exists here. Same-user
  native processes are inside this trust boundary, not sandboxed from each other.
- Windows: `\\.\pipe\metadesk-host-<user_sid>-<host_hex>` is the default. With
  `--management-socket` or `--socket`, supply a local `\\.\pipe\NAME` (one
  component, ASCII letters, digits, hyphens, underscores or dots). UNC network
  pipe paths are not accepted. The server claims the first instance exclusively,
  exposes eight byte-mode instances with a user-only DACL, and rejects network
  clients in the kernel. Before dispatch it verifies the SID attached to the
  first request by impersonating only to query the token, then reverting. The
  CLI checks the server process token's user SID before writing. There is no
  permissive pipe or TCP fallback. The [native second-user test](testing/windows-build.md#management-pipe-second-local-user)
  verified that a different authenticated local user was denied at pipe open,
  before either SID check ran.

## Desktop accessibility

Linux enables AT-SPI when a bound connection has the **Agent** grant; a
video-only grant does not change the desktop. The host restores what it enabled
when the grant is lost (including **Kick**), the connection ends, or the host
stops. After an unclean exit it reconciles its marker in
`$XDG_STATE_HOME/metadesk/desktop-access.restore` (default:
`~/.local/state/metadesk`) on its next start. Use the same host state directory
and desktop configuration on restart. If accessibility was already on, the
host does not turn it off. If a screen reader takes over during the session,
the host leaves accessibility on.

For unattended MCP HTTP hosts, the same Linux policy applies to bearer
tokens, static Nostr allowlists, and live Nostr authorizations. HTTP POSTs
carry no end-of-session signal, so the lease outlives the last authorized
POST by an idle grace: 60 seconds by default, set with
`--accessibility-grace SECONDS` (0 to 3600). Each authorized POST restarts
the grace, so a burst of requests turns accessibility on once and restores
it once, rather than toggling it, and making applications re-register, per
request. An authorized SSE stream holds the lease while it is open. The
lease ends when no POST is in flight, no authorized stream is open, and the
grace has passed. The host's own listener loop times the grace; there is no
separate timer thread. Any change to the live Nostr grants ends the grace at
once, as do listener shutdown and host stop (including SIGTERM); a stream
or POST still authorized keeps its lease. With `--accessibility-grace 0`,
a POST holds the lease only during MCP dispatch. A live grant that is
temporarily unavailable keeps its SSE connection open without an
accessibility lease. Health checks and rejected requests do not acquire a
lease. There is no SSE idle expiry. Stdio MCP holds the lease for the life
of its connection. When the host also serves the viewer
(`--with-stream`), the viewer and MCP share one lease: it ends when both
have finished.

Changes made during a lease are respected when it ends. If a screen reader
has started, the host leaves accessibility on. If someone turns
accessibility off during a lease, later requests in that lease do not turn
it back on, and the host restores the previous setting when the lease ends.

Specify `--no-enable-accessibility` for detect-only operation, including
skipping crash recovery. The host does not set the screen-reader flag. The
Linux AT-SPI launcher can persist `IsEnabled` to GNOME's
`org.gnome.desktop.interface toolkit-accessibility` key; on Linux without
that schema the journal is scoped to the current session bus. Existing
applications may need to be restarted to show up. Enabling this setting does
not give a client the Agent or Input grant.

Check `metadesk-host session --socket "$SOCKET" list` →
`host.desktop_accessibility`, or read the host log. The status includes
`state`, `reason`, and `restart_may_be_needed`. On macOS the host checks
Accessibility permission without prompting; grant it in System Settings →
Privacy & Security → Accessibility (**Device Control and Data Access** on
macOS 27) if needed. The host launched from the app bundle is listed there as
**Metadesk**. Windows UI Automation has no equivalent enable switch; application
and privilege boundaries still apply.

## Private availability

**Private Availability** is a host-local setting, off by default, in GTK **Access** and macOS **This Computer**. When enabled, the host replies only to clients with a positive, currently loaded remembered grant and no local deny. Unlisted or locally blocked clients get no reply. The reply indicates availability to request a connection; it does not grant access or promise that a session can start.

The Hosts page checks up to 64 saved hosts when shown, after relay recovery, or on **Refresh Availability**. While visible, it automatically renews expired five-minute observations; no reply means **Availability unknown**, not offline. Leaving the page cancels checks. Automatic checks run only with an in-process signer known not to prompt. With NIP-46 or another possibly interactive signer, choose **Check availability** for a saved host. This checks only that host, once, and your signer may ask for approval. The Manager does not authenticate the manual reply subscription with the signer; if a relay requires AUTH for that subscription, it may leave availability unknown.

Queries and replies are sealed inside ephemeral kind-21059 wraps (live relay
messages, not stored session DMs). Kind 21059 is the standard ephemeral gift
wrap of [NIP-59](https://github.com/nostr-protocol/nips/blob/master/59.md)
(section 4), not a Metadesk kind; FIPS uses the same kind for its traversal
signals. The sealed payload's `type` identifies a presence message. A host
that uses the external FIPS daemon has one key for its account and its FIPS
node, so on a relay both use, its presence subscription also receives FIPS
traversal signals addressed to it. FIPS traversal wraps carry a NIP-40
`expiration` tag, but the presence path accepts only wraps whose single tag
is the recipient `p` tag, so it rejects them before decryption. A v1 query
carries a nonce and a ten-second authenticated validity window. A v1 reply
has `type`, `v`, `nonce`, and `available_to_request: true`, and is valid for
five minutes. An embedded FIPS
host also includes its own canonical lowercase `npub` as the optional
`fips_node` field. Unknown fields are rejected. This key is inside the
recipient-scoped sealed reply, after the same remembered-access and local-deny
checks as availability. The reply carries no grants, endpoint, occupancy or
schedule. Queries prefer the host's kind-10050 inbox with
configured relay fallback; the host replies on configured and client inbox
routes. This uses separate presence work, not a session slot. Relays can still see recipient keys, connection addresses, timing, and approximate size. This can reveal roughly how many saved hosts are checked and when the Manager is in use. Presence lookup and publication do not authenticate with an account key; a relay that requires publication AUTH may leave availability unknown. The host keeps the same kind-and-recipient filter, without a timestamp bound, on the initial presence REQ and on re-issue after reconnect or AUTH. Freshness is enforced on the authenticated rumor, not the randomized outer timestamp.

Before decryption the host cannot tell a genuine query from unrelated
single-tag wraps. The separate presence queue keeps at most 16 pending wraps
plus one in flight. When full it evicts the oldest pending wrap for a newer
one, so a finite burst cannot leave the queue closed to a fresh query. It
starts at most eight unwraps per second, at up to two signer decrypts per
unwrap. This does not guarantee availability during a sustained flood or
when the signer cannot finish before the query expires; availability can
remain unknown without affecting session authorization.

Both Managers show **Seen on LAN** only if a current private reply for a saved
host names exactly a node in the local FIPS discovery snapshot. A visible
Hosts page uses a browse-only mDNS node while it has a naming reply to match;
it sends discovery queries but does not advertise or connect. A signer that
may prompt still requires **Check availability** first. The association is
kept only in memory, expires with the reply, and is never exported or used
as authorization. Without ABI 6 LAN support, the page shows **LAN discovery
unavailable**.

For `host.set_discovery`, send `private_presence_enabled` (boolean), the current snapshot `generation`, and `host.private_presence_revision` as `discovery_revision`. If disabling cannot be saved, replies stop for this process, and `host.private_presence_off_unsaved` reports that the saved setting may still enable them after restart.

## Public announcement

Public announcement is off for every host account until its owner enables it.
Start the host with a saved host role and explicit `--relay` URLs. On the
GTK Manager’s **Access** page or the macOS Manager’s **This Computer** page,
connect to that local host and turn on **Public Announcement**. This setting
is local to the host account; it is not synced or exported with saved hosts.

Metadesk uses kind **37474** for the addressable announcement, with
`d=metadesk-host-presence`, content `{"v":1}`, and an `expiration` tag. A NIP to
register the kind is being drafted (`md-84ok.24`); the kind is not registered. The host publishes only to configured relays that advertise NIP-40 (event
expiration) in their NIP-11 relay information document. **Publicly announced** requires a relay’s positive publish
acknowledgment. While serving live requests, the host refreshes the announcement
every minute with a three-minute expiration. This reveals the host account and
approximate uptime, but no client identities or access policy. Turning it off
stops future sends; relays or other observers may retain earlier copies.

Use **Browse Public Announcements** on the Hosts page to query the configured
address-book relays. On a saved host, **Check Public Announcement** limits the
query to that account. These are read-only observations: a public announcement
neither grants access nor confirms a connection will succeed. No result means
availability is unknown.

The same-user `host.set_discovery` command accepts `public_announcement_enabled`
(boolean), the current snapshot `generation`, and `host.discovery_revision`
as `discovery_revision`. Discovery has its own revision so unrelated access
changes cannot invalidate a settings edit. Revision zero means the running
host does not provide announcement settings. If turning off fails to save,
publication stops for this process but the previous setting may still be on disk.
Retry turning it off before restarting the host.

## Version-1 wire protocol (for md-a9f2)

AF_UNIX stream or Windows byte-mode pipe, UTF-8 JSON terminated by one LF.
One command per connection. Ordinary commands receive one response, followed by
EOF on Unix. On Windows close the client handle after reading the reply line
rather than waiting for EOF (the server bounds this wait to five seconds and
does not flush on stop). Requests are bounded to 8192 bytes and clients bound
replies to 40 KiB to accommodate local deny records.

Requests with invalid, duplicate, or unknown fields, unsupported versions,
nonintegral/negative/unsafe revisions, invalid exact capability masks, or
unsupported methods fail. Response readers must accept unknown optional members,
including in `host`, without changing how they interpret existing fields.
`v` identifies the wire schema, not state freshness. At most eight peers run
concurrently; incomplete reads
and blocked writes have five-second failure deadlines. These deadlines never
mean successful relay history or successful publication.

### Read and subscribe

```json
{"v":1,"method":"management.snapshot"}
{"v":1,"method":"requests.list"}
{"v":1,"method":"session.list"}
{"v":1,"method":"management.subscribe"}
```

All return full coherent snapshots of the same shape:

```json
{"v":1,"ok":true,"generation":"<32 hex>","revision":4,"requests":[{"request_id":"<32 hex>","peer":"<64 hex>","requested":7,"granted":0,"expires_at":1795350000,"state":"pending"}],"session":null}
```

`state` is `pending`, `remembering`, or `approved`. Bits are VIDEO=1, AGENT=2,
INPUT=4. `session`, if reserved/active, contains the same request fields plus
`session_id` and `revoked`. An assigned session ID includes the pre-bind
reservation: listing does not itself prove TCP binding. `revoked=true` means
teardown was requested; it is not an assertion that OS cleanup already finished.
After teardown the session becomes null. No stream token is exposed.

Subscribe installs its observer before taking the first snapshot, then sends a
new full snapshot whenever the access `revision` or an independent state
revision (such as `host.discovery_revision`) changes, or a pending request
expires. It is server-output-only: client EOF, Unix half-close, or extra input
ends it. A private notification pipe on Unix or event on Windows wakes the
worker; it does not poll state or relays. Idle peer EOF releases the worker
without needing another mutation. Each state revision increases within a
generation when its own state changes, but can skip because intermediate states
are coalesced. Consecutive snapshots may have the same access `revision` when
only discovery changes. Every event is a **complete reconciliation snapshot**, not a
delta; consumers need not reconstruct skipped changes. A new connection starts
with a full snapshot, so no subscribe/snapshot race is required. If a separate
snapshot is desired, subscribe first. Host generation changes require discarding
old rows/decisions. See the private-policy operations below for per-client
local denial and re-allowing access.

### Mutate

```json
{"v":1,"method":"requests.decide","generation":"<32 hex>","revision":4,"request_id":"<32 hex>","decision":"approve","caps":1,"remember":false}
{"v":1,"method":"requests.decide","generation":"<32 hex>","revision":4,"request_id":"<32 hex>","decision":"deny"}
{"v":1,"method":"session.kick","generation":"<32 hex>","revision":9,"session_id":"<exact session id>"}
```

Approve requires both `caps` and `remember`; deny/kick reject those extra fields.
Every command returns the latest full snapshot with `ok`, and on failure `error`:
`invalid`, `unsupported_method`, `conflict`, `policy_unavailable`, `publish_failed`,
`cancelled_or_expired_after_publish`, `deny_delivery_failed`, or
`subscription_unavailable`. A decision linearizes under the access mutex before
network/signer work; its response snapshot can include subsequent independent
changes. A failed denial delivery does not restore approval authority.

Kick revokes authority synchronously and wakes the host; subsequent capture,
tree sends, packet dispatch and candidate binding reject that reservation. The
host thread closes the stream, burns the session/token, and then releases the
slot. Wait for the subscription's null session to observe completed teardown.
It does not remove a remembered grant, so a future fresh request can still be
authorized. It cannot undo already dispatched native input; there is no queued
input producer in this host loop.

Nostr cancellation is an authenticated live DM payload:
`{"type":"session_cancel","v":1,"request_id":"<32 lowercase hex>"}`. Only the
matching sender and exact request/reservation may cancel. Old or foreign IDs
never revoke a different session. The client uses this message for best-effort
cancellation of the exact abandoned attempt.

## Validation scope and protocol review

`host attended access state machine` tests queue bounds, strict deadline expiry,
exact capabilities, stale generations/revisions, barrier-synchronized approve/deny
races, failed/expired/cancelled remember, one session and kick. `management IPC
peer credentials` uses real kernel credentials on socketpair, checks matching
and deliberately mismatched expected UID (without changing process privileges),
invalid descriptors, private paths, active-path/symlink/unsafe-parent rejection,
idle subscription EOF reclamation and socket cleanup. It is not an actual
cross-UID login test or Windows SID qualification.

On Windows, `Windows management pipe` checks same-owner calls and subscriptions,
rejection of an anonymous open and an anonymous-SQOS writer, duplicate-process
startup, and overlapped I/O cancellation. Anonymous denial does not substitute
for a second authenticated local account. `Windows management pipe rejects SMB`
requires a same-DACL SMB positive control (and skips if SMB is unavailable).
`Windows host/client loopback recovery` also exercises the real CLI's management
kick and fresh authenticated reconnect without a desktop.

`attended real host client private relay` launches real binaries on this Mac
(and Linux), throwaway host/client roles, NIP-5F signers with real cryptography,
a private WebSocket relay and authenticated loopback TCP. It covers approve-once,
deny, exact video-only grant, stale decision, list/kick, absence of once-only
persistence, private-only remembered wire policy, fresh-host policy restoration
and auto-admission. It does **not** qualify screen capture, accessibility, native
input, FIPS encrypted routing, external signers, or hosted deployment. Every
step waits for a protocol/state/process transition; deadlines only fail/clean up.

Diff-scoped `nostr-protocol-smells` A-J review: no new relay polling or
elapsed-time relay completion, filters, REQ lifecycle, or reconnect logic; existing
EOSE/CLOSED/AUTH/NIP-11 handling is retained. New accept/deny sends check the
existing NIP-17 publisher's result; remember checks the existing private writer's
positive OK and unchanged-base result. Queue/request deadlines, IPC framing
bounds and process watchdogs are not relay completion heuristics. Replay IDs,
authenticated sender correlation and one-use binding remain authoritative.
The second-opinion review found no concrete defect in the supplied lifecycle and
protocol excerpts, but could not access the full diff artifact; it is explicitly
**not whole-patch approval**. The source-backed diff review and tests above are
the validation evidence, not that excerpt review alone.

### W13 local qualification results (2026-11-22)

| Gate | Result |
|---|---|
| macOS full configured suite (NIP-5F enabled) | 60 passed, 1 native AX live test skipped, 0 failures |
| macOS ASan + UBSan selected tests | 5/5 passed, including real host/client approval fixture |
| macOS TSan selected tests | 5/5 passed, including real host/client approval fixture; no suppressions |
| Linux ARM64 VM `192.168.64.3`, `~/md-w13`, build `-j2` | Full compile; 58 passed, 1 opt-in first-key desktop test skipped, 0 failures |
| Windows ARM64 VM `192.168.64.4`, `C:\Users\bizarro\md-w13`, build `-j2` | Full compile; session/state/binding tests 3/3 passed; management CLI exit 1 with unsupported diagnostic |

Sanitizer selection: host access state machine, management IPC, host binding,
retaining two-relay correlation, and attended real host/client private relay.
TSan initially exposed an inherited fixture's unlocked `session_requested` read;
it now uses the production request mutex, with no assertion weakening or timing
workaround. The initial IPC shutdown test exposed Darwin listener shutdown not
waking poll; the explicit stop pipe fixes that lifecycle defect. The older
negative fixture now asserts correlated refusal instead of waiting for a timeout.
Linux live-input opt-in was disabled; no GNOME desktop devices or Windows console
lock/disconnect were used. Windows reused read-only prebuilt dependency prefixes
from W10, without editing/building its checkout. VM directories and local scratch
builds/logs are removed after recording these results; the tests are reproducible
from this branch, not dependent on retained scratch artifacts.

Source discovery used five Jev find-lines calls (27 requests, 212188 input tokens,
approximately $0.008912). Partial client-lifecycle hits were widened to confirm
that kick closes the stream but the inherited client may reconnect; the fixture
now waits for actual connection loss and explicitly stops its test client.

### W12 TLS integration (master `8f10366`, including W12 `15aa94c`)

The master merge keeps both admission paths behind the pinned-TLS requirement.
An attended decision cannot authorize a legacy non-TLS client. Once approved,
the host publishes the **actual listener certificate SHA-256 pin** in the same
correlated, encrypted `session_accept` DM as the one-use token. W12's client
verifies TLS 1.3 and that exact pin before sending the token; missing/wrong pins
never fall back to plaintext. See [stream binding](stream-binding.md).

The initial admission loop keeps W13's rearming behavior, including cancellation
and stale decisions, with W12's `tls_required` refusal for legacy peers. The TLS
listener and its pin persist across rearming. Kick/cancel only revoke admission
from callback/IPC threads; the host thread gates stream use, closes it, joins
per-session work, destroys TLS, then resets the session and token. No management
protocol change or cross-thread SSL teardown was introduced.

`host_binding` now exercises a real human-approved capability subset with a real
TLS listener certificate, checks the emitted acceptance pin against that
listener, performs pinned TLS before binding, then checks both kick and live
`session_cancel` close the TLS peer and clear session/token/slot state. It also
checks a human-approved request without TLS support is refused before a token
or negotiating session exists. The real host/client approval fixture explicitly
requires the TLS 1.3 connection transition before stream activation and observes
connection loss after kick.

The direct-IP negative fixture retains its short 1500-ms watchdog, but no longer
confuses refusal **delivery latency** with fail-closed authorization. It requires
the host's correlated refusal, a terminal client failure, no TCP dial transition,
and unchanged proxy traffic. A refusal response or the client's watchdog may
win while retained signer history drains under TSan; neither is treated as a
successful stream or as proof of delivered denial. Delivered denial remains a
strict separate assertion in the real attended fixture and client refusal tests.
No timeout was increased, no retry added, and no sanitizer suppression used.

Diff-scoped Nostr A-J integration review found no introduced relay mismatch:
publication still checks positive OK, acceptance keeps request correlation,
replay fences and one-use binding, and TLS negotiation adds no relay polling,
filter broadening or elapsed-time history completion. The second-opinion merge
review was limited to supplied source excerpts and found no concrete defect;
it is not a whole-patch approval.

Merged-tree reruns: macOS full suite **60 passed, 1 native AX live skip**;
ASan+UBSan **9/9 passed**; TSan **9/9 passed**, without suppressions; Linux ARM64
`~/md-w13` compile at `-j2` and full suite **58 passed, 1 first-key desktop opt-in
skip**. Sanitizers covered stream pinning, session/client refusal, host binding
(including attended TLS kick/cancel), state machine, IPC, retained correlation,
NIP-5F direct-IP integration and real attended host/client flow. The Mac real
process fixture passed TLS approve-once/kick, strict delivered denial, private
remember and restart. No capture, input or FIPS routing qualification is implied.

Master advanced during validation only in Windows packaging and Beads metadata.
The final merge includes that newer tip; Git object IDs for `src/`, `tests/`,
`meson.build` and `meson_options.txt` were checked identical to the tested tree.
Inherited master Beads metadata is unchanged; no lane-authored Beads file edit
was included. Linux validation and local scratch directories were removed after
recording these results. Windows was not requalified by this merge-only run.

## Manager private-policy operations (W16 / md-a9f2)

Version 1 additionally supports:

```json
{"v":1,"method":"access.list"}
{"v":1,"method":"access.set","generation":"<32 hex>","revision":4,"policy_version":8,"peer":"<64 lowercase hex>","caps":1}
{"v":1,"method":"access.remove","generation":"<32 hex>","revision":4,"policy_version":8,"peer":"<64 lowercase hex>"}
{"v":1,"method":"access.revoke_local","generation":"<32 hex>","revision":4,"peer":"<64 lowercase hex>"}
```

`access.list` and policy mutations return the ordinary full snapshot plus
`policy_available`, `policy_version`, and `clients` (each has `peer`, canonical
`caps`, and `review_required`). Unloaded/failed history is **unavailable**, not
an empty policy. Legacy/mixed entries remain review-only; migrate with the CLI.
Oversized policy lists return `policy_too_large`, unavailable and no partial
clients; the 8192-byte framing bound is unchanged. Normal and subscription
snapshots also expose `supported`, the host's locally restricted capability mask.

Feature grants ride on `access.set`. An updated client adds an exact
`features` mask and echoes the host's complete `features_v1` vocabulary, for
example
`{"v":1,"method":"access.set",...,"caps":2,"features":8,"features_v1":["screenshot","audio-live","audio-record","files-read","files-write","shell"]}`.
Each client also reports `features` and `feature_locked`. Policy snapshots
expose `grantable_features`, the capability-policy `enabled` mask. A set may
keep features the principal already holds, but may add only grantable ones;
otherwise the host returns `feature_not_enabled`. A client without the
vocabulary, or a principal whose feature record is locked, gets
`feature_vocabulary_required`. The host then publishes nothing. The headless
`metadesk-host access show-features|grant-features|revoke-features|set-features`
commands use exactly this path (see [access policy](access.md#grant-features-without-a-manager)).

Set replaces the exact known mask (zero means `none`); remove deletes the
client from the relay list. Both use the host's private list writer, never GUI
relay publication. The host checks generation, access revision and policy
version; a stale edit is not automatically retried. Zero and remove apply and
save a per-client local deny before attempting relay publication.
`access.revoke_local` checks generation and access revision but needs no policy
version and edits no relay policy. Snapshots expose `locally_denied` rows with
`peer` and `removal_unconfirmed`, and a `local_deny_unreadable` flag. `removed_here_unconfirmed` means the local
deny is in force but publication was not confirmed. A nonzero set uses ordered
policy projection, then clears that client's local deny if one exists. If
saving that clearance fails, the client stays denied locally even though the
relay edit may have succeeded. Reconcile explicitly after an uncertain result.
See [access policy](access.md#how-policy-changes-affect-a-session) for effects
on bound sessions. A null session in the subscription is the cleanup receipt.

Policy listing is on connect, after decisions, and on explicit Refresh Private
Policy. External relay policy changes are not a new policy subscription here:
refresh explicitly before editing; the conditional writer rejects a stale view.
Requests/sessions themselves use the long-lived management subscription, without
polling or blind retries. No unattended latch, remote management, public-policy
migration, arbitrary signer method, or generic relay RPC is exposed.
