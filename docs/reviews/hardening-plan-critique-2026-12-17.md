# Critique: Metadesk connection hardening plan

Date: 2026-12-17. Subject: `docs/plans/hardening-2026-12-17.md` (the plan). Baseline: the generated plan response in `prompt-exports/oracle-plan-2026-12-17-152943-plan-metadesk-harden-1e78.md`, line 145 onward (the export). Code checked at metadesk `cdb19d1`.

## Context and scope

This critique covers only: export content the plan drops or weakens; under-specified seams, contradictions and wrong references; details the code disproves or a simpler design replaces; problems neither document covers; and questions that would change the design or the order of work. It does not reopen the owner's decisions in §2.1. It does not rewrite the plan.

I ran focused spot-checks on the seams named below. I did not explore the code broadly, run builds or run tests. Severity: **Blocking** means it must be settled before the affected phase starts. **Should-fix** means fix it in the plan before implementation. **Note** is minor.

Summary: 3 Blocking, 10 Should-fix, 6 Note, 5 questions.

## Findings

### 1. Export content missing or weakened in the plan

**F1. Should-fix: wrong bead scope in P2.4's done criteria.** The export reuses `md-0ilz` and `md-b5nm` "for their existing refusal/teardown and stale-history assertions, not as umbrella tasks". The plan's P2.4 instead makes "`md-0ilz` and `md-b5nm` resolved" part of what done means for liveness and successor work. The beads show this is wrong:
- `md-b5nm`'s recorded cause is a stale e2e assertion: the host uses `live_only_dms`, so history never reaches `host_handle_dm`. It has nothing to do with liveness or successors, and it can be fixed now on its own.
- `md-0ilz` is a teardown race between refusal and the connected flag at `tests/test_client_session.c:195`. It belongs with stream close ordering (P1.2), not with successor work.

Correction: remove both beads from P2.4's done criteria. Link `md-0ilz` to P1.2's `md_stream_close` semantics. Make `md-b5nm` its own row with no dependencies.

**F2. Should-fix: `md-yqcl.17` is mapped to the wrong phase.** The export says to check the scope of `md-yqcl.17` before assigning it. The plan puts it under P3.2 (host startup). Item (4) of the bead is "a daemon-mode client waits the full `--timeout` for the host account's node before asking an embedded host". That is the plan's own P3.1 rule ("do not wait for the account-key route", §4D client attempt). Items (1)–(3) are cross-mode qualification work, not host startup. Correction: map item 4 to P3.1. Keep the rest as a separate qualification bead.

**F3. Should-fix: the execution index doesn't separate existing work from new work.** The deliverable required this split, and the export named the new scopes: both red tests, ordered desktop revocation, grant deltas, the durable latch, presence wire formats, privacy controls and LAN account mapping. §10 only says "File the missing issues". Correction: add a Bead column to §10. Each row should show an existing ID or "new". That makes the `bd create` list exact.

**F4. Note: two red-test instructions were dropped.** The export said to "keep experimental red tests off the release branch until their corresponding fixes land". It also said to prove "that the legitimate request reaches the host after the hostile sequence". P0.2's done criterion is only "legitimate client is refused on baseline". A legitimate wrap dropped by the 32-entry bridge queue also passes that check, so the test could pass for the wrong reason. Correction: P0.2 should require evidence that the legitimate request reached `host_handle_dm` and that the replay cache rejected it. Also say how the red tests land before their fixes (for example `should_fail` in Meson, or a branch kept off master).

**F5. Note: pin adoption is merged into upstream rows.** The export kept "network recovery, pin adoption and release repinning independently reviewable", with upstream tests and version changes landing before the metadesk pin update. P3.3 and P5.3 put "pin advanced" inside one done criterion. Splitting the pin bump into its own row keeps a pin rollback (§9) separate from the feature work.

### 2. Under-specified seams, contradictions and wrong references

