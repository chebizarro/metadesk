# Audit group A — md-72z1 W0/W1 beads + md-kdk8 + md-186e

Audited tree: audit/agent-capabilities @ 41df953 (worktree rp-worktree-audit-agent-capabilities-f188e008-889fe8e0). Static review plus macOS test runs (build-audit, --no-rebuild).

| bead | verdict | one-line reason |
|---|---|---|
| md-72z1.1 (W0.1 capture ownership seam) | COMPLETE | `HostCaptureOwner` owns the ctx, generation and owned cache. The stream capture thread, source switch and MCP use only the owner. Stale-generation and damage-idle tests pass. |
| md-72z1.2 (W0.4 capture owner in standalone MCP) | COMPLETE | `host_run_mcp()` arms a bounded, encoder-free owner locally before the bridge exists. `--no-capture` and `no_interaction` are honoured, and a11y survives capture failure (tested). Nit: the success path is tested only at component level. |
| md-72z1.3 (W0.2 pure crop + bounded PNG) | COMPLETE | Checked stride-aware crop to RGB8 and libpng encode capped at 5 MiB. Tests cover padded/unaligned, channel order, overflow, caps and NV12/GPU rejection. |
| md-72z1.4 (W0.3 remove the false success) | COMPLETE | Action tier no longer has screenshot; the legacy token parses but execution returns -1. Tool-count (14→13) and Unknown-tool tests updated; AGENT_API/spec/mcp-auth corrected. |
| md-72z1.5 (W1.1 co-host startup/shutdown) | GAPS (minor) | `--with-stream`, shared `HostServices`, ordered drain and the instance lock are implemented and E2E-tested on POSIX. Refusal of a second host on **Windows** has no registered test and no tracking bead. |
| md-72z1.6 (W1.2 contextual MCP dispatch + auth) | COMPLETE | `MdMcpCaller`, provider table, begin/take/cancel, off-lock reply render, detached stdio writer, 4/16/4 bounds. Legacy all-caps provenances are refused contextual tools. Tested. |
| md-kdk8 (screenshot false success) | COMPLETE | Real PNG image block from the locally armed owner, gated by agent + `screenshot` feature and live NIP-98/stdio provenance. Near-cap 5.1 MB PNG passes the real proxy test. |
| md-186e (files research spike) | GAPS (minor, docs) | Plan §2.7/§2.4/§2.9 cover threat model, roots and size/transport. The required "interaction with the launch catalogue" / VM-tooling recommendation was never written. The launch design still says artifacts have no channel. |

## Test results (macOS, build-audit, --no-rebuild, --num-processes 2)

All 18 relevant tests passed (Ok 18, Fail 0). `MD_HAVE_SCREENSHOT` is enabled in build-audit (80 occurrences in build.ninja), so the screenshot tests and the `--screenshot` arms of the Python tests ran rather than compiling out. No SKIP lines in testlog.

host files 0.08s · capture geometry sync 1.54s · capture owner generations and idle cache 0.42s · checked crop and bounded screenshot PNG 0.23s · MCP screenshot adapter 0.40s · agent action handler 0.34s · MCP server core 4.18s · MCP accessibility queries 2.83s · MCP contextual dispatch 0.04s · mcp-proxy NIP-98 e2e private relay 10.94s · live grants real host/client loopback 3.54s · MCP stdio transport 0.35s · action parse/encode 0.17s · capture convenience API 0.41s · MCP HTTP+SSE transport 3.55s · installed screenshot probe 0.29s · host_binding 11.83s · managed co-host lifecycle and instance lock 8.01s.

## Per-bead details

### md-72z1.1 — W0.1 Capture ownership seam — COMPLETE
Landed: c0c59f2 (merge 30ae575). New `src/host/capture_owner.{h,c}`; main.c −202/+.
- **One owner.** `HostCaptureOwner` (capture_owner.c:29-40) holds the single `MdCaptureCtx` (`CaptureSource`), the generation, the published atomic generation and the owned last-frame copy. `cache_frame` (:227-274) copies and releases the native frame before returning (:300).
- **Wired.** Every host capture call goes through the owner. Stream capture thread: main.c:1131-1195. Source switch: create_for_output → arm → swap_source (main.c:1075-1130). Startup arm: main.c:3951-3953. MCP pump: mcp_capture.c. The only raw `md_capture_*` use left is the `capture-frame` CLI probe (capture_cli.c), which is legitimate.
- **Generation rules.** The generation moves on rect or size change (:256-259), invalidation (:47-58), fence (:98-106) and swap (:434-444). Damage-idle (`MD_CAPTURE_IDLE`) does not invalidate (:287). The cache is refused after error, revoke or fence (:330, :348).
- **Tests.** tests/test_capture_owner.c:123-194 covers idle keeps the generation, rect-only change, resize, candidate swap, error → idle → no cache, and fence. test_capture_sync and test_host_binding were updated for unchanged video/input geometry. All pass.
- No TODOs or stubs. The close reason ("Merged") is accurate.

