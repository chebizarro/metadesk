# Headless session access

`metadesk-host access` manages the saved **host role** account's private NIP-51
kind-30000 list, `d=metadesk-allowlist`. It does not use the client role, a signer
override, a new identity, or a local allowlist file.

```sh
metadesk-host access [--config-dir /absolute/private/directory] [--relay ws://relay ...] list
metadesk-host access [--config-dir /absolute/private/directory] [--relay ws://relay ...] add CLIENT_NPUB [CAPS]
metadesk-host access [--config-dir /absolute/private/directory] [--relay ws://relay ...] remove CLIENT_NPUB
metadesk-host access [--config-dir /absolute/private/directory] [--relay ws://relay ...] migrate [CLIENT_NPUB CAPS ...]
```

Options precede the subcommand. Repeat `--relay` for multiple relays; without it,
the same built-in default relay as host startup is used. Use the same relays for
administration and hosting. `add`/`remove` accept checksummed NIP-19 **npub** keys;
`list` prints lowercase **hex** public keys and effective caps, tab-separated, one
member per line. Legacy public or mixed lists add a third column,
`legacy-public-review-required`, and report `none` for every member.
`none` also includes invalid grant metadata; it never
reports an opaque relay hint as authorization.
Empty successful output means a loaded, empty list, not pending/failed history.
Invalid syntax exits 2; unavailable accounts/history/signers, failed publication,
and concurrent replacements exit 1. Success exits 0. Listing is a coherent copy
of the loaded membership, not a promise that a later relay update cannot change it.

The commands subscribe to history, awaiting real EOSE/CLOSED/connection failure;
they do not sleep, poll, or infer completeness from elapsed time. A relay that
never supplies a history boundary can leave a command waiting; interrupt it to
abort. Edits preserve other members and use the core's staged publish: success
requires an unchanged base before publication, a positive relay `OK`, and an event that still wins replaceable ordering when acknowledged. Omitting caps preserves existing membership/policy; explicit caps upserts by
public key, replacing all of that principal's membership/scope records. Identical
valid grants and absent removals are idempotent no-ops. On a failure, reread the relay list
before retrying: a relay may have stored an event even if its acknowledgement was
lost, or another administrator may have replaced it. As in the core, one positive
relay acknowledgement suffices; this is not multi-relay quorum/atomic storage.

## Capabilities and secure defaults

At session acceptance, the host atomically reads membership and scope from the
current loaded policy and grants **requested & entry_grant**, then applies local
restrictions such as `--no-input`. A zero result refuses the session before a
stream token is reserved. The grant flows through the acceptance DM, one-use
binding and authoritative TCP ACK into that stream. Video requires VIDEO; tree
requires AGENT; actions require AGENT + INPUT; raw input requires INPUT.

`access add NPUB [CAPS]` accepts `none` or any nonempty subset in canonical
`video,agent,input,monitor,clipboard` order, comma-separated without whitespace. For example:

```sh
metadesk-host access add "$CLIENT_NPUB" video
metadesk-host access add "$CLIENT_NPUB" video,agent,input
metadesk-host access add "$CLIENT_NPUB" none  # retain membership, revoke all grants
```

Omitted CAPS gives a **new** member an explicit video-only grant; it does not
change an existing member (including legacy/denied members). Explicit CAPS is
required to change an existing private grant. Public entries require the
explicit `migrate` command below; ordinary add/remove never converts them. No name implies other bits: `agent` permits
trees but not actions; `input` permits raw input but not actions.

### Private allowlist grant format v1 (md-bmiw / md-ikr)

The host-author-signed kind-30000 event exposes **only**
`["d", "metadesk-allowlist"]` in its public tags. `content` contains a NIP-44
v2 self-encrypted JSON array of NIP-51 private items, for example after decryption:

```json
[
  ["p", "<64 lowercase hex client pubkey>"],
  ["metadesk-caps", "<same pubkey>", "v1:video,agent,input"]
]
```

`metadesk-caps` is a Metadesk extension, not a standard NIP-51 scope. Each record
has **exactly three strings**. The third string is `v1:` followed by the same
canonical CAPS grammar as the CLI (`v1:none` means zero). Exactly one membership
and exactly one valid grant record are required per principal. Missing, duplicate,
unknown-version, unknown-token, empty, repeated-token, noncanonical-order or
wrong-arity scope records grant **zero**, as do duplicate memberships and orphan
grant records. Invalid records cannot combine with a valid duplicate to escalate
privileges. No numeric masks or implicit capability dependencies are accepted.

#### Optional feature grants

Feature rights are not base capabilities. The canonical feature vocabulary is
`screenshot`, `audio-live`, `audio-record`, `files-read`, `files-write`, `shell`.
**Shell: This grant runs arbitrary commands as you.** It is separate from
`launch`, `input`, `agent` and the file grants. Grant it only to principals
you trust with everything your desktop account can do. Cleanup is not
isolation. Both Managers show the warning next to the shell checkbox in the
approval and Edit Access sheets, and for an active or remembered shell grant.
To grant shell to a principal that doesn't have it, you must also check **I
understand that shell access runs commands as me**. The approve and save
buttons stay off until you do. This is the Manager's equivalent of the CLI's
`--i-understand-shell-runs-commands`. Keeping an existing shell grant while
you edit other rights doesn't ask again.