**F6. Blocking: the durable latch already exists, and with the opposite default.** §3.3 says "No host-local settings writer was found". §4C adds a new record in which a missing value means `true`, and §6 says `managed_store.c` "needs no schema or exchange change". The code disagrees:
- `src/core/managed_store.c:910-924` already implements `local-unattended`. `md_managed_store_set_unattended()` sets the in-memory `latch_disabled` **before** writing. This is exactly the plan's "storage failure leaves this process disabled" behaviour.
- The write goes through the store's O_EXCL temp-file writer (`managed_store.c:~239`), which has `_WIN32` paths.
- A missing value reads as **false** (`json_is_true(NULL)`).
- The store rejects a host-role binding (`tests/test_managed_store.c:460`). The API is client-role only and nothing in the host calls it.
- The November plan (`docs/plans/management-ux-2026-11-14.md:445`) declares `unattended_enabled: boolean = false`.

So the plan would ship two latches with opposite defaults, and one of them would be dead code. Required decision:
1. Move or extract the existing writer and the latch semantics into the host-role settings record, and delete or retarget the client-role API in the same change.
2. State the missing-value default explicitly. "Missing = true" keeps existing installs working, because no host ever read the old flag. It contradicts the November plan, so record the override in §2.2.

This also blocks the §6 statement about `managed_store.c`.

**F7. Blocking: no process owns discovery in the Managers.** E1 says presence "transport stays `MdNostr`" on "the existing signer". E2 has Managers browse relays. E3 runs "a per-process embedded browser". But neither Manager has a Nostr bridge or a FIPS node today: there are no `md_nostr_new` or `fips_node_*` calls in `src/manager` or `src/macos_manager`. They start client children through `managed_launch`. Before P5 the plan has to decide:
- **Which process sends presence queries.** Options: an in-Manager bridge bound to the client account, or a short-lived client child in a presence mode over the launch protocol. This decides whether P4.3's launch protocol 3 must also carry presence, and whether the macOS Manager links libfipsnode.
- **Signer cost.** Each Check availability signs a seal and NIP-44-encrypts with the client account's key. A NIP-46 or remote signer may prompt on every check. Say whether that is acceptable or whether the check is skipped when signing needs interaction.
- **Lifetime and cancellation.** Cover the bridge or browser on window close and on account switch. The "discard late callbacks by generation" rule needs an owner that can actually be cancelled.

**F8. Should-fix: the Managers have no way to change host-local settings.** §4F stores `private_presence_enabled`, `public_announcement_enabled` and `lan_discovery_enabled` in host-role settings and says both Managers show the controls. But the running host process owns those values. The plan names `access.enable_unattended` and `access.revoke_local` but has nothing for the discovery flags. It also has no snapshot field telling a Manager that the latch is disabled or that removal was "not confirmed on relays". Neither Manager's UI has a re-enable flow (§4F lists none). The November plan names `host.set_unattended` (`management-ux-2026-11-14.md:716`), but the plan uses a different name without saying so. Correction:
- Specify the management methods and snapshot fields with their generation and revision fences.
- Specify the Manager UI for the latch state and for re-enabling.
- Order P2.3 relative to P6.2. Both edit the management dispatch: P2.3 adds methods, and P6.2 moves dispatch out of the Unix-only block. Extract first, or accept a rebase.

**F9. Blocking: the rate limit on busy replies defeats fast recovery.** Three rules combine badly:
- The DM callback returns "retryable busy" until the host has declared the old session dead (§4A).
- Busy replies are capped at one per principal per 2 s and eight per second (§4B).
- The client retries after 250–500 ms, then doubles, with an answer budget of `min(2 × --timeout, 180 s)` (§4D).

In the common asymmetric case, the client sees an RST or reaches its own 6 s first while the host is still inside its 6 s window. The client's attempts at about 0.4 s, 1.1 s and 2.6 s fall inside one 2 s busy window. At least one gets **no reply**, and that attempt waits the full answer budget, up to 180 s.

