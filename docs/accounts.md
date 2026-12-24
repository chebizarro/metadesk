# Signer accounts (P2.7)

An account is `(backend, pubkey, label)`. Public keys are lowercase, 64-character
hex. Backends are `direct`, `nip46`, `nip55l`, and `nip5f`. Host and client are
independent user-assigned roles; the same account can fill both.

## Headless CLI

```
metadesk-host account add nip55l PUBKEY "My signer"
metadesk-host account bind-role client nip55l PUBKEY
metadesk-host account bind-role host nip55l PUBKEY --fips-node NODE_PUBKEY
metadesk-host account list
metadesk-host account label nip55l PUBKEY "New label"
metadesk-host account check-fips-host NODE_PUBKEY
metadesk-host account unbind-role host
metadesk-host account remove nip55l PUBKEY
```

Adding metadata does not contact a signer. Binding requires the backend to be
available and verifies its live public key against the selected account.
`nip55l` and `nip5f` use the signer's default local endpoint. With `nip55l` the
signer app asks once to allow metadesk, for exactly the bound key. They never delete
signer-held keys. Real remote/local transports require the corresponding build
options; direct-key and custom-backend core tests do not.

Direct keys are explicit-integration/test only: `bind-role ... direct PUBKEY
--secret-stdin` reads a hex key piped from a trusted source. No native direct-key
vault is provided, so the key must be supplied again when activating a saved
selection. Never put secrets in argv, shell history, metadata labels, or files.

A remote signer (NIP-46: Amber, nsec.app, a bunker) is **paired**, which also
adds its account:

1. In the signer, create a connection link (`bunker://…`) and run
   `account pair "Remote signer"`. Paste the link when asked, or pipe it in; it
   holds a one-time secret, so it is not shown and never taken from the command
   line.
   If the signer scans codes instead, run
   `account pair --relay wss://your.relay "Remote signer"` and give it the
   `nostrconnect://` code that is printed. The signer has to reach that relay
   too; Metadesk has no built-in relays.
2. Approve Metadesk in the signer. It answers with the account's public key,
   which is printed as `nip46 PUBKEY LABEL`.
3. `account bind-role client nip46 PUBKEY` restores the pairing, checks the
   remote user's key, and persists the selection.

Pairing asks the signer for `get_public_key`, `nip44_encrypt`, `nip44_decrypt`
and signing kinds 13 and 22242. Anything else is asked for when it is needed.
It waits two minutes for an approval and five for a scan; Ctrl-C gives up.
Pairing an account again replaces its stored pairing and keeps its label and
roles. The Managers do the same under **Identity**. Signers that answer with a
web page to approve on (`auth_url`) are not supported yet.

The stored pairing holds a transport key made for this pairing, the signer's
address and its relays, never the user's private key. It goes
only to Secret Service on Linux, Keychain on macOS, or current-user DPAPI on
Windows. There is no plaintext
fallback. Headless operations do not prompt to unlock a locked OS store; unlock
it externally and retry. Duplicate Secret Service items fail closed; remove the
remote account and pair it again to recover. Removal deletes only
Metadesk's remote credentials, not the remote signer's signing key.

### Restore a remote signer after a restart