Feature rights are an optional separate private tag; the third field of a
`p` tag remains a relay hint, never a grant:

```json
[
  ["p", "<64 lowercase hex client pubkey>"],
  ["metadesk-caps", "<same pubkey>", "v1:video"],
  ["metadesk-features", "<same pubkey>", "v1:screenshot,shell"]
]
```

Feature records are honored only when the winning event has the exact public
writer marker `["metadesk-acl", "features-v1"]`. The feature tag has exactly
three strings and uses the canonical comma list in the order above. Duplicate,
malformed, or unrecognized feature records in a marked event lock
that principal's feature grant read-only at zero without changing base rights.
Old readers ignore well-formed `metadesk-features` tags and still check the
legacy base scope. Only updated readers isolate malformed records with fields
that would fail the old private-list decoder itself, such as non-string fields.
Old readers ignore the public marker. When an older host writes an unmarked
event, updated hosts keep base rights but suspend all feature grants. They
discard even malformed feature records and never carry them into a replacement.
This prevents an old host from reviving a stale feature grant by removing and
re-adding a member. Re-grant features explicitly from an updated host. Updated
hosts refuse edits by Managers that don't recognize and echo the host's
vocabulary.

A host offers feature grants only when configured with
`--capability-policy ABSOLUTE_PATH`. The policy is read once before startup
opens a transport. On POSIX it must be a regular, single-link, current-user-owned
file with mode `0600`; Windows uses the private-file ACL checks. For example:

```json
{"v":1,"enabled":["screenshot"],"stdio":[]}
```

The policy's `enabled` list is also the ceiling for new remembered feature
grants: Managers and `access grant-features` can add only enabled features
(host error `feature_not_enabled`). A grant that a later policy no longer
enables is kept until you remove it; it cannot be re-added while disabled.

Without a file, no features are offered. If `stdio` is omitted it inherits
`enabled`; an explicit empty list offers none to stdio. Audio uses the local
`audio_source`. On Windows, use a WASAPI render endpoint ID or `"default"`
(also used when omitted). The selected endpoint is pinned at startup; a change
to the selected default requires a host restart. Windows captures the entire
endpoint mix, which may include other sessions, never the microphone.
Live viewer audio (`audio-live`) is attended capture, so a host offers it only
with a qualified local indicator and Stop: stdio co-hosting (`--with-stream
--mcp`), or a running management endpoint under `--managed`, `--attended` or
`--capture-unattended`. Stream-only hosts and co-hosts follow the same rule; a
host without one does not offer `audio-live` and never opens the native source.
The offer is also withdrawn when the build has no system-audio backend, under
`--no-capture`, or when the selected sink or endpoint cannot be armed at
startup. A source lost later (sink removed, endpoint invalidated) is not
re-armed or followed to a replacement; restart the host locally. `audio-record`
is MCP-only and is never offered to viewers.
The viewer starts live playout 60 ms after the first block arrives and keeps
at most 80 ms buffered ahead of playout plus up to two blocks queued to SDL
(the 120 ms ceiling). The output device's clock paces playout: a slow device,
a late start or an early burst sheds the oldest audio, late blocks are
dropped, up to three missing blocks are concealed, and longer gaps rebuffer.
Video waits up to 60 ms for the audio clock. The viewer grants the host eight
blocks (160 ms) of credit, so a shorter stall delays audio without dropping it.
File roots are optional arrays of `{"id":"drop","path":"/absolute/path"}`
entries in `read_roots` and `write_roots`; `clipboard_drop` can name one write
root. The host checks each root's ownership at startup and logs
`host[files]: write root 'ID' disabled: REASON` (or `read root`) for one it
refuses:

- A write root must be a directory owned by you with no group or other
  access (`mkdir -m 700`, or `chmod 700`); on Windows, owned by you with no
  third-party access. A `0755` folder is refused.
- A read root may also be owned by root (Administrators on Windows), but
  nobody else may be able to change it: no group or other write bit on POSIX.
- On macOS neither kind may carry ACL entries (check with `ls -led`). The
  standard `~/Desktop`, `~/Documents` and `~/Downloads` folders have one, so
  use a subfolder you create.

REASON names the check that failed at startup and the value the host saw.
`list_roots` lists only usable roots. The host revalidates pinned roots during
transfer I/O, not by polling. On POSIX it opens each component of the configured
path without following symlinks and checks the final device and inode against
the original directory descriptor, which stays open for transfer I/O. It
rechecks ownership, mode and (on macOS) ACLs on that descriptor. Windows
revalidates the held handle chain, file identities and access controls. A
replacement directory is never adopted; restore the original directory and
permissions, then start another transfer. A root permanently disabled by
unsafe cleanup or unsupported publication still requires a restart.

