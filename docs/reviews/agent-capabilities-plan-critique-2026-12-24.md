# Critique: agent capabilities plan (screenshot, audio, files, shell)

**Reviewed:** `docs/plans/agent-capabilities-screenshot-audio-files-shell-2026-12-24.md` (the plan) against the generated plan in `prompt-exports/oracle-plan-2026-12-24-211443-investigate-feasibil-981e.md` (`## Generated Plan` to the end, called "the export").
**Date:** 2026-12-24. **Scope:** a focused critique only. Owner decisions are treated as settled. Spot-checked seams: `session.c`, `management_ipc.c`, `nostr.c`, `host/main.c` HostWriter, and the `mcp_server.c`/`mcp_http.c` dispatch path.

## Context

The plan carries over the export's design faithfully, often word for word. It restructures the export and adds useful evidence: `MD_PKT_CLIPBOARD = 0x23`, line anchors for `host_start_capture` and related functions, the `md_caps_to_strings` bound, and the Appendix. I found no implementation-bearing content from the export that was dropped. Most problems below come from two sources: assumptions the code disproves, which the plan and the export share, and a dependency graph the plan added itself.

## Findings

### Blocking

**B1. The "union" grant breaks the legacy grant serializers. Neither document says how.**
The plan puts the new rights in bits 5–10 of `MdCapability` and extends `MD_HOST_ACCESS_CAPS` (§2.2). It also says to "extend the in-memory grant and bind comparison to cover the union" while never mixing the new tokens into legacy arrays. The code allows only two outcomes, and both are broken:
- `md_session_grants_json` (`src/core/session.c:700-720`) serializes `grants.granted` through `cap_table`. If the six tokens are added to `cap_table`, they go into the legacy `granted` array, which violates the plan's own rule. If they are not added, the round-trip check `md_caps_from_strings(names,count) == grants.granted` (`:712`) fails. The function then returns NULL, and the writer closes the stream on the first grant update (`src/host/main.c:276-286`).
- On the receiving side, `md_session_grants_receive` rejects any `session_grants` object whose field count is not exactly 5 (`session.c:746`). It also rejects unknown tokens (`parse_capability_array`, `session.c:212-233`).
- `md_session_consume_binding` requires exactly 4 fields (`session.c:163`). Neither document says which message the "token-free ACK" is, so this cannot be checked.

*Correction:* Define `MD_CAP_LEGACY_MASK` (bits 0–4) and a separate feature table. Every legacy serializer or parser masks with the legacy mask. `features_v1` gets its own canonical serializer and parser. `session_grants` accepts 6 fields only when features were negotiated. Name the ACK message precisely and give its exact field count. Add round-trip tests that put a feature-bearing mask through `md_session_grants_json` and `_receive`.

**B2. Management IPC mask validation and formatting cannot absorb the new bits.**
- `management_ipc.c:334` and `:405` validate with `bits > MD_HOST_ACCESS_CAPS`. That is a numeric comparison, not a subset test. It works only while the mask is contiguous from bit 0. In the plan's md-uf86-first case (`launch` at bit 5, the block at 6–11), or whenever an unsupported bit sits below the top bit, it accepts bits that are not in the mask.
- `caps_text(uint32_t caps, char out[64])` (`management_ipc.c:279-287`) builds its string with unbounded `strcat`. Eleven tokens plus commas come to about 99 bytes, so a full mask overflows the stack.
- The plan's "exact-mask IPC validation" and its search list (§3) mention `md_caps_to_strings` but neither of these sites.

*Correction:* Change the check to `bits & ~MD_HOST_ACCESS_CAPS`. Use a table-driven, length-checked formatter. Add both sites to W1.3's "Done when".

### Important

**I1. The dependency graph is wrong in ways that change the order of work.**
- W1.2 (contextual MCP auth) depends only on W1.1. It cannot gate tools on `agent` plus a feature bit without W1.3's bits and policy file.
- W1.3 lists no dependencies, yet it includes "local status/stop by generation and operation ID". That needs services and operation tables from W1.1 and later work. *Fix:* Split W1.3 into W1.3a (vocabulary, policy, IPC; no dependencies) and W1.3b (status/stop; after W1.1).
- W4.1 needs `audio_source` from W1.3. W3.1 needs the roots from W1.3. In both cases the dependency is only transitive through W1.4, so it is easy to miss.
- md-kdk8 (P1) is held behind W1.4, the whole binary extension, because W2.1 bundles the MCP and viewer adapters. *Fix:* Split W2.1 into an MCP part (W0.2, W1.2, W1.3a) and a viewer part (W1.4).
- No work item owns building a capture owner in standalone MCP mode. `host_run_mcp()` constructs no capture today (`main.c:1733-1804`). W1.1 covers only co-hosting. Add that work to W0.1 or to a new item.

**I2. The `dispatch_mu` premise is partly wrong; the simpler fix is different.**
HTTP already dispatches into a per-request capture buffer and writes to the socket only after `md_mcp_server_handle_message_as` releases `dispatch_mu` (`mcp_http.c:883-909`, `mcp_server.c:409-426`). Only stdio writes under the lock. The real HTTP cost is building the base64 for a 5 MiB PNG inside the lock.