### md-72z1.2 — W0.4 Capture owner in standalone MCP — COMPLETE
Landed: 0591dfe (merge 3af6151). New `src/host/mcp_capture.{h,c}`; `MdMcpBridgeConfig.host_services`.
- `host_run_mcp()` (main.c:2762-2957) arms at local startup, before `host_mcp_create_bridge`/transport (main.c:2835-2877 vs 2926). It uses `host_capture_owner_create_bounded` (mcp_capture.c:71), with no encoder and a 5 fps cache pump (mcp_capture.c:18-57). The source is pinned, with no rearm path.
- `--no-capture`: `do_capture` → `capture_allowed=false` → no owner (main.c:3354, 3606; mcp_capture.c:65). HTTP-only hosts without a local Stop/indicator are not armed (main.c:2838), per §2.9.
- Managed noninteractive: `.no_interaction = managed` (main.c:3595) makes `md_capture_start` return `MD_CAPTURE_INTERACTION_REQUIRED`. Status is set to `needs_interaction` (main.c:2870-2875) and the feature is omitted. Standalone `--mcp --managed` stays rejected (main.c:3564; test_cohost.py:171). That is consistent with plan §2.1, since md-uf86.2 (open, outside this epic) owns that change, and managed co-hosting is covered by W1.1.
- Accessibility is unaffected: `test_mcp_capture_failure_keeps_a11y` (test_host_binding.c:206-234) runs the real `host_run_mcp` with a failing capture backend. It asserts that capture was attempted and that `resources/read ui-tree` still succeeds.
- Acquiring frames: `test_mcp_capture` (test_capture_owner.c:77-121) covers the INTERACTION_REQUIRED refusal, arm with consent, the pump publishing frames, damage-idle kept, and the error fencing the cache.
- **Nit, not a gap:** no test drives `host_run_mcp`'s *success* path end to end (status_arm, screenshot slot, watch_loss). It is covered by components (`host_mcp_capture_arm` + test_mcp_screenshot fixture) and by the co-host E2E (test_cohost.py:203-205).

### md-72z1.3 — W0.2 Pure crop + bounded PNG — COMPLETE
Landed: 2442b03 (merge 3298cdd); later refined by md-72z1.34 (native oversized crop).
- `md_capture_crop_bounds` / `md_capture_crop_checked` (capture.c:17-79) work as follows:
  - Validates CPU buffer, packed BGRX/BGRA/RGBX/RGBA, `width <= stride/4`, a division-checked last-row extent (no trailing padding required), half-open region bounds, ≤8192 per dimension and ≤16,777,216 pixels. Overflow-safe ordering.
  - Writes owned, tightly packed RGB8; channel swap by format; alpha/padding dropped. NV12 and GPU buffers return `UNSUPPORTED`.
- `host_screenshot_encode` (host_screenshot.c:79-132) uses libpng RGB8 with a write callback capped at `HOST_SCREENSHOT_PNG_MAX` = 5 MiB (:37-40) and per-row cancellation (:70-74). There is no JPEG fallback. It is built only when libpng is found (meson.build:1009-1022).
- tests/test_screenshot.c covers: padded/unaligned rows (:8-12), bad regions including INT64_MAX overflow (:48-56), short buffer, short stride, stride/height overflow (:57-64), NV12 and GPU unsupported (:66-70), all four channel orders (:72-79), decoded PNG pixel equality (:112-120), cancellation (:123-127), dimension/pixel caps (:131-151), and a 2048×1024 noise frame over the 5 MiB cap (:153-167). It passes.

### md-72z1.4 — W0.3 Remove the false success — COMPLETE
Landed: a0a3f8c, 201e9e2, 2bbc4e1 (merge a8bf559).
- input.c:593-595: `MD_ACTION_SCREENSHOT` now returns -1. The stream host then sends no tree update (agent.c:308-313; main.c:2341-2353), matching the spec text ("does not … produce an action update", metadesk-spec.md:387-388, 956-957).
- The action-tier `metadesk_screenshot` and its region field were removed from mcp_tools.c. The token still parses (test_action.c `test_legacy_screenshot_unsupported`).
- test_mcp.c: tool count 14→13 (:719-733, 1491-1492, 1557). The removed tool returns -32602 "Unknown tool" for an all-caps caller (:1531-1541). Reference container scripts were updated (201e9e2). The stdio test was updated (2bbc4e1).
- Docs: AGENT_API.md, metadesk-spec.md and mcp-auth.md were corrected in a0a3f8c and later superseded by the real screenshot contract (AGENT_API.md:190-232). `MD_PKT_SCREENSHOT` is marked reserved (packet.h; spec:284, 957).