After the host detects runtime loss, `access features` and the Manager name the
affected root IDs; if none in that direction is usable, the feature reports
failed and unarmed until a subsequent use revalidates a root. Startup refusal
details remain in the log. The startup reasons are:

| Reason | Meaning |
| --- | --- |
| `owner uid U is not the host user (uid H)` | Write root not owned by you. |
| `owner uid U is neither the host user (uid H) nor root` | Read root owned by someone else. |
| `mode 0755 allows group or other access; write roots need 0700` | Write root mode, as observed. |
| `mode 0775 lets group or other write; read roots must not` | Read root is group- or other-writable. |
| `it carries an ACL (N entries; see ls -led)` | macOS: remove the ACL (`chmod -N`) or use a new subfolder. |
| `path component 'NAME' is a symbolic link` | POSIX: no symlinks anywhere in the configured path. |
| `path component 'NAME' is not a directory` / `does not exist` / `cannot open path component 'NAME': ERROR` | The path does not resolve to a directory. |
| `path has an empty, '.' or '..' component` | Use a canonical absolute path. |
| `path is not absolute …` / `path is not an absolute drive path such as C:/Folder` | Use an absolute path (`C:/...` with `/` on Windows). |
| `the filesystem root / cannot be a file root` / `a drive root cannot be a file root` | Pick a folder. |
| `filesystem 'NAME' is not local APFS or HFS+` / `filesystem type 0xT is not ext2/3/4, XFS, Btrfs or tmpfs` / `filesystem 'NAME' is not NTFS` | Unsupported or network filesystem. |
| `drive X: is not a fixed local drive (drive type T)` / `drive X: is not a volume root (a SUBST or mapped alias)` | Windows: removable, network or SUBST drive. |
| `path component 'NAME' is a reparse point (symbolic link, junction or mount point)` / `is on another volume (a mount point)` | Windows: no reparse points or volume changes in the path. |
| `owner SID is not the host user SID` | Windows write root: owner is another account (for example Administrators). |
| `owner SID is not the host user SID, SYSTEM or Administrators` | Windows read root owner. |
| `DACL entry N grants SID access (mask 0xM); write roots may grant access only to the host user` | Windows write root: an allow entry (often inherited SYSTEM, Administrators or Users) names someone else. Protect the folder's DACL and keep only your own entry. |
| `DACL entry N lets SID modify it (mask 0xM)` | Windows read root: another principal may change it. |
| `it has a NULL DACL, which grants everyone full access` / `DACL entry N has unsupported ACE type T` | Windows: the DACL can't be accepted or interpreted. |
| `another process (a second host or desktop profile) holds its lock` | Write root already pinned by another host. |
| `another host process holds the per-user file recovery lock` | Another host owns write-root recovery; this one runs without write roots. |
| `it overlaps read root 'ID' (one contains the other)` | A write root may not be inside, or contain, a read root. |
| `cannot create a staging file in it: ERROR`, `exclusive rename (…) is unsupported: ERROR`, `leftover .metadesk-stage-* files could not be removed` | The startup write probe failed (for example a `0500` folder). |

`shell_executable` and `shell_cwd` optionally replace the shell's login
shell and starting directory with absolute paths (`C:/...` with `/` separators
on Windows). The host checks at startup that they name an existing executable
file and directory, and marks shell `failed` otherwise (see
[host-pty.md](host-pty.md)). The viewer opts in via repeatable `--feature TOKEN`, which requests only
the named feature and never replaces the base grant. These settings negotiate
rights; they do not by themselves supply a backend or start an operation.

Metadesk decodes public tags and decrypted private policy items with the same
raw-tag rules (md-jqnz). Unknown private items are retained, inert and encrypted,
when editing; unknown public event-level tags are never copied to a replacement. It does not use nostrc's
generic NIP-51 parser, because that parser's tag policy depends on the nostrc
version:

- Before nostrc 5d1283a7c it drops application tags.
- From 5d1283a7c it keeps every tag, and rejects the whole list if any tag has
  more than three fields.

Metadesk's rules are fixed:

- **Address.** The first `d` tag is the address, as in NIP-01. If the first `d`
  is not `metadesk-allowlist`, the event is ignored, even when a later `d` tag
  matches.
- **Membership.** A `p` tag counts whatever its length. The third field is an
  opaque relay hint. Later fields, such as a NIP-02 petname, are ignored.
- **Grants.** A `metadesk-caps` record that does not have exactly three fields
  is an invalid grant for its principal, so that principal gets zero. The record
  is kept rather than dropped, so a valid duplicate cannot override it.
- **Other public tags.** No other tag affects access, and edits do not republish
  them. Unknown private arrays of strings are preserved inside content only.
  Edits publish only the public `d` tag and the feature-writer marker, with
  membership and grants encrypted in content. This keeps event-level tags
  from a stale event, such as NIP-40 `expiration` or NIP-70 `-`, out of
  the replacement. Older metadesk builds carried forward `e`, `t`, `word`, `a`
  and `r` tags.