Each attempt also uses one of the principal's eight ledger IDs. An ID lives until `expires_at + 30 s`, which can be 210 s (`src/core/session.h:136-137`). Two devices on the account plus a retry burst can therefore exhaust the quota, and the plan then drops that principal silently for minutes.

Simpler design: hold the single fresh same-peer request as the pending successor candidate. The plan already reserves exactly one successor. When the host declares the old session dead, promote the request. If the request expires first, send one `busy`. The client keeps one request outstanding per attempt and cancels exactly that one. Also:
- Cap the lifetime of reconnect requests near the answer budget.
- Derive the per-principal quota (8) from the worst-case retry schedule within one ID lifetime, and state that calculation in §4B.

**F10. Should-fix: requiring both `OK` and acceptance is stricter than needed and fails valid recoveries.** §4D says "Negotiation completes only with a correlated positive publish `OK` **and** a matching acceptance". An authenticated acceptance correlated to the fresh `request_id` already proves the host received the request. Requiring the `OK` as well throws away a valid acceptance in two cases: the publishing relay drops before sending `OK`, or the acceptance arrives over another route first. Both are typical of the faults this plan targets. Correction:
- A matching acceptance completes negotiation.
- `OK false`, `CLOSED` or AUTH failure on **every** route ends the attempt early.
- `OK` is still checked and reported, which satisfies AGENTS.md's "check every publish".

**F11. Should-fix: private presence routing and the host's subscription are unspecified.** The export routed presence over "NIP-11-capable ephemeral-relay routes". The plan correctly removes the NIP-11 requirement (§3.4) but puts nothing in its place. It needs to specify:
- Which relays carry queries (the host's kind-10050 inbox or configured relays) and which carry replies (the client's inbox via the `md-nsze` path).
- That the host keeps a **live** `REQ` for kind 21059 `#p=<host>`. Ephemeral events reach only open subscriptions. Cover the subscription's lifetime across reconnects and NIP-42 AUTH, since inbox relays commonly require AUTH to read gift wraps.
- That the filter must not use `since` on the wrap. NIP-59 randomises the wrap's `created_at` into the past, so freshness has to come from the rumor's authenticated window.

Add P3.5 as a dependency of P5.1 so routing is not built twice.

**F12. Note: the P0.2 test location conflicts.** P0.2 lists `tests/test_session_history.py` "or a new fixture". §7 says to extend the `direct_ip_session.py` fixture, and §6 doesn't list `test_session_history.py`. Pick one.

**F13. Note: `launch.c` has no path.** §6 and P4.3 cite `launch.c`. The file is `src/manager/launch.c`; there is no `src/core/launch.c`. Other anchors I checked are correct:
- `MD_LAUNCH_RETRYING` = 18 matches the 17-value enum (`src/core/managed_launch.h:46-50`).
- The 50 ms slice is at `src/core/stream.c:299`.
- The unconditional revoke is at `management_ipc.c:251`.
- 5000 ms × 3 is at `session.h:44-47`.

**F14. Note: the `busy` reason has no phase owner.** The new `busy` reason appears in §4B (P1.3) and in the successor flow (§4A, P2.4). Client handling, which treats `busy` as retryable, must ship before or with the first host that emits it. Say which phase owns it.

### 3. Details disproved or replaced by a simpler design

F6 (the latch exists), F9 (park the successor instead of rate-limited busy) and F10 (acceptance alone is sufficient) are in this category. One more:

**F15. Should-fix: the 1 s per-frame write deadline breaks slow but healthy links.** §4A gives "each started frame at most 1 s" and allows queues up to 16 MiB. `MD_STREAM_MAX_PAYLOAD` is also 16 MiB (`src/core/stream.h:40`). At 1 s, a 16 MiB frame needs about 134 Mbit/s. A normal 300 KB IDR frame at 2 Mbit/s takes about 1.2 s. The stream closes, renegotiation asks for a new IDR, and the same thing happens again. Correction: make the deadline progress-based. Close if no bytes are written for N seconds, with N at most the 6 s silence bound, or scale the deadline with frame size up to that ceiling. State the minimum link rate that is supported. A related point: a video byte cap equal to the maximum payload means a single maximum-size frame fills the whole video queue. Say whether that is intended.

### 4. Problems neither document covers

**F16. Should-fix: a revoked client retries forever.** After a winning removal the host closes the stream (§4C). The client cannot tell this apart from a network fault. It retries with backoff up to 10 s, indefinitely. Every attempt is now a stranger's request: it is dropped silently and waits the full answer budget. The Manager shows "Retrying" forever.

Correction: before closing, send opted-in clients a terminal reason on the existing `MD_PKT_SESSION_STATE` envelope, for example `type:"session_end", reason:"revoked"`. The client then stops automatic retry and reports it. Legacy clients get the plain disconnect. Disclosure is acceptable here because the peer is authenticated in this session and already knew it had access. Add the case to the §5 compatibility table and to the Live policy gate.

**F17. Should-fix: a kernel send backlog defeats control priority and the 6 s bound.** Control has priority "between complete packets" only in userspace. Bytes already in the kernel and TLS buffers go out in order. On a slow link with a large `SO_SNDBUF`, a host ping can sit behind seconds of video. The client then reaches its 6 s silence bound while the host is still making progress. Correction: keep the backlog in userspace by bounding `SO_SNDBUF` or using `TCP_NOTSENT_LOWAT` where available. Add a slow-link case to the saturated-send gate that asserts no false loss. Today §9 only says "watch the E2E matrix".

**F18. Note: the access observer table is fixed at eight slots.** `MdHostAccess` keeps `observers[8]` (`src/core/host_access.h:31`). Each Unix management subscription takes one (`management_ipc.c:305`). The plan adds wake-ups for the projection and serve loop, plus up to eight Windows subscription workers, each with its own watch. These can overflow the table, and the plan doesn't say what happens when `md_host_access_watch()` fails. Correction: state the observer budget and the failure behaviour (refuse the subscription with an error), or make the table dynamic.

**F19. Note: raw rejection can drop the successor's dial.** The plan rejects extra connections raw during an active session (§4A). A successor client dialling during teardown gets dropped. Its 1 s per-dial retries inside the 10 s ceiling cover this only if teardown finishes in under ~9 s. With "teardown pending" on a native job that can't be interrupted, it may not. Specify that raw rejection applies only while no successor token is outstanding. Otherwise the successor's connection should be left in the backlog until promotion.

## Questions that would change the design or the order of work

1. **Latch default and owner (F6).** For existing installs, should a missing `unattended_enabled` mean enabled (the plan) or disabled (the November plan and the current code)? Does the client-role `local-unattended` API go away? The answer decides P2.3's migration and its rollback note.
2. **Latch scope.** The November plan's coarse latch (`management-ux-2026-11-14.md:618-621`) turns off unattended access for **every** remembered client on any local remove, until someone explicitly re-enables it. Now that remote winners are enforced live, would a per-peer local deny record do instead? The answer changes P2.3, the Manager UX in F8, and how often owners hit "disabled here".
3. **Presence process owner (F7).** Should the Manager run its own bridge, or should a client child handle presence? And is a signer prompt on each check acceptable? The answer decides whether presence and LAN require launch-protocol or libfipsnode-linking work in the Managers, which moves P4.3 and P5.
4. **Telling a revoked client (F16).** Should a removed client be told it was revoked so it stops retrying? The alternative keeps refusals silent but means it retries forever. The answer adds a wire message to P2.2.
5. **Minimum link rate (F15, F17).** Which slowest link must a session survive? It sets the write-deadline formula, the socket buffer limits and the slow-link gate before P1.2 lands.