### md-72z1.5 — W1.1 Co-host startup/shutdown — GAPS (minor)
Landed: 589e0d9 (merge 2486ecd). New `src/host/host_services.{h,c}`, `src/host/instance_lock.{h,c}`, tests/test_cohost.py.

Implemented and verified:
- **Flags.** `--with-stream` requires exactly one of `--mcp` / `--mcp-http` (main.c:3547-3553). `--managed --with-stream` is allowed; standalone managed MCP is rejected (:3564). Stdout is reserved for JSON-RPC (`host_reserve_stdio`, :3569; asserted at test_cohost.py:221).
- **Shared services.** One `HostServices` per process (main.c:3574-3581) feeds both the stream and the co-host MCP bridge (main.c:4327-4359). MCP uses the stream's capture owner before any viewer connects (test_cohost.py:199-206, 301-305). A single shared ACL subscription is asserted (:276-279).
- **Ordered shutdown.** `host_stop_services` (main.c:3189-3214) runs: fence access, bridge and services → invalidate (fences capture) → context stop → clear features → drain → wake → stop services → join MCP worker → stop capture → destroy. Order is asserted across EOF, MCP-failure and capture-failure paths (test_cohost.py:193-226).
- **Instance lock.** Advisory `flock(LOCK_EX|LOCK_NB)` on an owner-only file under `$XDG_RUNTIME_DIR/metadesk/` or the Darwin per-user temp dir. It is keyed by session, with private-entry checks (instance_lock.c:113-163). It is taken only when the policy enables a feature (main.c:3573). Windows uses an exclusive-share `CreateFileW` under `%LOCALAPPDATA%\metadesk\host-<session>.lock` (instance_lock.c:31-92). The procedure is documented in AGENT_API.md:27-31.
- **POSIX tests.** Second-host refusal, policy-free hosts not taking the lock, and SIGKILL crash reclaim without unlinking (test_cohost.py:207-209, 230-235) all pass on macOS.

**GAP 1 — Windows second-host refusal is untested.**
- *Required:* the W1.1 AC "second capability-enabled host refused", on every host platform (plan §2.1 names the Windows primitive explicitly).
- *Actual:* the only refusal test, test_cohost.py, is registered only for `host_os == 'linux' or host_os == 'darwin'` (meson.build:2103-2105). On Windows, test_host_files.c:593 only acquires the lock once and never checks a second acquisition. The Windows code path (`ERROR_SHARING_VIOLATION` → busy, instance_lock.c:73-76) has never been exercised by a registered test. No open tracking bead covers it (md-72z1.37 lists ConPTY, MSI and clipboard items, not the instance lock), and the bead has no notes or comments recording VM verification.
- *Fix size:* S. Add a Windows unit test that calls `host_instance_lock(&a, true)` and then `host_instance_lock(&b, true)`, asserting that the second fails and that the lock can be re-acquired after unlock.

Nit, not a gap: plan §2.1 orders "stop capture … → quiesce transports and join". The code joins the MCP worker before `host_capture_owner_stop`. This is safe, because the owner is already fenced in `host_services_invalidate` (host_services.c:80-84) and admissions are fenced first.

### md-72z1.6 — W1.2 Contextual MCP dispatch + auth — COMPLETE
Landed: 3cdaf04 (merge 2a3a3e6). New `src/core/mcp_context.{h,c}`; changes to mcp_server, mcp_http, mcp_stdio and mcp_nostr_acl.
- **Caller and providers.** `MdMcpCaller` carries provenance, connection, pubkey, caps, features and projection (mcp_context.h:20-32). `MdMcpHostProviders` is the provider table (:39-59). Legacy `handler` and new `contextual` are mutually exclusive per tool (mcp_server.c:806-808), so legacy handler signatures are untouched.
- **Same predicate for listing and dispatch.** `tool_eligible` (mcp_server.c:163-169) is used by both `tools/list` (:184-186) and `tools/call` (:255-283).
  - Contextual tools require `MD_CAP_AGENT`, provenance `STDIO` or `LIVE_NIP98`, and the feature bit.
  - Loopback, bearer and static-npub all-caps callers are refused (test_mcp_screenshot.c:231-237).
  - The caller is refreshed and rechecked before reserve (mcp_server.c:270-279). Exact-argument validation is enforced (:262-265).
