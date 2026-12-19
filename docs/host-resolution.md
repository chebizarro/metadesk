# Connecting by host identity

`metadesk-client` accepts an `npub`, `nprofile`, 64-hex public key, or
`name@domain` (optionally prefixed by `nostr:`). A raw IP or hostname is only
an explicit `--host` route, never the identity. Keep the host key separately
and supply it with `--pin` when reconnecting by name:

```sh
metadesk-client --npub alice@example.org --pin "$SAVED_HOST_NPUB" --relay "$BOOTSTRAP_RELAY"
```

A pin mismatch stops before signaling or dialing the host. The CLI does not
save or replace pins. NIP-05 uses a ten-second, size-bounded HTTPS lookup
with certificate and hostname verification, no environment proxy, and a
socket check on the actual IP before connecting. NIP-05 redirect responses
are rejected without contacting the redirect destination. The NIP-05 insecure
and timeout environment settings are not honored.

## Share or open a host address

A host can share its public `nprofile` (a Nostr public key with optional relay
hints) as a QR code, `nostr:nprofile…` text, or a **Copy Connection Link** URL:
`metadesk://connect/<nprofile>`. Open the link with an installed Manager or
paste it into the host address field. Links take one bounded `nprofile`
component, not credentials, a port, escaped characters, a query, a fragment,
or a nested URL. You can also enter a NIP-05 name (`name@domain`). Review the
full public key and fingerprint before saving or connecting. Confirm a changed
NIP-05 key separately; it is never silently substituted for the saved pin.
Share relay hints only if you select them in the preview. A link or QR code
contains no grant, stream token or direct network route. With older apps, use
the standard QR or address text.

See [host management](host-management.md#private-availability) for private
availability and optional public announcements. Neither is authorization.

## LAN discovery

With libfipsnode ABI 6 and a working LAN backend, GTK and macOS Managers
can show **Seen on LAN** when a saved host's current sealed private reply names
a node in the local discovery snapshot. Otherwise, unsupported builds show
**LAN discovery unavailable**; a missing match doesn't mean the host is offline.

After authenticated session acceptance, an embedded client can try on-link
endpoints for the exact node named by the host, within the normal route budget.
It still requires FIPS peer authentication, pinned TLS and the session bind.
A LAN advert alone identifies neither a host account nor an authorized peer.

The pinned nostrc library now implements mDNS on Windows. Metadesk's Windows
producer does not build `libfipsnode`, and Metadesk's LAN browser and exact-node
LAN dial are not enabled on Windows. The hosted Windows compile job does not
exercise the library's mDNS backend.

## Relay selection

Unmanaged CLI invocations may use the built-in default. `--managed` requires
one or more explicitly configured `--relay` values and a bound client role;
without a bootstrap relay it refuses before any lookup. The Linux manager
already stores bootstrap choices locally and offers a NIP-11 authentication
check on each saved relay. No authentication requirement advertised by NIP-11
is not a guarantee that a relay will not send a NIP-42 challenge.

The client looks for signed NIP-65 and kind-10050 lists on bootstrap relays
and valid address hints. It requests its own lists only on bootstrap relays.
It does not answer NIP-42 challenges on relays used only as peer hints. It subscribes for incoming DMs on its own inbox
list, and on the relays it sends its request to for compatibility with hosts
that answer only on configured relays. Those relays, which the host's
published lists may have chosen, therefore see the client's public key in the
subscription, though not the content of any message. It publishes outgoing DMs to the recipient's inbox list. If the
recipient has no usable inbox targets, it selects the recipient's NIP-65 read
targets, or address hints and bootstrap relays if no read targets are usable. Without a usable local inbox list it warns and receives on the explicit
bootstrap relays for compatibility. Client
preference reads use bootstrap and own NIP-65 read/write targets; writes
prefer own NIP-65 write targets. Discovery closes only its scoped REQs at history completion or its deadline;
connection failures settle their part of discovery. Planning and final DNS
validation each have a separate budget, so usable metadata survives a silent
relay. Application subscriptions remain live.
The host still receives requests on its configured relays, so the client must
send to at least one of them. The host starts sending an answer on those relays
without waiting for inbox discovery. It also looks up the client's signed
kind-10050 inbox list on configured discovery relays, not from URLs in the
request, and can send the same signed wrap to validated inbox relays. The host
keeps up to 64 reply plans for five minutes and uses at most eight concurrent
reply-only connections within its overall connection limit, without replacing
an ACL or host inbox connection. Peer-only reply routes do not receive host
AUTH signatures. One positive publish `OK` is not a quorum or a guarantee of
cross-relay replication.

Automatic relay URLs (including kind-10050, NIP-65 and address hints) must use
`wss://` and pass a public-address check at selection. Every dial, including
reconnect, resolves again and rejects the entire answer if any address is not
public. The relay connects directly to a checked numeric address without a
proxy or redirect and verifies TLS against the original hostname. An operator
can explicitly configure local and `ws://` relays; plaintext use is flagged.
Metadata can assign a role to an exact operator-approved URL without widening
that approval.

Persistent bridge relays use a 500 ms initial reconnect delay with 25% jitter
and a 15 s cap after jitter. WebSocket idle ping and hangup are 10 s and 25 s.
Client session retry and relay-imposed AUTH and rate-limit recovery are separate
from WebSocket reconnect backoff.