A malformed or unknown tag never rejects or opens the list as a whole. At most,
it denies the one principal it names.

Encryption and decryption go through the saved host role's `MdSigner`, using
the host public key as the peer: local keys use nostrc's NIP-44 API and external
signers use their NIP-44 operations (including NIP-46 `nip44_encrypt` and
`nip44_decrypt`). No private key export, signer override, NIP-04 fallback, or
plaintext fallback is used. Signature/author/address checks precede decryption.
Ciphertext and plaintext are bounded to 128 KiB; signer/crypto/JSON failures on
a newer valid envelope deny all access and edits, rather than retaining older
authority or treating unreadable content as an empty list. A later valid newer
policy can recover it. Events more than five minutes ahead of the local clock
are ignored; local edits cannot advance beyond that bound.

NIP-44 does not hide the author, address, timestamps or approximate list size,
and does not offer forward secrecy if the host key is later compromised.

### Legacy public permissions — review required

**Every public membership or capability record requires review**, including
valid public v1 grants from previous releases. List output labels these records
`legacy-public-review-required`; sessions and MCP grant them zero capabilities.
A mixed public/private list is review-only **as a whole**, not a silent union.
Third-field legacy capability strings remain opaque relay hints, never policy.
Ordinary `add`/`remove` fail on review-required lists to avoid silently migrating
other principals.

First list and review every member, then confirm the **complete** membership with
explicit canonical scopes (use `none` for members that should stay denied):

```sh
metadesk-host access --relay "$RELAY" list
metadesk-host access --relay "$RELAY" migrate "$CLIENT_NPUB" video "$OTHER_NPUB" none
metadesk-host access --relay "$RELAY" list
```

Each distinct source member must appear exactly once. Partial confirmations,
new principals, duplicate confirmations, missing scopes and unknown scopes
fail. Duplicate source membership/scope records are normalized only by this
explicit review; orphan grants and non-policy public metadata are discarded. Unknown private
items are preserved, without granting authority. The CLI
prints the confirmed keys/scopes and disclosure warning to stderr. An empty
source can be explicitly migrated with `access migrate` (encrypted `[]`).
Unreadable private content cannot be migrated, because its membership cannot
be reviewed.

Migration stages and encrypts a replacement with **no public client tags**.
The migration does not change enforced policy until positive relay `OK` and
only commits if its event wins replaceable ordering. `OK false`, signer failure, stop or conflict
reports failure without committing the candidate locally. NIP-42 AUTH and
CLOSED handling remain in the existing relay session path. One positive OK
suffices, not a relay quorum. A lost OK or concurrent edit may still have
reached a relay; reread before retrying.

**Historical public copies cannot be erased.** Relays, backups and observers
may retain every earlier public list. An encrypted replacement only protects
future list contents; it cannot undo earlier membership/capability disclosure.
No deletion event or erasure promise is made. Older Metadesk builds cannot
read the private grants and fail closed; upgrade every consumer, including MCP.

Private edits retain other members and their parsed grant metadata; removing a
principal drops all its membership and scope records. Wrong-arity grants remain
invalid so unrelated edits cannot normalize them into authorization. Newest
replaceable ordering, fail-closed readiness and positive-OK staged publication
apply to private grants exactly as before.

### How policy changes affect a session

The host applies each winning allowlist replacement in order as part of the
policy update, including acknowledged local edits. It does not wait for a
Manager refresh or keepalive. A removal, zero grant, or newer unreadable or
review-only list invalidates the affected remembered grant, even if a later
list adds the client back. A nonzero reduction before bind commits aborts the
negotiation rather than acknowledging a grant different from the acceptance.
After bind, a reduction narrows the same stream if both peers opted in to
`live_grants`; otherwise the host disconnects the client. An increase never
widens a bound grant. A relay outage alone blocks new remembered admissions
while policy is unavailable, but leaves bound sessions at their last enforced
grant. Remote changes cannot take effect until the host receives them.