- **Concurrency bounds.** `OP_LIMIT` 16, `PRINCIPAL_LIMIT` 4, `BUILD_LIMIT` 4 are enforced at begin (mcp_context.c:530-531) and at dispatch reserve (:835-842). Tested by `test_bounds` and `test_dispatch_limits` (test_mcp_context.c:154-187, 264+).
- **Off-lock results.** Replies are rendered outside `dispatch_mu`: mcp_server.c:463-507 and mcp_http.c:933. Stdio has a detached bounded writer thread (mcp_stdio.c:86-116, 378), covered by `test_contextual_writer_order` (test_mcp_stdio.c:471-531) and the later md-72z1.32 failure propagation.
- **Live ACL.** Features are projected per pubkey through `md_mcp_context_project` (mcp_nostr_acl.c:51-61, 208-221).
- No TODOs or stubs. Close reason accurate.

### md-kdk8 — screenshot false success — COMPLETE
Closed via md-72z1.11 (088d405, merge bbf52fd). Each of the bead's "Needed" items:
1. The false success is removed (W0.3 above).
2. Docs are corrected (AGENT_API.md:190-232; spec:36, 387-388, 956-957, 1004-1017; mcp-auth.md:88-99).
3. Real implementation:
   - `host_run_mcp` has a locally armed capture owner, so remote calls never prompt (W0.4).
   - Region and geometry fences are validated (test_mcp_screenshot.c:238-252).
   - Results are an MCP `image/png` block.
   - The 1 MiB figure in the bug was superseded by plan §2.4: the 1 MiB limit is inbound only, and raw PNG is capped at 5 MiB under the proxy's 8 MiB response buffer. test_mcp_proxy.py:366-381 sends a 5.1 MB PNG through the real proxy and signed HTTP path.
4. Pixels need a dedicated `screenshot` feature grant, not agent|input. Live NIP-98 tag `metadesk-features … v1:screenshot` (test_mcp_proxy.py:305; test_cohost.py:247-248). Grant loss unlists the tool and returns `denied` (test_mcp_screenshot.c:276-279; test_mcp_proxy.py:411-412).

Close reason accurate. md-9in9 (OCR) correctly remains open as follow-up.

### md-186e — files research spike — GAPS (minor, docs)
The bead's deliverable is a written recommendation covering four topics: (a) threat model, (b) scoping to allowed folders, (c) size/transport, (d) interaction with the launch catalogue. That includes whether this belongs in Metadesk or stays with VM tooling. The bead says no implementation. The owner later put files in scope (plan Owner decisions, "Files" and "File scope … md-186e's research scope is folded in here", plan:16, 24). Items (a)-(c) are covered:
- Plan §2.7 roots and path rules, §2.4 chunked transport and 16/64 MiB caps, §2.9/§4 threat notes.
- docs/host-file-roots.md (quotas, roots, platform rules).
- Implementation by W3.1 (dea0505/fcca3af, which tags md-186e), with the `host files` test passing.

**GAP 2 — launch-catalogue interaction / artifact-retrieval recommendation not written.**
- *Required:* the md-186e description asks for the interaction with the launch catalogue, which is the motivating "get test output files off a host" use case. Plan §3 (plan:457) also requires the docs to cross-reference md-186e and md-uf86.
- *Actual:* no doc says that `files-read` export roots are the artifact channel for launched apps, or how that relates to `launch` grants. The plan's only launch cross-reference is shell vs launch (plan §2.2, plan:218). The launch design still says artifact retrieval "has no channel" and defers it to md-186e (docs/designs/agent-app-launch-2026-12-22.md:604, 691). No user-facing doc under docs/*.md references md-186e. The close reason ("Delivered by W3.1 host file roots") points to an implementation, not the requested write-up.
- *Fix size:* S, docs only. Add a short "Retrieving test artifacts" section to docs/host-file-roots.md or AGENT_API.md: have the app under test write into an export root, then fetch via `metadesk_files_open_read`. State the threat model and that it needs `files-read`, separate from `launch`. Update the launch design's step-6 row to point to it.

## Out-of-scope observations
- None of these beads leave gaps that are environment-blocked and tracked in md-72z1.37/.38/.39, md-plwt, md-014n or md-mnc2. Gap 1 is testable in CI or on the VM, and it is untracked.