Restore uses the existing client authorization and verifies the signer's live
`get_public_key` reply against the pinned account. It does not replay
`connect` or save enrollment tokens: [NIP-46](https://github.com/nostr-protocol/nips/blob/master/46.md#initiating-a-connection)
treats the bunker link secret as single-use, and a client-initiated QR secret
proves the *initial* response, not a new grant. Do not reuse an old link to
recover an unattended host.

- If no signer relay could be reached, check the network and TLS trust. The
  diagnostic reports relay origins and the observed transport reason. These are
  signer relays, not signaling relays set with `--relay`.
- If a relay accepted the request but the signer did not answer, bring the
  signer online on the listed relays. An explicit relay rejection (including
  `auth-required`) or lack of a relay OK is reported separately; neither
  proves that the signer is offline.
- If the signer returned an error, check the reported reason in the signer.
  Restore its authorization for this client or pair again with a fresh
  link/QR. Restore never uses a signer refusal to start a fresh pairing.
- A different account key is a separate error. Restore never adopts the new
  key or falls back to another identity.

Typed results require the SDK with
`nostr_nip46_client_get_public_key_rpc_diagnostic`. Builds against the older
SDK still verify the pinned identity but report an unclassified identity
RPC failure after startup.

A restartable bunker must keep the same signer identity, relay configuration
and authorization for the Metadesk **client transport public key**, which is
not the host/user account key. With [nak bunker](https://github.com/fiatjaf/nak/blob/master/bunker.go),
use a protected persistent profile (where supported) or provision that client
public key with `--authorized-keys` (`-k`). Starting with a pairing secret alone
does not restore the previously learned client grants. If the grant was lost
and cannot be restored, pair again interactively after enabling persistence.
[Amber](https://github.com/greenart7c3/Amber) stores application permissions
and [nsec.app](https://github.com/nostrband/noauth) checks application approval;
manage the grant in the signer rather than sending a startup pairing prompt.
The nostrc bunker exposes authorization policy to its embedding application;
keeping the transport key does not itself guarantee retaining policy across
processes.

For headless host admission policy and a fresh host/client walkthrough, see
[Session access CLI](access.md). `access` always restores the saved host role.

## Core ownership and persistence

`MdAccounts` is a single-owner control-plane object. Its metadata pointers are
borrowed until mutation/destruction. `bind_role` retains a verified `MdSigner`;
the two roles share that signer for one account, not their cancellation tokens.
Acquire a ref-counted `MdAccountBinding` before handing work to another thread.
Use its cancellable operations, and check `is_current` before committing an
asynchronous side effect. Switching/removal/controller destruction revokes old
leases; in-flight non-abortable results are discarded without shutting down the
other role's signer. Release leases when work drains.

`management.json` stores only versioned account metadata and role pairs. Default
location: `$XDG_CONFIG_HOME/metadesk` (or `~/.config/metadesk`) on Linux;
`~/Library/Application Support/metadesk` on macOS;
`%LOCALAPPDATA%/metadesk/accounts` on Windows. On POSIX, a private, owned 0700 directory
and 0600 regular, single-link files are required; symlink path components are
refused. `account --config-dir ABSOLUTE_DIRECTORY ...` overrides the location.
An advisory lock prevents concurrent controller/CLI writers. Saves use a 0600
exclusive temporary file, fsync, rename, and directory fsync. The C API requires
an explicit `md_accounts_save` after edits; failed saves are reported, not rolled
back. OS credential deletion and metadata saving are not a cross-store atomic
transaction: if saving after removal fails, repair storage and rerun removal.
Windows persistence is explicitly unsupported (no insecure fallback).

## Live startup and precedence

Host startup restores the saved **host** role; client startup restores the saved
**client** role. Restoration checks the live signer against the saved account
before acquiring a role lease. The host lease owns allowlist reads/updates and
session acceptance; the client lease owns outbound session requests. A bridge
cannot use a client lease for host operations (or a host lease for requests).

Precedence, in order:

1. Any explicit signer option bypasses saved accounts and the OS credential
   store: `--bunker`, then `--dbus-signer`, then `--socket-signer` (default local
   endpoint when no path is supplied), with `--auto-signer` as the socket/auto
   branch's fallback. This preserves the existing ordering if flags are mixed.
   An explicitly requested backend that fails is fatal, not an ephemeral fallback.
2. Otherwise, restore the application's saved role. Missing credentials, locked
   stores, unavailable backends, direct keys without an explicit integration,
   malformed metadata and wrong-owner replies fail closed. There is no fallback
   to another account, an environment-detected signer or an ephemeral key.
3. With **no selected role**, client `--npub` uses an ephemeral signer and the
   direct-IP client needs no signer. Hosts cannot admit unauthenticated TCP;
   bind a host role and publish its access list before negotiating a session. Auto-detection (including its environment inputs) runs only with
   `--auto-signer`. `--npub` selects a peer, not a signer override; `--relay`
   changes signaling relays, not the account or saved bunker's private relays.
   MCP startup remains independent of video/signing accounts.

FIPS hosting (`--npub`) additionally decodes the **actual daemon's** `show_status`
`npub` and compares it to the checked host identity. A missing/malformed node
identity or a different key is fatal, including with explicit signer overrides.
The expected client key is not the local node key. Direct-IP hosting omits this
FIPS equality check. Saved-role hosting never downgrades to unauthenticated TCP
when signaling fails or no authorized request arrives.

Runtime controllers load a read-only metadata snapshot under the advisory lock,
then release that lock so host, client and CLI can coexist. CLI edits affect the
**next startup**, not an already-running process; there is no file polling.
In-process role switches/removal revoke the old generation synchronously: bridge
admission closes, bridge-local signer cancellation fires, cached allowlist reads
fail closed, and the owning application's negotiation/session loop is stopped.
The client drops its document/tree state on normal shutdown. Non-abortable signer
results are discarded; a signer shared by the other role stays usable. A new
identity requires a fresh bridge/session, never reuse of an old owner's cache.
Revocation watchers must be removed before their callback data is destroyed.

## Security limits

Signer/role verification alone is not proof of end-to-end desktop authorization.
The host additionally requires loaded allowlist membership and the one-use
[stream binding](stream-binding.md) proof. [Access administration](access.md)
uses staged, acknowledgement-gated list publication. Per-client capability
restrictions and dynamic active-stream revocation are not yet implemented.
The private restore fixture does not qualify relay AUTH, CLOSED/rejection/
reconnect handling or the full desktop session boundary.

**Signer restore protocol review:** Metadesk opens the existing persistent
kind-24133 response subscription and does not add polling, a timed
subscription close, or automatic pairing. The pinned nostrc implementation
filters by recipient and recent timestamp, checks the expected sender, and
correlates responses to the outstanding request. The RPC deadline bounds a
failure, rather than establishing catch-up readiness. The
[pinned client transport](https://github.com/chebizarro/nostrc/blob/7995024342139df84555304e4b27c585b51c56e8/nips/nip46/src/core/nip46_session.c)
now keeps positive OK, negative OK, no OK and transport failure separate.
It requires an established WebSocket to publish, and still accepts an
authenticated response when the relay did not return OK. It reports an explicit
AUTH-related NACK or an observed challenge when the relay is silent, but it
does not send a NIP-42 proof from this restore flow: which identity may be
disclosed and authorized on a private signer relay is a separate policy.
Subscription CLOSED is not attributed to the individual identity RPC; a relay
can accept the publish and close the response subscription, which can still
end as accepted-but-unanswered. The existing late-connect/backoff handling
uses slices of the response wait; no new polling, subscription timeouts or
NIP-11 probe were added.


## Tests

`meson test -C build accounts account_cli` runs the core/memory store and CLI
contracts. `account startup roles + private relay restore` runs owner-separated
bridge cancellation and process startup/override contracts in a temporary HOME.
With `-Dsigner_nip46=true` it also starts a private loopback WebSocket relay and
real nostrc bunker/client transports, restores saved pairing material from an
in-memory credential store, validates a signed event and refuses a wrong-owner
restore. It also checks that a refused relay connection, an acknowledged
request without a bunker, and refusal by a restarted bunker all fail closed.
Restoring the same saved pairing succeeds once the fixture reauthorizes the
same client. The fixture uses only deterministic throwaway keys, observes REQ/EOSE
and OK, and removes all files/connections; it never reads an OS keyring. macOS also runs `account_keychain` against a file
Keychain created in a unique private temporary directory with an isolated HOME.
Item queries target only that file. The test reads the search list after
creation and after cleanup and fails if it contains the fixture; it never
writes the search list. Linux registers
`account_secret_service` when `dbus-run-session` and `gnome-keyring-daemon` are
installed; otherwise Meson explicitly reports the unavailable fixture. It uses
a private HOME, XDG directories, runtime directory, D-Bus session, and daemon,
then removes all fixture files. It tests replacement across a default-collection
change and rejects duplicate items. No live user keyring is used by the tests.

### Windows storage

Windows writes the same metadata/role schema, locks writers using an exclusive
non-inheritable file handle, and replaces flushed metadata atomically. Runtime
snapshots release that lock after loading; saved direct-key selections still
require an explicit key at activation. Identity pins, independent role
cancellation, removal and credential-deletion failure semantics are unchanged.

NIP-46 credentials are encrypted by `CryptProtectData` for the **current user**
(not machine-wide), with the account public key as entropy, then atomically
stored under `%LOCALAPPDATA%/metadesk/credentials/<pubkey>.dpapi`. DPAPI supports
the complete 64 KiB credential schema; Credential Manager's 2560-byte blob limit
would truncate valid multi-relay payloads. No Credential Manager entries are
created. The OS profile must support DPAPI; failure is fatal, never a plaintext
fallback or UI prompt. Copying ciphertext to another user/machine is not a
portable backup. Removal deletes only that account's encrypted file.

Native security checks require the final directory and files to be owned by
the current user, with no effective allow ACEs for any other SID (including
SYSTEM/Administrators). Unknown ACE types, null DACLs, hardlinked files, and
reparse points at any path component are refused. Paths must be on a local fixed drive (not a network mapping or SUBST alias),
drive-absolute UTF-8, without alternate streams, dot components or device/UNC
namespaces. Ancestors deny write/delete sharing during use. The private final directory
allows child updates but denies delete sharing; its owner-only DACL excludes
untrusted reparse writers. Reads deny concurrent file writers. Existing permissive stores are **not** silently
repaired. Newly created directories/files receive protected owner-only DACLs.

Native tests: `meson test -C build accounts 'Windows native private storage + DPAPI'`
(the real user DPAPI backend uses isolated temporary directories, never a mock
or the user's saved store). The normal accounts test also runs role persistence,
identity rejection, credential removal and in-flight revocation on Windows.

The foreign-owner negative cell additionally runs
`test_win_security.exe --foreign-owner` under an administrative test token with
`SeRestorePrivilege`. It temporarily assigns a task-private file to SYSTEM,
asserts rejection, restores its original owner, deletes it, and restores token
privileges. Do not run it against a real account store.