Once a reduction or revocation is applied, no new packet or backend operation
starts with the lost permissions. Work already authorized may finish; bytes
already sent and native actions already dispatched cannot be taken back. An
opted-in client that receives `session_end` with `reason: "revoked"` stops
automatic retry. Delivery is best-effort; older clients receive only a
transport disconnect. See [stream binding](stream-binding.md#live-grants-and-revocation).
**Allow Once** grants are independent of remembered policy; cancellation,
ending the session locally, loss of the host role, or shutdown can still end them.

### Remove access on this host

Use the local Manager to remove a remembered client or set its grant to
`none`. The host first blocks that client locally and attempts to save the
block before publishing any relay edit. This affects only that client. If the
save fails, the block still applies in the running process but may not survive
restart. If publication fails, the saved block remains and remote removal is
unconfirmed. The management API can also block a client when the relay list is
unavailable, without making a remote edit.

A newer usable list that no longer includes the client can confirm removal;
the host clears the block only after saving that change. A remote re-add alone
does not clear a still-present block. To restore access explicitly, choose
**Allow Again** and select a nonzero grant: the host updates the private list
before clearing the local block. The settings record is per host account and
holds up to 256 blocks. A missing record blocks nobody; an unreadable record
blocks all remembered sessions from starting until repaired. It does not
prevent attended Allow Once. Older builds ignore this record, so confirm
remote removal before rolling back.

The headless `metadesk-host access remove` command edits the relay list only;
it does not install an offline block. See [local management](host-management.md#manager-private-policy-operations-w16--md-a9f2).

The same list can also authorize NIP-98 MCP HTTP agents: run the host with
`--mcp-http --mcp-allow-host-list`, and an `agent` grant admits that npub live,
without a restart. MCP restores the same host signer to decrypt private items;
legacy/mixed/unreadable lists fail closed through the same grant API. As in sessions, MCP action tools also need `input`: an
`agent`-only MCP principal gets the read tools, and its action calls are
refused with an error naming `input`. Unlike sessions, a grant change applies to the
next MCP request. See [MCP HTTP authentication](mcp-auth.md#per-principal-tool-capabilities-md-5km).

Unknown, failed and loaded-empty lists deny admission. **No open/dev mode was
added.** A loopback-only, loudly warned opt-in can be revisited on request; it is
not a fallback or an option in these commands. TCP still requires the one-use
acceptance-DM proof described in [stream binding](stream-binding.md).

## Fresh host/client walkthrough

Prerequisites: upgraded host/client binaries, an available signer on each side,
a shared reachable relay, and working FIPS routing to the host's identity.
Metadesk does not generate signer identities or run a relay/FIPS daemon.
Those prerequisites are separate from this
walkthrough. No external Nostr tool is needed to edit/publish access policy.
See [accounts](accounts.md) for supported backends and private credential input.

Starting with no Metadesk account metadata, the validated NIP-46 route below
pairs each side with its own remote signer. `account pair` prints the public key
the signer answered for: use it as `HOST_HEX` or `CLIENT_HEX`.
Unlock the OS credential store first. On the **host**:

```sh
metadesk-host account pair "Desktop host"     # paste the signer's bunker:// link
metadesk-host account bind-role host nip46 "$HOST_HEX" --fips-node "$HOST_HEX"
metadesk-host account list
metadesk-host access --relay "$RELAY" list
metadesk-host access --relay "$RELAY" add "$CLIENT_NPUB" video
metadesk-host access --relay "$RELAY" list
```

On the **client**, in its own account directory/home:

```sh
metadesk-host account pair "Desktop client"
metadesk-host account bind-role client nip46 "$CLIENT_HEX"
metadesk-host account list
```

For an available local signer, use `nip55l` or `nip5f` with
`account add` instead of `account pair`, and in `bind-role`; backend-specific readiness is a
prerequisite. `HOST_HEX` must match the host FIPS daemon's node identity. The CLI verifies the
live signer owner when binding and again when restoring it.
Never put credentials or private keys in argv or metadata.
Neither `access` nor startup has a plaintext credential fallback.

Start the host, then connect from the client:

```sh
# Host: waits for an allowlisted Nostr request, then publishes acceptance.
metadesk-host --npub "$CLIENT_NPUB" --relay "$RELAY" --port 7400
# Client: Nostr negotiation, FIPS TCP, then token-bearing session_bind and ACK.
metadesk-client --npub "$HOST_NPUB" --relay "$RELAY" --port 7400
```

Use `--no-capture --no-input` on a test host and `--no-display` on a headless
client to validate authorization/binding without a desktop. Do not replace the
client's `--npub` with a direct IP: the inherited direct-IP client path does not
negotiate the required session proof. A fresh host negotiation is needed for every new stream; the host rearms its
existing subscription after disconnect. Direct unauthenticated TCP remains disabled.

## Private validation

`access_cli arguments` checks syntax/missing host role in every build.
`access_cli private relay` (requires `-Dsigner_nip5f=true`) exercises the installed
CLI dispatch, real signer IPC/cryptography and real WebSocket transport with
throwaway accounts. It explicitly gates EOSE and OK, rejects publication, sends
CLOSED, checks host/client separation and wrong-owner refusal, and verifies
membership preservation, empty history and idempotent operations. No sleeps or
public services, OS keyring or desktop are used.

On Linux, the opt-in full-process check additionally uses real NIP-46 bunker
transports and a private unlocked Secret Service in a temporary HOME/D-Bus
session. It performs all account/import/binding/access operations with Metadesk
commands, starts the real host and client, and waits for authenticated stream
binding to complete. It needs signer_nip46, client support, `sudo -n`, `unshare`,
iproute2, `dbus-run-session`, `gnome-keyring-daemon` and `stdbuf`:

```sh
MD_ACCESS_SESSION_E2E=1 meson test -C build 'access session e2e' --print-errorlogs
```

The entire fixture runs in a disposable network namespace, assigning the host's
derived ULA only to that namespace's loopback interface. FIPS health/readiness
is a fixture control endpoint: this is **real Nostr + host/client TCP session
proof**, not qualification of a FIPS daemon, encrypted transport, video,
accessibility or input. Nothing in the VM's main routing namespace is changed.
Without opt-in this gate reports an explicit skip. Children, the private
keyring/bus, namespaces, sockets and account directories are removed on exit.
The root supervisor terminates the fixture process group before removing files;
a private PID namespace and `--kill-child` contain descendants on timeout.

`capability grants private relay` exercises signed v1, legacy, revoked, removed,
orphan, duplicate and malformed policy over real private WebSocket history. Its
view-only path negotiates/binds real loopback streams and calls the production
host dispatch: input/actions close the stream before instrumented desktop calls;
trees are suppressed. `nostr ACL and AUTH private relays` additionally checks
live grant edits and rejected revocation with positive/negative OK barriers.
The production-acceptance fixture revokes on the same live bridge and refuses
its next negotiation before token reservation. For each denied snapshot it also
edits an unrelated principal, then re-REQs the published event to prove malformed
and duplicate grant metadata cannot become authority through serialization.
`access_cli private relay` checks explicit scope upsert, omitted-scope preservation,
`none`, listing and rejected edits. These are desktop-free boundary tests, not
live input or accessibility qualification.

## Diff-scoped Nostr protocol review

Reviewed the CLI, additive snapshot, dispatch/build hooks and private fixtures
against `nostr-protocol-smells` A–J. No new protocol mismatch was found: history
uses EOSE/CLOSED/connection boundaries and a condition variable, not polling or
elapsed-time success. Edits reuse staged positive-OK publication and version
checks; the CLI never fabricates relay frames. Filters remain host-author,
kind-30000, exact `#d` and `limit:1`; membership edits are idempotent. Tests gate
EOSE and OK explicitly and exercise rejection/CLOSED and owner mismatch.
AUTH/NIP-11 and reconnection remain in the unchanged core, not reimplemented by
the CLI. The md-ikr diff-scoped A–J review likewise found no introduced protocol
mismatch: scope edits reuse the same acknowledged write/version fences; strict
scope parsing adds no wire loops, filters, timers or alternate publish path.
Review recommendations added a platform guard and stateful revocation/republish
coverage. Existing single-startup negotiation is not dynamic P3.8 revocation. Fixture process deadlines are failure/cleanup bounds, not relay-history
completion. Review's fixture timeout-cleanup recommendation was applied.

### Private-list validation (W8)

`nostr ACL and AUTH private relays` exercises self-encrypted decoding, legacy and
mixed review-only policy, complete migration, rejection, reflected pre-OK events,
MAC tamper, foreign-key ciphertext and stale replay denial. The CLI fixture
checks migration's source preservation and private-only wire output. Capability,
MCP proxy and direct-IP fixtures now seed private policies, not public grants.

`private allowlist real host/client loopback` launches the real binaries with
throwaway NIP-5F signers and accounts, uses `access add`, verifies private-only
relay policy, negotiates NIP-17 and completes authenticated loopback TCP binding.
It uses no desktop capture/input, user credentials, public relay, FIPS daemon or
routing changes. It is a local authorization/binding gate, not FIPS or desktop
qualification. Run directly with:

```sh
python3 tests/access_private_session.py BUILD/metadesk-host BUILD/metadesk-client BUILD/access_signer_fixture
```

## Attended approval and session management

Explicit `--attended` adds bounded local approve-once / approve-and-remember /
deny decisions without opening the default policy. `metadesk-host requests` and
`metadesk-host session` use same-user, credential-verified management IPC; they
never export stream tokens. Remember reuses the private acknowledged writer
described above. See [host management](host-management.md) for startup, CLI,
request expiry/cancellation, kick completion, protocol version 1 for md-a9f2,
platform support, and validation boundaries. Windows uses an authenticated
local named pipe; there is no insecure fallback.

## Session parity grants: monitors and clipboard

The complete canonical vocabulary is now `video,agent,input,monitor,clipboard`
(in that order; any subset, or `none`). Old grants still mean exactly their old
capabilities. Default new grants remain **video only**, never clipboard/monitor.
The same exact vocabulary is used by private NIP-44 `metadesk-caps` entries,
`access add`, migration and attended `requests approve [--remember]`. Approval
cannot add capabilities outside the client's request or the host's supported
mask. W16 Access consumers should render the capability strings from IPC rather
than assuming three bits. No public grant tags or new authorization bypass exist.

Examples (replace an existing grant only after review):

```sh
metadesk-host access add "$CLIENT_NPUB" video,input,monitor
metadesk-host access add "$CLIENT_NPUB" video,clipboard
metadesk-client --host ADDRESS --npub "$HOST_NPUB" --monitor-control
metadesk-client --host ADDRESS --npub "$HOST_NPUB" --clipboard both
```

Clipboard is opt-in at the client (`--clipboard send|receive|both`, default off)
and requires an explicit host grant. The host can further restrict local
clipboard directions with `--clipboard off|send|receive|both`. Send/receive are
local to the endpoint; signaling confirms their intersection from the **client's**
perspective. A grant without negotiated directions grants no clipboard access.
Neither endpoint opens/reads the clipboard before the bound stream grants it.
Receive-only endpoints do not read clipboard contents. A granted file-copy
receiver checks the native revision to avoid replacing a newer local copy.
Kicking/disconnecting the session destroys clipboard state and stops sync.

Only valid UTF-8 plain text, including empty text, is sent: at most **64 KiB**,
no NUL, over the TLS-pinned bound stream, not in relay events/DM contents.
Oversized packets are rejected before payload allocation. Incoming writes require
both the clipboard grant and the receive direction. Native revision checks run at
the existing stream/UI cadence; only a changed text value is sent, and echoed or
replayed content is idempotent. Logs contain byte counts, never clipboard text.
This permission exposes whatever text the local user copies during the session;
do not grant it to a peer that should not receive passwords or other copied data.

macOS uses NSPasteboard; Windows uses CF_UNICODETEXT with strict UTF-8 conversion
and bounded native allocation. A busy/unavailable Windows clipboard reports an
error rather than claiming delivery. Linux Wayland/X11 clipboard is **not
implemented in this build**: client opt-in fails explicitly and the host removes
clipboard from supported/granted capabilities. It does not fall back to
running `wl-paste`, to XWayland or to a portal consent prompt. Linux screen capture still works;
monitor changes require a new local portal selection, not a remote consent bypass.

On macOS and Windows, copying files also requires the corresponding files grant.
For host → viewer this is `files-read`: a clipboard offer is limited to the
specific open files copied by the desktop user, but it does **not** require those
files to be inside an export root. A principal with input, clipboard receive,
and `files-read` can therefore copy any eligible file the desktop user can read.
For viewer → host, `files-write` stages files in the configured `clipboard_drop`
or first write root, without replacing existing files. A failed batch never
changes the host clipboard; if publication fails partway through, already
published files remain in the drop root.

Offers are eager, limited to 64 files and 64 MiB. Use Send/Receive for larger
transfers. Downloaded clipboard references point at a private viewer spool;
copying something newer, cancelling, or disconnecting removes old spool files.
Linux file clipboard is unavailable until a Linux clipboard backend is added.

Quality uses `--max-size WxH --bitrate BPS --fps FPS`, clamped by host policy.
F1 exposes session quality and granted monitor switching. `--save-quality` stores
per-host preferences in a self-encrypted NIP-78 document; it stores no grants.
See [W15 design and verification](reviews/w15-session-features.md) for boundaries.

### Viewer file transfer

Drag-and-drop is never the only way to move a file. A viewer granted
`files-write` can upload, and one granted `files-read` can download, in
every build (native, Flatpak, Wayland, X11, macOS, Windows and headless):

- **Send file…** in the F1 controls' Files panel, or Ctrl+Shift+O (Cmd+Shift+O
  on macOS) while the controls are shown, opens the native chooser: the
  FileChooser portal on Linux, `NSOpenPanel` on macOS, `IFileOpenDialog` on
  Windows. The chooser never blocks the session. The chosen file (or a
  dropped one) fills the relative path with its name; enter the write root
  ID and press **Send**. Uploads are limited to 64 MiB.
- **Receive file…**, or Ctrl+Shift+S while the controls are shown, takes the
  read root ID and relative path, opens the Save As chooser and asks the host
  for the file only after a destination is chosen.
- The shortcuts work only while the controls are visible, so they never take
  Ctrl+Shift+O or Ctrl+Shift+S away from the remote desktop otherwise.
- Typed paths are always available below the chooser buttons, for desktops
  without a chooser (for example a bare X11 window manager without
  xdg-desktop-portal) or wherever a native chooser fails. **Local file** plus
  **Send** uploads that file into the write root (an empty relative path keeps
  the local name). **Save to** plus **Receive** downloads into that local
  path. Only a leading `~` is expanded to your home directory; there is no
  other shell expansion, and the result must be an absolute path. The same
  checks apply as for the chooser: a regular file of at most 64 MiB, and an
  existing destination refused before any byte is requested. Once a chooser
  reports that it is unavailable, the typed fields move to the top of the
  Files panel with a hint. In the Flatpak, typed paths reach only the
  sandbox's own files, such as `~/.var/app/org.metadesk.Client`, and the hint
  says so.

metadesk never overwrites a local or host file. If the chosen destination
exists, including after you answer Replace in the chooser, the viewer
refuses it before requesting any byte. It explains that metadesk never
overwrites files and suggests a free name such as `report (1).pdf`. A name
that appears during the transfer is still refused at the atomic publish.
Uploading onto an existing host name is refused by the host the same way.

For scripts and headless use, the client runs one transfer and exits:

```bash
metadesk-client --npub "$HOST_NPUB" --send-file ./report.pdf --to drop/inbox/report.pdf
metadesk-client --npub "$HOST_NPUB" --receive-file export/results/junit.xml --save-as ./junit.xml
```

`--to ROOT_ID` alone keeps the local file name. Both options request the
matching files feature, imply `--no-display`, run the same verified transfer
(length and SHA-256 receipt, staged no-replace save) and do not reconnect.
An unreadable upload or an existing `--save-as` file is refused before
connecting.

| Exit | Meaning |
| --- | --- |
| 0 | Sent and verified, or verified and saved |
| 1 | Usage error, or the session could not be established |
| 3 | The destination name exists; nothing was replaced |
| 4 | The host did not grant the files feature, removed it, or refused the request (for example, the root is not writable) |
| 5 | Verification failed (length or SHA-256 receipt mismatch); a download is not saved |
| 6 | The local file is unreadable, not a regular file, over 64 MiB, or could not be saved |
| 7 | Cancelled, stopped by the host owner, timed out, or disconnected before finishing |
| 8 | The upload was published but the host could not confirm durability |

Agents use the MCP file tools instead; see the
[agent file workflow](AGENT_API.md#agent-file-workflow).

### Local feature activity and Stop

The Managers show host feature status and active operations. On a headless
host or on Windows, use the same owner-only management endpoint:

```sh
metadesk-host access features
metadesk-host access stop screenshot
metadesk-host access stop files-read OPERATION_ID
```

Use `access --socket PATH` (including a named-pipe path on Windows) for a
custom endpoint, or `access --host-key HEX` to choose an identity explicitly.
A standalone MCP host uses the saved host role’s endpoint, or the reserved
host key of 64 zeroes when there is no saved role, unless started with
`--management-socket`. These commands do not contact a signer or relay.
Closing stdio also stops a stdio host, even when no management endpoint
is available.

The management snapshot and subscription publish `feature_status` with
`feature`, `state`, `armed`, and `operations`. The operation ID is an opaque
decimal string scoped to the enclosing snapshot's `generation`. Each operation
lists its ID, `owner_class`, transport and host-relative direction, plus the
owner's identity so you can tell principals apart before pressing Stop:
`owner_pubkey` (lowercase hex) for a viewer or HTTP/NIP-98 caller, or
`owner_connection` (an opaque decimal stdio connection instance) for stdio.
The Managers show the owner as its key fingerprint with the npub as a tooltip,
and `access features` adds `owner_fingerprint` and `owner_npub` to its output.
The owner-only endpoint is trusted local state; operations never include
handles, paths, terminal contents or other payload, and the host's stderr
logs stay free of peer identities. A
`feature.stop` command with a specific operation ID must include that
generation; without an ID it stops the entire named feature. Stopping armed
capture disarms the feature for this host run, including its other capture
operations. Restart locally to rearm. This does not stop legacy desktop video
from a shared capture source or recall bytes already delivered.

### Grant features without a Manager

On a headless host, on Windows, or on any host without a Manager, give feature
rights to an existing allowlisted principal over the same owner-only management
endpoint. The CLI sends the Manager's `access.list` and `access.set` commands,
so the host applies the same checks:

```sh
metadesk-host access show-features npub1...
metadesk-host access grant-features npub1... files-read
metadesk-host access revoke-features npub1... files-read
metadesk-host access set-features npub1... screenshot,files-read
metadesk-host access set-features npub1... none
metadesk-host access grant-features npub1... shell --i-understand-shell-runs-commands
```

The principal is an npub or the lowercase hex key that `access list` prints.
Features can be separate words or a comma list, in any order. The commands
print one tab-separated row: the hex key, the base caps,
`features_v1:<granted or none>` and `enabled:<policy-enabled features>`.
Endpoint selection matches `access features`: `--socket PATH` or `--host-key HEX`.

- **Running host:** the host must be running with its relay history loaded.
  The host signs the replacement allowlist, publishes it, and reports success
  only after a relay accepts it with a positive `OK`. `OK false`, `CLOSED`,
  `AUTH` or a signer failure leaves the grant unchanged (`publish_failed`).
- **Live effect:** live viewer sessions and MCP contexts see the change at once.
  Revoking a feature ends that principal's current operations that use it,
  such as open file handles. New operations are then refused.
- **Policy ceiling:** a new feature must be enabled by the host capability
  policy. Otherwise the host refuses it and names the enabled set.
- **Shell:** granting `shell` requires `--i-understand-shell-runs-commands`.
  This grant runs arbitrary commands as you. The Managers ask for the same
  confirmation with a checkbox.
- **Existing principals only:** add a principal first with `access add`. A
  change that would leave no caps and no features is refused; use
  `access remove` for that.
- **Locked records:** a principal whose feature record uses an unknown
  vocabulary from a newer writer, or that needs legacy review, cannot be
  edited here. The host refuses the same edit from any client
  (`feature_vocabulary_required`).
- **Older hosts:** the CLI refuses to edit through a host that does not report
  the feature vocabulary and the `grantable_features` ceiling.
- **Concurrent edits:** an edit that races another policy change fails with
  `conflict`. Reread with `show-features` and retry.