The plan also misses a constraint. Handlers learn caller authority from a thread-identity global, `md_mcp_server_caller_caps` (`mcp_server.c:438-447`), which `session-info` uses (`mcp_resources.c:89-95`). Off the dispatch thread, or after unlock, it returns 0.

*Correction:* Workers prebuild the serialized result blob outside the lock. Contextual handlers receive `MdMcpCaller` explicitly and never call `md_mcp_server_caller_caps`. Only stdio needs a detached writer. Also add `mcp_resources.c`, which builds its caps token list by hand, to the vocabulary search list.

**I3. HostWriter needs new scheduler state; the plan's text implies a small extension.**
Today the writer simply prefers whichever queue is non-empty: `control.count ? &w->control : &w->video` (`main.c:296`). Control overflow calls `md_stream_close` (`main.c:233-234, 253-256`). The plan does not state two things:
- Feature STATE, CREDIT and terminal messages must never use `host_enqueue_control`. Otherwise a burst exhausts the 32 control slots and closes the stream, the opposite of "feature queue exhaustion never closes the whole stream".
- `video_clock` "from the same writer commit point" means two sends inside the unlocked window after `host_capture_sync_packet_sent` (`main.c:303-310`). Each consumes its own `pkt_seq`. The plan must specify what happens if the send fails between them (close the stream), and how the viewer pairs the stamp with the frame (stamp sequence = frame sequence − 1).

*Correction:* Add a third `HostSendQueue` with explicit round-robin state. Make all feature messages enqueue through it. Write a test that floods STATE traffic while the control lane is full.

**I4. Where the safety defaults narrow owner decisions (owner should confirm, not reopen).**
- Shell: limited to a disposable VM or test identity, and not advertised on macOS. The plan already flags this (§6 Q1).
- Viewer "copy": explicitly excludes file URIs in the clipboard (§2.7.5).
- Monitor switching: disabled whenever screenshot or audio is armed (§2.1). This removes an existing viewer feature on co-hosted desktops.
- "Do not offer attended sensitive capture from a background invocation…" (§2.9): this probably disables screenshot and audio for the most common stdio deployment, a host spawned by the agent client, unless that client launch counts as having a local indicator.
- Linux sink-monitor audio is endpoint-wide too, but §6 Q3 frames endpoint scope mainly as a Windows question.

**I5. Managed and mixed-version gaps (absent from both documents).**
- `--managed` rejects MCP today (§1). W1.1 never says whether `--with-stream --managed` is allowed. Managed (LaunchAgent or Manager) is the main desktop path, so the answer decides whether shared services reach most users.
- "Both Managers updated atomically" cannot hold across separately shipped artifacts: the Flatpak Manager, the macOS Manager app, and a host from deb, MSI or cask. Neither document says what an older Manager does with snapshot or review masks containing bits it doesn't know.

### Minor

- **M1.** The rollback hazard is confirmed: `entry_grant` returns 0 for the whole principal on any unknown token (`nostr.c:3454-3457`). Old *hosts* do ignore `features_v1` in `session_request`, since the parser looks up fields by name without a count check (`session.c:462-530`). The plan can turn "prove" into a cited fact plus a regression test.
- **M2.** §2.4 adds "they may be layered on where a client supports them" for SSE, Tasks and progress. The export said only "not required". This invites unscoped work, so drop it or file a follow-up issue.
- **M3.** §3 says paths "were confirmed to exist… unless marked new". I spot-checked `host_mcp.h`, `viewer_input.c` and `capture_sync.c`, and all exist. But the claim covers every packaging path too, so keep the export's weaker "verify before landing" wording.
- **M4.** Masks are `uint32_t` throughout: `host_access.h:88,95`, `management_ipc.c:652-904`, `nostr.c:3448`, `HostSendPacket.required_caps` (`main.c:79`). The 11–12 bits fit. `MD_MCP_CALLER_ALL_CAPS = UINT32_MAX` (`mcp_server.h:64`) already contains every new bit, so "apply policy independently of the numeric value" is load-bearing. Add a test that an all-caps legacy caller is refused new tools.
- **M5.** The instance lock has no defined primitive, location or stale-lock rule. File-crash recovery (§2.7.4) depends on it, so specify it in W1.1.

## Questions that change design or order

1. May screenshot ship MCP-first, closing md-kdk8, before the viewer adapter and W1.4? This decides the W2.1 split in I1.
2. Is `--with-stream --managed` in scope? If not, managed desktops get MCP or stream, never both.
3. Does an agent-client-spawned stdio host count as having a qualified local indicator and stop path? If not, stdio screenshot and audio are effectively off by default.
4. Is a version floor between Manager and host acceptable? Otherwise the IPC needs a capability-vocabulary negotiation field before the bits are allocated.
5. Should the feature rights live in `MdCapability` bits at all, or in a separate `uint32_t features` field on every grant structure? A separate field makes B1 and part of B2 structurally impossible, at the cost of touching more struct definitions.

## Recommendations (summary)

Fix B1 and B2 in W1.3 before any bit is allocated. Re-cut the dependency graph as I1 describes. Revise the W1.2 design using the existing HTTP capture-buffer path (I2). Specify the third writer lane (I3). Get owner answers to Q1–Q3 before implementation reaches Phase 1.
