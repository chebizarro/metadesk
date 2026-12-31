# Host reply-route baseline (md-1ujr.23)

`meson test -C build -j1 'host disjoint NIP-17 inbox reply' -v` exercises a private ingress and separate inbox with no replication. Configured publication must proceed before the metadata EOSE; a later configured reply receives a negative OK. The fixture checks correlated delivery to the disjoint inbox, rejects AUTH responses and any REQ on a publishing socket, and checks that the stranger's canary is never dialed. The viewer's own inbox subscription is expected. The corrected assertion passed against `build/test_host_inbox` (36 host checks, five TCP accepts at the inbox). That count includes the viewer and any probes; it is not a count of successful WebSocket publishes.

Production still creates and frees a dedicated transport per extra publish in `src/core/nostr.c:publish_one_thread`. No initial ACL/winner prefetch, NIP-11 observation cache, or socket reuse was implemented. A reuse implementation must validate the current allowlist and relay winner before reuse, retain URL/address admission, and fence in-flight ownership and shutdown without promoting peer inboxes to a subscription/AUTH pool. Encoder initialization was not moved; no capture-worker ownership/failure handoff was evaluated in a running session.

The 720p-motion A/B from the audit bead is direct TCP and does not measure disjoint-inbox latency. Embedded rendezvous overlap and daemon peer readiness were not measured. The W4 build does not have embedded FIPS enabled; qualify with the embedded rendezvous and mixed embedded/daemon fixtures in a feature-enabled two-peer environment before drawing startup conclusions.

Nostr protocol review (fixture diff): only outbound frame assertions and accept-count reporting changed. No new polling, timed close, subscription, publish, retry, filter or production relay behavior; the negative OK, EOSE ordering and surprise AUTH checks are retained.

## Cold vs cached reply-plan timing

Run `MD_PERF_INBOX_TIMING=1 meson test -C build -j1 -v 'host disjoint NIP-17 inbox reply'`. Six fresh fixture processes each sent one cold reply and one with the existing route plan cached. The monotonic clock was read in the private relay fixture when each relay received the same wrap ID: this compares the route stage, not entry-to-first-present.

| Additional time to reach disjoint inbox relative to configured relay | Median [min–max] |
|---|---:|
| Cold lookup, probe and connect | 3.201 [2.655–4.609] ms |
| Cached plan, still probing and connecting | 0.815 [0.723–0.905] ms |

All six passed; starting one-minute load 12.65–12.75. Configured-route publication ran in parallel as before. On this loopback the additional route time is small even when cold, so no new prefetch worker or connection cache was added. This is not a first-frame A/B and does not establish a negligible gain for high-RTT WSS relays; the fixture has no real TLS/NIP-11 server or video presentation. A disjoint-inbox first-frame fixture with representative RTT and relay information service is needed to decide whether to pursue that scope.

Timing-only diff review: no new waits, polling, frame handling, subscriptions, publishers, or AUTH behavior. Timestamp collection is opt-in and observes existing EVENT delivery before fixture dispatch.
