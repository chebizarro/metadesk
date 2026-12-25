# Agent capabilities beyond the accessibility tree — screenshots, audio, files, shell: Plan

> **Status:** research and planning spike, 2026-12-24. No production code changes and no runtime qualification were performed. Implementation should follow this plan phase by phase.

## Goal
Give metadesk four new capabilities — still screenshots, audio (live to the viewer and bounded clips for agents), bidirectional file transfer, and a full interactive PTY shell. Each is exposed to **both** MCP agents (stdio and HTTP+SSE, including remote use over FIPS through `mcp-proxy`) **and** the human `metadesk-client` viewer over the binary session stream. Each is backed by **one shared host-side service** and gated by its own explicit, default-off grant.

## Owner decisions

### From the Phase 1.5 interview (2026-12-24)
| Topic | Decision |
|---|---|
| Shell | **Full interactive PTY shell for agents**, as a new separately granted capability. Arbitrary control of the host is the purpose of the app. The md-uf86 design's "Rejected" verdict on arbitrary command lines was a design-agent recommendation the owner never adopted (its recorded owner decisions, d2f3594, do not address it). |
| Consumers | **Both MCP agents and the human viewer, sharing one host-side service.** |
| Audio | **Both**: agents record bounded clips *and* live audio streams to the human viewer, from a shared capture backend. |
| Files | **Bidirectional agent transfer (download and upload) plus drag-and-drop / copy for the human viewer.** |

### Resolved by this plan (evidence-based; see §2)
| Question | Resolution |
|---|---|
| One process or two? | **Co-host** MCP and the viewer stream in one `metadesk-host` process, opted into with a new `--with-stream` flag. Standalone MCP and stream-only modes keep working and instantiate the same services. (§2.1) |
| Consent model | **Local arming at startup plus remote grants.** A remote call never triggers an OS consent prompt. MCP elicitation is optional, never required. (§2.1, §2.2) |
| Large MCP transfers | **Chunked tool calls** under the existing 1 MiB inbound cap. No out-of-band HTTPS endpoint and no experimental MCP Files extension in this release. (§2.4) |
| File scope | **Separate read (export) roots and write (drop) roots**, configured per direction. No defaults, no enumeration, no overwrite. md-186e's research scope is folded in here. (§2.7) |
| Protocol evolution | An **optional `features_v1` extension** that never puts new tokens into the legacy capability arrays, plus one multiplexed packet type. No base header or version change. Feature rights live in a **separate `uint32_t features` field**, so legacy capability code never sees them. (§2.2, §2.3) |
| Screenshot sequencing | **MCP-first.** The MCP screenshot adapter ships as soon as the standalone-MCP capture owner, contextual dispatch and grant vocabulary land, closing md-kdk8 without waiting for the binary stream extension. The viewer adapter follows with the extension. (Execution index, §5) |
| Shell vs launch | **They coexist as separate grants.** `shell` never follows from `launch`, `input` or `agent`. `launch` remains the narrower grant for principals that should not get a shell. md-uf86 may revisit its arbitrary-argv verdict separately (md-ga50). (§2.2) |

### Owner answers to the plan's open questions (2026-12-24)
| # | Question | Decision |
|---|---|---|
| 1 | Shell scope | **Available on any desktop** where the owner lists `shell` in the local policy file, matching md-uf86 owner decision #1 (the config file is the opt-in, with an Access-page warning). No test-VM-only default and no separate test identity. (§2.8) |
| 2 | Shell recording | **No transcript recording**, so a recording failure never gates the shell. Metadata-only audit. |
| 3 | Endpoint-wide audio | **Accepted** behind explicit local enablement. Windows ships endpoint loopback; process loopback is not required. |
| 4 | Resampler | **Whichever performs better.** Default to `libswresample`; a W4.1 benchmark gate decides against speexdsp on target hardware. (§2.6) |
| 5 | MCP-first screenshot | **Yes.** |
| 6 | Stdio local indicator | **A stdio host counts** as having a qualified local indicator and stop path; stdio gets every enabled feature by default. |
| 7 | Managed co-hosting | **Yes**, `--with-stream --managed` is in scope, building on md-uf86.2. |
| 8 | Grant representation | **Separate `uint32_t features` field**, not `MdCapability` bits. (§2.2) |
| 9 | Older Managers | **Read-only view** of feature-bearing grants. |
| 10 | Defaults | Monitor switching **disabled** while screenshot or audio is armed. Clipboard file copies are **included** (§2.7, W3.5). |

No owner-dependent questions remain open; §6 keeps the record.

## Summary
Co-host MCP and the viewer stream in one `metadesk-host` process, with one host-owned service each for screenshots, audio, files and PTY sessions. Standalone MCP and stream-only operation remain supported; they instantiate the same services for the transports they actually expose. A single capture owner supplies video, stills and the system-audio lifecycle without handing either transport a borrowed capture buffer.

Six new permissions, each independently granted and default-off: `screenshot`, `audio-live`, `audio-record`, `files-read`, `files-write`, `shell`. The stream gains an optional extension that keeps unknown tokens out of legacy arrays, and MCP gains bounded, handle-based operations that work through the existing `mcp-proxy`.

Start with **md-kdk8**: replace the false-success screenshot with a real, authorized PNG, delivered over MCP first. Ship each later capability only after both transport adapters, revocation, and the applicable installed-platform gates pass. OCR stays optional follow-up work (**md-9in9**).

> **Revised after design critique** (`docs/reviews/agent-capabilities-plan-critique-2026-12-24.md`): legacy grant serializers and management IPC masks are now explicitly isolated from the new bits (§2.2); the dependency graph was re-cut so md-kdk8 ships MCP-first; the `dispatch_mu` design was corrected to match the existing HTTP capture path (§2.4); the feature writer lane is a third queue that never shares the control queue (§2.3); the instance lock and mixed-version Manager behavior are specified; and new owner questions were added (§6).
>
> **Revised after owner answers (2026-12-24):** shell is available on any opted-in desktop with cleanup-only containment; feature rights moved to a separate `features` field; clipboard file copies added (W3.5); managed co-hosting is in scope; macOS guest supervision is dropped.

## Execution index
Sizes: **S** = localized adapter or focused validation; **M** = multi-file contract or subsystem; **L** = lifecycle, security or platform integration. Keep each feature's registration off until its backend and transport slice are ready. Detailed proof requirements per phase are in §5.

| ID | Work item | Goal | Done when | Key files | Depends on | Size |
|---|---|---|---|---|---|---|
| **W0.1** | Capture ownership seam | One owner for `MdCaptureCtx`, source/geometry generation and owned last-frame cache | Existing video and input geometry unchanged; stale-generation and damage-idle cache tests pass | `src/host/main.c:660-920`; new `src/host/capture_owner.{h,c}` | — | L |
| **W0.4** | Capture owner in standalone MCP | `host_run_mcp()` constructs and locally arms a `HostCaptureOwner` (no encoder) when a capture feature is enabled | MCP-only host acquires authorized frames; `--no-capture` and managed-noninteractive rules honored; accessibility unaffected by optional capture failure | `src/host/main.c:1733-1804`; `src/core/mcp_bridge.{h,c}` | W0.1, W1.3a | M |
| **W0.2** | Pure crop + bounded PNG | Stride-aware checked crop to owned RGB; libpng encode capped at 5 MiB | Synthetic padded/unaligned frames, channel order, overflow, size cap, unsupported formats pass | `src/core/capture.{h,c}`; new `src/host/host_screenshot.{h,c}` | W0.1 | M |
| **W0.3** | Remove the false success | Screenshot leaves the action tier; old action token fails explicitly; docs corrected | `test_mcp.c` tool-count and failure tests updated; `docs/AGENT_API.md` / spec corrected | `src/core/input.c:593-594`; `src/core/mcp_tools.c:556-557`; docs | — | S |
| **W1.1** | Co-host startup/shutdown | `--with-stream` runs stream and one MCP transport in one process with shared `HostServices`; instance lock specified | Lifecycle and ordered-shutdown tests pass; single-transport modes unchanged; second capability-enabled host refused | `src/host/main.c:2319-2343`; new `src/host/host_services.{h,c}` | W0.1, W1.3a | L |
| **W1.2** | Contextual MCP dispatch + auth | `MdMcpCaller` identity, provider table, pending/collect handlers; results prebuilt outside `dispatch_mu`; detached stdio writer | Identity reaches listing and dispatch; legacy handlers untouched; all-caps legacy callers refused new tools; concurrency bounds enforced | `src/core/mcp_{server,bridge,http,stdio,tools,resources}.{h,c}`; `src/host/mcp_nostr_acl.c` | W1.3a | L |
| **W1.3a** | Grant vocabulary, policy file, IPC masks | `MdFeature` enum and separate `features` field on every grant structure; `features_v1` serializer/parser; `--capability-policy`; subset-checked IPC masks; length-checked formatters; unchecked Manager rows; read-only view for older Managers | Feature-bearing grants round-trip through `md_session_grants_json`/`_receive` with base-only grants byte-identical to today's; `management_ipc.c` subset check and table-driven `caps_text` | `src/core/{session,host_access,nostr,managed_store,management_ipc}.*`; `src/core/mcp_resources.c`; `src/host/access_cli.c`; Manager access pages | — | M |
| **W1.3b** | Local feature status and stop | Management snapshot carries feature status/owner/operation ID; local Stop by generation and operation ID | Stop cancels an active operation on each transport; no payload in IPC | `src/core/management_ipc.{h,c}`; Manager pages | W1.1, W1.3a | M |
| **W1.4** | Binary feature extension + writer lanes | `MD_PKT_FEATURE = 0x24`, 24-byte envelope, credit, **third** `HostSendQueue` | Fixed LE vectors, size-before-allocation, credit, cancellation, control/video priority; flooding feature STATE while the control lane is full never closes the stream | `src/core/packet.h`, `stream.c`; new `src/core/feature_wire.{h,c}`; `src/host/main.c:73-345`; `src/client/main.c` | W1.3a | L |
| **W1.5** | Compatibility + policy regression tests | Old/new cross-pairs; old peers tolerate `features_v1`; old Managers cannot strip feature bits | `test_session.c`, `test_host_binding.c` cross-version and revocation tests pass; fuzz targets exist | `tests/test_{session,host_binding,packet,stream}.c`; management IPC tests | W1.3a, W1.4 | M |
| **W2.1a** | Screenshot MCP adapter (closes md-kdk8) | `metadesk_screenshot` / `_get` return PNG image blocks from the standalone-MCP or co-host capture owner | `test_mcp.c` real-PNG tests; `test_mcp_proxy.py` near-cap image | `src/core/mcp_tools.c` | W0.2, W0.4, W1.2, W1.3a | M |
| **W2.1b** | Screenshot viewer adapter | Viewer feature op returns the full-source PNG | Viewer receives and stages a full-source PNG over `MD_PKT_FEATURE` | `src/client/{main.c,ui.cpp}`; `src/host/main.c` | W2.1a, W1.4 | M |
| **W2.2** | Native/portal save seam | Viewer **Save screenshot…** with staged, length-verified save | No incomplete final file on disconnect | new `src/client/file_actions.{h,c}` + picker adapters | W2.1b | M |
| **W2.3** | Screenshot packaging + installed checks | libpng in host closures; near-cap results through the real proxy | Installed deb/RPM/AUR, macOS, Windows checks | `meson.build`; packaging dirs | W2.1a | M |
| **W3.1** | File roots/staging + POSIX backend | Pinned root handles, handle-relative traversal, staged no-replace publish | Race-barrier suite passes on POSIX | new `src/host/host_files.{h,c}`, `file_root_posix.c` | W1.2, W1.3a, W1.4, W1.1 (instance lock for crash recovery) | L |
| **W3.2** | Windows file backend | Handle-relative traversal and atomic no-replace on CLANGARM64 | Same suite passes on Windows ARM64 | new `src/host/file_root_win32.c` | W3.1 | L |
| **W3.3** | File MCP/viewer/stream/picker adapters | Chunked MCP tools; viewer drop, send and receive with progress and Cancel | Byte-equal installed upload/download; concurrent video and clipboard | `src/core/mcp_tools.c`; `src/client/{main.c,ui.cpp,file_actions.*}` | W3.1, W2.2 | L |
| **W3.4** | File package + security regression | Path/chunk fuzzing; Flatpak portal behavior | No malformed transfer writes outside its destination | tests; `packaging/flatpak/*` | W3.3 | M |
| **W3.5** | Clipboard file copies | File-list offers in both clipboard directions, bytes over the files feature, materialized into a drop root or private viewer spool, then exposed as native clipboard file references | Copy on one side, paste in a native app on the other, on each platform pair; over-cap and grant-missing offers refused with a notice | `src/host/main.c` clipboard path, platform clipboard backends; `src/client/file_actions.{h,c}` | W3.3 | L |
| **W4.1** | Common PCM/codec/clip service | Ring, normalization, resample, libopus, WAV and Ogg Opus muxing | Layout, resample, discontinuity, WAV count, Ogg pre-skip/EOS vectors pass | new `src/host/host_audio.{h,c}` | W0.1, W1.1, W1.3a (`audio_source`) | L |
| **W4.2** | PipeWire sink capture | Locally selected sink monitor | Live record/play; sink replacement stops cleanly | new `src/host/audio_pipewire.c` | W4.1 | M |
| **W4.3** | ScreenCaptureKit audio | Audio output on the existing `SCStream` | Installed-host TCC identity verified; no microphone | `src/core/capture_screencapturekit.m` | W4.1 | M |
| **W4.4** | WASAPI endpoint loopback | Event-driven loopback on a named endpoint | ARM64 silent-buffer, loss and endpoint-change behavior qualified | new `src/host/audio_wasapi.cpp` | W4.1 | M |
| **W4.5** | SDL playback + A/V scheduling | Jitter buffer, PLC, `video_clock` join, audio-led playout | p95 latency ≤250 ms and p95 A/V skew ≤100 ms on a clean local route | new `src/client/audio_playback.{h,c}`; `src/client/render.c` | W4.1, W1.4 | L |
| **W4.6** | Audio dependencies + installed qualification | libopus, libogg, libswresample in each closure | Installed checks per artifact; notices and SBOMs regenerated | `meson.build`; packaging dirs; `THIRD_PARTY_NOTICES.md` | W4.1–W4.5 | L |
| **W5.1** | PTY service, API and VT screen | Handles, cursors, ring, libvterm snapshot | Deterministic TUI fixture: screen, cursor, alt buffer, UTF-8, resize, interrupt | new `src/host/host_pty.{h,c}` | W1.2, W1.4 | L |
| **W5.2** | POSIX launcher + Linux cleanup scope | Single-thread launcher; shell in a systemd user transient scope (or delegated cgroup) for tree cleanup, process group as fallback | Descendant cleanup proven on close, revoke, host loss, backpressure | new `src/host/pty_launcher_posix.c` | W5.1 | L |
| **W5.3** | ConPTY + Job | Suspended start into a kill-on-close Job | Same cleanup proofs on Windows ARM64 | new `src/host/pty_conpty.cpp` | W5.1 | L |
| **W5.4** | macOS PTY backend | POSIX launcher with process-group cleanup; documented limit for deliberately detached descendants | Cooperative descendant cleanup proven; detached-daemon limit stated in docs and the Access warning | `src/host/pty_launcher_posix.c` (macOS paths) | W5.2 | M |
| **W5.5** | Viewer terminal pane | Focused terminal input path, F1/Escape preserved | Held-key release and focus tests in `viewer_input.c` | new `src/client/terminal_view.{h,cpp}` | W5.1 | M |
| **W5.6** | Shell audit, packaging, cleanup qualification | Audit events without content; Access-page warning | Elevated and wrong-session starts denied; cleanup proofs pass on each platform | packaging; docs | W5.2–W5.5 | L |

## 1. Current-state analysis

| Boundary | Current behavior and extension point |
|---|---|
| **Host startup** | `host_run_mcp()` builds accessibility and optional input, then `MdMcpBridge`; it supplies fallback input dimensions, not capture geometry (`src/host/main.c:1733-1804`). The early return at `:2319-2343` prevents co-hosting and rejects `--managed` with MCP. Stream mode instead constructs capture, encoder, accessibility and input, then serves one bound viewer at a time (`:2791-2815`, `:2900-3058`). Persistent capture survives viewer replacement; clipboard does not (`:3230-3290`). |
| **Pixels** | `host_start_capture()` (`main.c:688`) gets and releases the first frame; `host_cache_frame()` (`:671`) already keeps an owned CPU copy for damage-idle. `capture_thread_func()` (`:882`) and `host_switch_output()` (`:825`) own steady-state acquisition and source replacement; `host_encode_frame()` (`:751`) applies session quality downstream. `MdFrame` is borrowed and stride-padded (`src/core/capture.h:31-64`). All three backends deliver packed CPU formats; output geometry exists on SCK and DXGI but not PipeWire; there is no general crop and no still encoder (`src/core/capture.c:324-388`). |
| **Stream authority and I/O** | `MdHostAccess` narrows a remembered grant, never widens it, and wakes a joined watcher. The bind mask and current policy are separate checks (`md_host_access_project()`, `md_host_access_bound()`, `md_host_access_permit()` at `src/core/host_access.h:105-110`; `src/host/main.c:1270-1358`). `HostWriter` prioritizes grant state, then control, then video; control overflow closes the stream, video overflow waits for a keyframe (`main.c:73-345`). The receive loop calls `handle_client_packet()` after each complete packet (`:3110-3170`). **Do not run disk, encoder or PTY work in that loop.** |
| **Wire compatibility** | `MdPacketHeader` is 16 bytes, little-endian, v1, with no operation ID (`src/core/packet.h:16-48`, `packet.c:35-59`). Legacy capability arrays reject unknown tokens (`src/core/session.c:202-233,507-512,680-683`). Unknown packet types do not renew liveness. `MD_PKT_SCREENSHOT` is reserved but unused; the existing screenshot *action* is a success no-op (`src/core/input.c:593-594`). Neither is a working screenshot contract. |
| **MCP** | Authentication precedes dispatch, but the tool receives capability bits rather than a stable caller identity; the live ACL projects only `AGENT | INPUT` (`src/host/mcp_nostr_acl.c:143-153`). Stdio enters the all-caps handler (`src/core/mcp_stdio.c:125-170`); bearer, static npub and credential-less loopback also receive legacy all-caps authority. `dispatch_mu` covers handler execution and response delivery (`src/core/mcp_server.c:231-277,403-435`). Handlers return cJSON content arrays. The 1 MiB limit is inbound only; the proxy buffers responses up to 8 MiB. SSE notifications are not a private operation-result channel. |
| **Viewer, Managers, packaging** | The SDL event pump and ImGui overlay already have a single UI owner (`src/client/render.h`, `src/client/ui.h`; `MdOverlayStats` at `ui.h:75`). SDL is initialized video-only, there is no drop handling, and the Access-page precedents are listed in Appendix A. GTK `MdManagerHost` and AppKit `MDHostLink` already consume snapshots and send fenced management commands. Flatpak ships frontends, not a host; AppImage ships only the client. Native Linux and the macOS/Windows host bundles have different dependency closures. The minimal packaged FFmpeg is not a still-image or audio codec provider. |

Appendix A holds the full repository evidence and external research behind this table. Endpoint scope, PipeWire portal behavior, ConPTY API availability on the pinned toolchain, and installed macOS permissions are **qualification inputs**, not claims that the proposed features work today.

## 2. Design

### 2.1 Process model and ownership

| Model | Decision |
|---|---|
| **Co-host in the stream host** | **Chosen.** Both consumers reach the *same instances*, source selection and cancellation state. It costs a bounded host lifecycle refactor, but adds no trust boundary and no pixel IPC. |
| Same library, independent instances | Reuse its code organization, not its topology. Separate instance-owning hosts for the same desktop duplicate capture consent, policy state and quotas, and fail the shared-instance requirement. |
| Separate broker process | Rejected for this release. It adds authenticated local IPC, identity delegation, media copies or shared-memory ownership, and another deployable, without solving OS capture consent. A narrowly scoped PTY launcher/supervisor (§2.8) is not a capability broker. |

**`HostServices`.** New `src/host/host_services.{h,c}` introduces a private aggregate owned by host startup and teardown — not by `MdMcpBridge` and not by a viewer connection. It contains an immutable local policy, one `HostCaptureOwner`, and optional `HostScreenshot`, `HostAudio`, `HostFiles` and `HostPty` instances.

- **Flags.** `--with-stream` combines the stream listener with either `--mcp` or `--mcp-http`; those two MCP transports remain mutually exclusive per process. Without it, existing MCP invocations stay MCP-only and existing viewer invocations stay stream-only.
- **Stdout.** In combined stdio mode, stdout is reserved for JSON-RPC from startup onward; stream diagnostics go to stderr.
- **Instance lock.** An exclusive same-user desktop-instance lock prevents a second capability-enabled host from silently starting a competing set of services. Primitive: an advisory `flock(LOCK_EX|LOCK_NB)` on an owner-only file in the per-user runtime directory (`$XDG_RUNTIME_DIR/metadesk/`, the macOS per-user temp directory, `%LOCALAPPDATA%\metadesk\` with an exclusive-share handle on Windows), keyed by desktop session. Because the kernel releases the lock when the process dies, a stale lock file is reclaimable without PID guessing. File staging crash recovery (§2.7) depends on this lock. A legacy host does not know about the lock; document that it must be stopped before co-hosting is enabled.
- **Managed co-hosting.** `--with-stream --managed` is **in scope** (owner decision 7). `--managed` rejects MCP today; md-uf86.2 ("let a supervised host serve agents") removes that rejection, and W1.1 builds co-hosting on it rather than duplicating it. Managed noninteractive arming rules (below) apply unchanged.

**Capture owner.** Extract the capture lifecycle from `main.c` into `src/host/capture_owner.{h,c}`. `HostCaptureOwner` owns the one active `MdCaptureCtx`, the selected source, the source/geometry generation, and the owned last-frame cache.
- Preserve platform-required startup affinity and make ownership transfer to the capture worker explicit. Only the owner may acquire, inspect same-frame geometry, or release.
- The viewer encoder is optional and stays owned by the capture worker. MCP-only mode neither constructs it nor fabricates stream state.
- Reuse `HostCaptureSync` for **video/input** geometry only. Do not use video sequence numbers as screenshot identity.

**Local arming.** For opted-in capture services, arm the source at **local startup**, before network admission or stdio tool dispatch.
- Remote calls never start OS consent, change the audio endpoint, or restart a revoked capture source.
- For this release, **pin the screen source while screenshot or system audio is armed**: remove monitor-switch support from that host profile, but keep video quality changes. This avoids extending a local pixel consent to a viewer-selected monitor. Stop or reconfigure locally to change source. Existing video-only startup and monitor switching are unchanged.
- `--no-capture` disables pixels and both audio operations, with no fallback to an unconsented context.
- Managed startup is noninteractive: arm only where the OS backend can prove it will not prompt; otherwise report `needs_interaction` and omit the affected feature. Do not relax the existing managed portal rule.

**Audio shares the capture owner and generation**, not a fictitious common native API. On macOS the active `SCStream` supplies both outputs; on Linux and Windows one sibling sink/endpoint reader under `HostCaptureOwner` supplies system PCM with the same local arm/stop lifetime. Video quality changes, a viewer disconnect, or a second MCP caller must not instantiate another audio reader. A capture/backend failure invalidates its generation and stops affected output. In standalone MCP, optional features fail closed without declaring accessibility unavailable; in combined mode, the existing terminal behavior for permanent failure of required viewer capture is retained.

**Ownership keys.** One bound viewer and the existing successor admission are preserved.
| Consumer | Owner key |
|---|---|
| Viewer | `(host generation, bound session ID, peer)` |
| MCP HTTP | `(host generation, live NIP-98 pubkey)` |
| MCP stdio | `(host generation, stdio connection instance)` |

A shared pubkey does **not** let HTTP take over a viewer operation. No handle survives a reconnecting viewer, stdio EOF, host restart, or loss of a relevant grant. An HTTP POST's lifetime is not a session lifetime: ending it ends only that request, not already admitted work; explicit cancellation and operation deadlines cover abandoned HTTP work.

**Shutdown order:** fence admissions and publication → invalidate operation generations → wake workers → stop capture/audio and cancel transfers/PTYs → quiesce transports and join their owners → free services, contexts, ACL and account state. No OS or socket I/O under the access mutex or `client_mu`. Capture callbacks and policy hooks may publish bounded data or signal a wakeup, but must not wait for I/O.

**Service interface.** Each service exposes nonblocking admission and result collection to its adapters, for example:
- `begin(owner, authorization lease, spec) → handle | error`
- `take(owner, handle, cursor) → state/result | error`
- `cancel(owner, handle) → state`

plus the feature-specific operations below. The host supplies trusted owner keys and authorization leases, never values taken from tool arguments. OS work runs only on the owning worker or callback queue. One service-level state table per capability owns handles, reservations and outputs; one shared host-dispatch module translates errors and operation states, not a second service implementation. Generation-tagged completions from canceled work are freed, never attached to a replacement operation.

### 2.2 Grants, policy and compatibility

**Feature field and tokens.** Add a new `MdFeature` enum with bits **0–5**, in this order: `screenshot`, `audio-live`, `audio-record`, `files-read`, `files-write`, `shell`, carried in a **separate `uint32_t features` field** (owner decision 8). `MdCapability` (bits 0–4, `src/core/session.h:30-34`) and `MD_HOST_ACCESS_CAPS` (`src/core/host_access.h:22`) are unchanged, and md-uf86's `launch` takes the next `MdCapability` bit with no coordination needed. Freeze the feature assignments in the first capability release and append new tokens to the released order.
- The field is added to `MdSessionRequest`, `MdSessionAccept`, the in-memory grant, `MdHostAccess` entries, the live ACL projection, management IPC and `MdMcpCaller`. It is serialized only as `features_v1`.
- Observation and recording are separate bits, as are download and upload, because their disclosure and mutation risks differ.
- No new bit implies `video`, `input` or any other bit.
- Viewer commands require their exact feature bit; MCP requires `agent` **and** the tool's feature bit.
- Viewer playback uses `audio-live`; MCP recording uses `audio-record`. Live audio over MCP and recording in the viewer are not part of this baseline.

**Local capability policy.** Add a private, owner-only `--capability-policy ABSOLUTE_PATH` file, loaded once at startup. Absent means no new capability is offered.
| Field (v1) | Meaning |
|---|---|
| `v` | Must be `1`. |
| `enabled: string[]` | Features the host offers at all. Default empty. |
| `stdio: string[]` | Optional subset of `enabled` offered to stdio MCP. **Absent means all of `enabled`**: a stdio host counts as having a qualified local indicator and stop path (owner decision 6). |
| `audio_source: string` | Required when either audio bit is enabled. |
| `read_roots`, `write_roots` | Default empty; defined in §2.7. |

Shell additionally requires the supervised shell profile (§2.8); listing it in `enabled` is not sufficient. Reject malformed, duplicate, conflicting or unknown fields before opening any transport. No relay-sourced paths, endpoints, limits or program configuration. Changes require restart; an immediate local stop remains available without editing the file.

**MCP caller classes.**
- Legacy caller classes keep existing behavior for existing tools. **Never** admit bearer, static npub or credential-less loopback callers to new tools, even though they carry the all-capabilities mask today; a test asserts that an all-caps legacy caller is refused every new tool.
- Preserve static-first admission, including for keys listed both statically and in live policy; advise owners to remove the static listing if they want live feature grants.
- Stdio receives the features that are ready, enabled and (if the field is present) in the `stdio` subset.
- Apply the policy independently of the numeric `MD_MCP_CALLER_ALL_CAPS` value.

**Projection.** Extend the live ACL projection, `required_caps` and `session-info` to intersect policy, backend support and caller authority.
- In co-host mode, borrow the stream host's current account/ACL and local-deny projection; do not start a second `HostMcpAcl` subscription. Standalone MCP keeps `host_mcp_acl_start()` and needs the same local-deny store behavior as the stream host.
- Reuse the existing change feed for SSE tool visibility; readiness changes that alter visibility trigger the same comparison. **Never put results on SSE.**

**Leases and revocation.** A lease captures owner, required mask and operation generation.
- Observe committed policy reductions **in order at projection**, before a regrant can hide them. The existing wake-only observers are a notification mechanism, not a loss ledger.
- The projection records the invalidation and signals workers; no cancellation I/O in the projection callback.
- Check current policy at admission, before starting work, at file publication, and at each data handoff to a transport. A later regrant admits new operations only.
- Unknown HTTP ACL readiness cancels new-feature HTTP leases; existing stream and SSE outage semantics for legacy operations are preserved.
- Already committed file renames and bytes already handed to I/O cannot be retracted.

**Why a separate field.** The grant serializers round-trip the whole capability mask through the legacy token table: `md_session_grants_json` calls `md_caps_to_strings`/`md_caps_from_strings` and returns NULL when the round trip loses a bit (`src/core/session.c:700-720`), and `md_session_grants_receive` requires exactly five fields (~`session.c:746`). Any new bit in `MdCapability` would have made every grant revision fail. With a separate field that bug class cannot occur, at the cost of touching more struct definitions.
- `session_grants` accepts a sixth field (`features_v1`) only when features were negotiated at bind; otherwise it keeps the five-field rule. The token-free ACK is the message `md_session_consume_binding` validates (four fields today, `session.c:163`); it gains the optional field under the same rule.
- Required tests: a feature-bearing grant round-trips through `md_session_grants_json` and `md_session_grants_receive`; a base-only grant is byte-identical to today's; old-format five-field grants still parse.
- Private policy records: store features in a separate optional record field. W1.3a verifies whether old `v1:` readers ignore such a field; if they do, the old-reader rollback hazard below disappears, otherwise the upgrade-before-grant rule stands.

**Management IPC.** `src/core/management_ipc.c` validates masks with `bits > MD_HOST_ACCESS_CAPS` (lines 334 and 405). That numeric comparison equals a subset check only while the mask is contiguous from bit 0, so any reserved gap (for example `launch` landing out of order) would admit unsupported bits. `caps_text` (279-287) writes names into a 64-byte buffer with unchecked `strcat`; five names fit, eleven overflow it. W1.3a replaces both: a subset check `bits & ~MD_HOST_ACCESS_CAPS`, and a table-driven, length-checked formatter. `src/core/mcp_resources.c:89-95` builds its own capability token list and is updated in the same landing.

**Mixed Manager/host versions.** An older Manager that rewrites a remembered grant must not silently strip features. The host advertises its feature vocabulary in the management snapshot; a Manager that does not recognize it gets a **read-only view** of feature-bearing grants and its edits to those principals are refused (owner decision 9). No hard version floor.

**Vocabulary expansion.** Extend `MD_HOST_ACCESS_CAPS`, the canonical parsers and serializers, subset-checked IPC validation, and both Managers' approval and remembered-policy controls atomically for each vocabulary expansion.
- New checkboxes start **unchecked**, even if requested or already remembered in a pending review. Editing an existing remembered grant displays its actual bits. Unsupported options cannot be approved for a session. Keep generation/revision fencing.
- Show current feature use as metadata in the existing management snapshot/subscription, with a local stop for a feature operation by generation and operation ID.
- No payload in IPC or logs. Windows keeps the existing CLI/management path rather than requiring a Windows Manager.

**Wire opt-in without breaking old peers.** Keep v1 framing and the legacy `capabilities`/`granted` arrays unchanged.
- Add optional `features_v1` token arrays to `MdSessionRequest`, `MdSessionAccept`, the token-free ACK, and the negotiated `session_grants`. The request carries the field only on explicit feature opt-in; absent means no support and no feature grant.
- Parse the field strictly on updated peers: a canonical nonempty subset of the six tokens, no duplicates. Omit an empty accepted or reduced set. **Never mix these tokens into the old arrays.**
- Extend the in-memory grant and the bind comparison to cover the union, and require the ACK's exact feature set to match the authenticated acceptance.
- Offer features only with `live_grants`, applying its existing complete-state revision semantics to the union.
- Keep at least one independently requested base capability in the stream request **and** the grant; losing the last base bit ends the stream. MCP has no such stream prerequisite.

**Old peers.**
- An old host ignores `features_v1`: the current request/accept parsers look up known fields by name and do not reject unknown ones (`src/core/session.c:462-530`). It negotiates only base rights; the new viewer then reports which requested features were not granted and never sends extension packets.
- W1.5 adds a regression test that pins this behavior. If any supported older release turns out to reject the field, default to sending base-only to that build, and require explicit updated-host configuration before sending an extension request — with no automatic retry that silently drops requested rights.
- Old viewers never receive the field or extension packets.
- This does **not** solve old private-policy readers: an old build reading a `v1:` record containing a new token denies that principal entirely. Upgrade every reader before writing new tokens; before rolling back, remove the new tokens with an updated writer and verify policy propagation.

**Shell and launch.** `shell` does not follow from `launch`, `input` or `agent`, and `shell` does not grant the catalogue API. The owner decision supersedes md-uf86's rejection of a **separately granted PTY**, not the catalogue's ban on arbitrary program, argument and environment overrides. Leave the accepted md-uf86 design intact and cross-reference it.

### 2.3 Binary session extension

Use **one negotiated multiplexed extension**, not six independent packet families and not a change to the base header. The services share correlation, cancellation and byte accounting; feature-specific validation stays in typed adapters. Leave `MD_PKT_SCREENSHOT = 0x05` reserved. Allocate **`MD_PKT_FEATURE = 0x24`** (`MD_PKT_CLIPBOARD = 0x23` is currently the highest type, `src/core/packet.h:31`).

| Extension field | Contract |
|---|---|
| **Common envelope** | 24 bytes LE: `version:u8=1`, `feature:u8` (1–6, in the grant order above), `kind:u8`, `flags:u8=0`, `operation_id:u64`, `position:u64`, `value:u32`. Operation IDs are nonzero, monotonically increasing, assigned by the viewer per bound connection, never wrapped or reused. A START with an old ID is a protocol violation; delayed in-flight frames for a retired ID are dropped. There are no host-initiated operations: incoming downloads require an explicit viewer request. |
| **`START=1`, `STATE=2`, `COMMAND=3`** | `position = value = 0`; body is a UTF-8 JSON object, max 4 KiB; duplicate or unknown fields are refused for the selected operation. START carries the feature's open/request args. COMMAND carries `op` and that operation's args, omitting the handle and using the envelope ID. STATE carries the MCP metadata equivalents, omitting the handle. A successful open precedes data. Use STATE for status, error and EOF. |
| **`DATA=4`** | For reliable payloads `position` is the next byte offset and `value = 0`; max 16 KiB body; no zero-length DATA. For **live audio only**, `position` is the packet index and the body is `capture_ns:u64 LE` followed by a single Opus packet (max 1275 bytes). Screenshots are sent as reliable PNG bytes; file writes and PTY input are viewer-sent bytes in order. |
| **`CREDIT=5`, `CANCEL=6`** | No body. CREDIT carries the receiver's next consumed byte offset in `position` and its window in `value`, max 64 KiB per direction. Absolute cumulative limits make duplicates harmless; a decrease or invalid advance is rejected, and older updates are ignored. Live audio uses `position` as the next consumed-or-skipped packet index and `value` as a window of at most eight packets. CANCEL has both fields zero, is idempotent, and retires the operation. |

**Validation order.** Enforce the **16 KiB + 24-byte** outer limit before allocation in `stream.c`; then enforce exact per-kind limits, sender direction, feature grant, offsets and current credit.
- Structural violations, unsolicited IDs, or features not authorized at bind **close the connection**.
- A packet for a grant removed since bind is **dropped**.
- Operation failures with framing intact terminate **only that operation**.
- Credit is granted after consumption into the bounded destination, never merely because a packet arrived.
- Reliable offsets must be contiguous. No replay or gap repair within a bound TCP connection. File/PTY state is never resumed with a new session token.

**Writer arbitration.** Extend `HostWriter` with a bounded feature lane, not a second socket writer. The lane is a **third `HostSendQueue`** alongside control and video, with its own round-robin state. Today the writer picks `control` whenever it is nonempty, otherwise `video` (`src/host/main.c:296`), and control overflow closes the stream; feature messages therefore **never** use `host_enqueue_control`. W1.4 includes a flood test: saturate feature STATE while the control lane is full and assert the stream stays up.
- Queue at most one unsent reliable chunk per direction per operation, at most eight live audio packets, and 256 KiB total in the feature queue. Coalesce status and credit per operation, preserve terminal state, and reserve capacity for it within the lane.
- Apply the same arbitration on the viewer's outbound path: hand sends to one connection writer; never block SDL while draining an upload.
- Order: grant/end and existing control first between packets; then at most one audio packet and one reliable feature chunk between pending video frames; when video is idle, round-robin reliable operations, checking control before every packet.
- Limit file data to **512 KiB/s aggregate per stream**, both directions combined. PTY and screenshot traffic are not charged to that bucket.
- Backpressure stops reliable production; audio drops stale queued data and never blocks capture. Credit-starved file or screenshot delivery times out after **30 s** without progress; a PTY whose output buffer is full and undrained closes after **10 s**.
- **Feature queue exhaustion never closes the whole stream** (unlike control-queue overflow today).

**Liveness.** Recheck generation and authority at dequeue. The existing 2 s write-stall and 6 s receive watchdogs are retained; feature traffic does not stand in for keepalive, and partial feature frames get no extra liveness credit. Regular ping/pong is always sent. A video frame already in TCP cannot be preempted: test this under shaped bandwidth, drop late audio rather than accumulating delay, and do not promise real-time behavior on a saturated link.

### 2.4 MCP operation contract

**Caller context.** Add an internal `MdMcpCaller` and an opt-in contextual tool handler variant rather than changing every legacy handler signature.
- `MdMcpCaller` carries provenance, copied identity, effective capabilities and a lease factory. HTTP constructs it only after existing authentication; stdio constructs it once per transport instance.
- `MdMcpBridgeConfig` and `MdMcpToolCtx` gain a borrowed host-provider table and an opaque context. `tools/list` and `tools/call` use the same eligibility predicate.
- Preserve the old wrapper entry points for legacy tools and tests. Plumb identity into both listing and dispatch; never infer it from a bearer value, JSON arguments, or a supplied handle.

**No waiting under `dispatch_mu`.** New handlers validate and then enqueue or collect **without waiting** on capture, filesystem, encoder or process events.
- Asynchronous operation state replaces waits: return `pending` immediately, with `retry_after_ms: 100` for clients that choose to poll.
- **Per transport.** HTTP already writes outside the lock: `md_mcp_server_handle_message_as` fills a per-request `HttpResponseCapture`, and the socket write happens after unlock (`src/core/mcp_http.c:880-912`). The real cost under the lock is building large results (base64 PNG/WAV/file chunks). Workers therefore **prebuild the serialized result blob** off-lock; collect only attaches it. Only stdio writes under `dispatch_mu`, so stdio alone gets a detached, bounded writer for contextual responses. Keep legacy notification ordering, run a final authorization check immediately before delivery, and never retain an HTTP sink in a worker.
- Contextual handlers receive `MdMcpCaller` explicitly and **never** call `md_mcp_server_caller_caps`, which is bound to the dispatching thread (`mcp_server.c:438-447`).
- Bound outstanding contextual dispatches to **4 per principal and 16 globally**, with at most **4 large result builds** globally.
- Retain current stdio newline framing, write deadlines, HTTP guards and proxy forwarding.
- SSE, Tasks, elicitation and progress are **not used** by this contract. Adopting any of them is separate future work.

**Common schema.**
- Arguments are exact JSON objects with no extra or duplicate keys.
- `handle` is a host-generated 128-bit random lowercase hex string; a CSPRNG failure refuses admission.
- Offsets, sizes, rows and columns are integral JSON numbers within stated bounds. Times on the host monotonic nanosecond clock and geometry generations are decimal strings.
- Each result contains one text block holding a JSON object with `state` (`pending | ready | open | complete | closed | failed`), `handle` for an admitted operation, and the fields below. A second `image` or `audio` block is added only where specified. File and PTY bytes are canonical padded base64 inside the text metadata.
- Terminal failures use `isError: true` plus `code` and a fixed human-readable `message`; never echo untrusted paths or data.
- Codes: `denied`, `unavailable`, `busy`, `invalid_args`, `not_found`, `stale_geometry`, `too_large`, `offset_conflict`, `timeout`, `cancelled`, `source_lost`, `io_error`, `name_exists`, `process_failed`.
- Foreign, expired and unknown handles are indistinguishable (`not_found`). If the caller has lost the feature grant, the outer tool gate returns `denied` before lookup.

**Tools.**
| Tool | Arguments → result-specific fields |
|---|---|
| `metadesk_screenshot` | `{region?:[x,y,w,h], geometry?:string}`. A region requires `geometry`; an omitted region requests the current full source, and `geometry` is then an optional fence. → `pending {handle}`. |
| `metadesk_screenshot_get` | `{handle}` → `pending`, or `ready` with `source, width, height, region, geometry, capture_ns, frame_seq` plus an `image/png` image block. `width, height` are source-frame dimensions; `region` gives the output dimensions. |
| `metadesk_audio_record` | `{duration_ms: integer 100..10000, format?: "wav" \| "ogg-opus"}`, default `wav`. → `pending {handle}`. |
| `metadesk_audio_record_get` | `{handle}` → `pending`, or `ready` with `format, duration_ms, sample_rate, channels, start_ns, bytes` plus an `audio/wav` or `audio/ogg` audio block. |
| `metadesk_files_open_read` | `{root, path}` → `pending`, then `open {size, next_offset: 0}` via status. |
| `metadesk_files_open_write` | `{root, path, size}` → `pending`, then `open {size, next_offset: 0}` via status. |
| `metadesk_files_read` | `{handle, offset, max_bytes}` (`1..262144`) → `pending` or `open {offset, next_offset, eof, data}`. The first call queues the read; repeat the same request to collect, or to replay the most recent chunk. Reading at EOF returns empty data with `eof: true`. |
| `metadesk_files_write` | `{handle, offset, data}` (decoded `1..262144` bytes) → `pending` or `open {next_offset}`. `next_offset` advances only after the worker accepts the bytes into the staged file. Repeat the same offset with identical decoded bytes to recover a lost response; different bytes or another out-of-order offset return `offset_conflict`. |
| `metadesk_files_finish_read` / `metadesk_files_commit_write` | `{handle}` → `closed` for a read; `pending` then `complete {size}` for a write commit. Commit requires the exact declared length. Repeating commit returns the known outcome and never republishes. |
| `metadesk_files_read_status` / `metadesk_files_write_status` | `{handle}` → `state, size, next_offset` once opened; pending opens need not know size. Status also reports terminal open/commit failure. |
| `metadesk_files_cancel_read` / `metadesk_files_cancel_write` | `{handle}` → `closed` if cancel wins; `complete` if write publication already won. Read and write tools and handles are direction-specific, so one grant cannot inspect or cancel the other direction. |
| `metadesk_shell_open` | `{cols?: integer, rows?: integer}`; defaults `80, 24`, ranges `20..240`, `5..100`. **No program, user, argv, cwd or environment arguments.** → `pending {handle}`. |
| `metadesk_shell_read` | `{handle, offset, max_bytes}` (`1..16384`) → `pending` during open; otherwise `open` or `closed` with `offset, next_offset, eof, data` and, on terminal exit, `exit_code` or `exit_signal` (the other null). Empty data with `eof: false` means no new bytes. Requesting the next cursor acknowledges the previous chunk; its bytes are retained for one retry until acknowledged. |
| `metadesk_shell_write` | `{handle, offset, data}` (decoded `1..16384` bytes) → `open {next_offset}` once the bounded input queue accepts it. The offset acknowledges enqueue, not execution by the subprocess; the immediately preceding identical write replays its receipt. |
| `metadesk_shell_resize` / `metadesk_shell_interrupt` / `metadesk_shell_close` | Resize `{handle, cols, rows}`; interrupt and close `{handle}`. → `open {cols, rows}` or `open` for accepted control; `pending` while closing; `closed` once teardown completes. Interrupt sends the terminal interrupt character through the PTY input path — never a client-selected PID or arbitrary signal. Do not automatically retry an interrupt after ambiguous delivery. |
| `metadesk_shell_snapshot` | `{handle}` → `open` or `closed` with `{cols, rows, cursor:{x, y, visible}, lines:[string], alternate: bool, output_offset}`. A bounded screen, not scrollback; coordinates are zero-based; `output_offset` identifies the byte prefix rendered. |
| `metadesk_capability_cancel` | `{feature: "screenshot" \| "audio-record", handle}` → `closed`. The selected feature's grant is applied before lookup. |

**Lifetimes and retention.**
- Start a screenshot or recording at most once per call; a lost start response must not be retried automatically.
- Screenshots have a 2 s work deadline; recordings have their requested duration plus 2 s to produce the clip.
- Screenshot and clip results are retained for 30 s, at most two per feature host-wide, then freed.
- File and shell terminal tombstones are metadata-only, kept 60 s, at most 32 per service; complete uploaded bytes are never retained in a tombstone.
- File handles are cancelled after 60 s without progress or 30 minutes total. A shell lives at most 30 minutes, or five minutes without owner interaction.
- Session, policy and local stops override all TTLs. A terminal's final unread output stays available for up to 30 s after normal exit, only while authorization remains valid.

**Size budget.**
- A 256 KiB chunk is under 350 KiB as base64 before metadata — below the 1 MiB inbound limit in `mcp_stdio.c` and HTTP.
- Cap raw PNG at **5 MiB** and the WAV payload below **2 MiB**, so even the PNG's base64 plus JSON envelope fits the proxy's 8 MiB response buffer. Test the **serialized** bounds through the real proxy.
- Cap MCP files at **16 MiB** per file and stream files at **64 MiB**.

**Chunked tools are the baseline.** They reuse signed POSTs, work over stdio and FIPS, and need no new endpoint or credential type. They cost one signature per call and are unsuitable for unbounded bulk sync. An out-of-band HTTPS byte endpoint would improve bulk throughput but would need independently reviewed listener identity, authorization, range and cleanup semantics; it and the experimental MCP Files extension are **not** added here.

### 2.5 Screenshot service — md-kdk8
- Remove screenshot from MCP action registration (`src/core/mcp_tools.c:556-557`) and make the historical input action fail explicitly (`src/core/input.c:593-594`). Keep parsing the `screenshot` action token for old callers, but do not turn it into a pixel authority. Ship the docs and tool-count test corrections with the removal.
- `HostScreenshot` takes at most one capture request and one encoding job at a time; overlapping requests return `busy`.
- The capture owner may use the current generation's healthy cached frame on a damage-idle source. It must not use a cache after a backend error, lock, source/geometry invalidation, or loss of consent. Capture time is reported even for damage-idle snapshots. Same-generation dimensions and metadata come from the selected frame, never from input fallback dimensions.
- **Regions** are half-open, top-left, in **delivered frame pixels**, independent of video scaling. V1 does not accept desktop points or accessibility-node IDs on any platform; a full-source result or the viewer's source metadata supplies the geometry for later crops, including on PipeWire. Capture natively, before `md_quality_scale()`, unless the operator imposed `--capture-max-size`; report actual delivered dimensions and never upscale. For an over-budget full source, return `too_large` with source dimensions and generation so a region can be requested without first receiving an image.
- **Validation.** CPU buffer, packed format, row extent, checked last-row offset, region bounds and pixel product. Cap at **16,777,216 pixels** and 8192 per dimension, including the cache when it is enabled for screenshots; fail rather than silently clipping.
- **Crop and encode.** Copy into a tightly packed RGB crop, converting BGR/BGRA/RGBX/RGBA and discarding alpha/padding, then release the borrowed frame before encoding. Reject NV12 and non-CPU input in v1. Work is linear in cropped pixels, with one owned crop and one capped encoded output. Use **libpng** on all platforms, host-only, with bounded output and cancellation checks between rows. Fail at 5 MiB: no JPEG fallback, no FFmpeg profile change, no native-image dependency in the viewer.
- **Viewer.** F1 offers **Save screenshot…** for the authorized full source. The viewer chooses the destination before requesting, stages the received PNG bytes, and commits only complete, length-matching data. The receive path does not decode PNG.
- MCP success is an image block, never a tree response. OCR is not implemented; pixels and any text later extracted from them are untrusted.

### 2.6 Audio service
`HostAudio` owns one worker, one bounded source ring, one optional live-encoder state, and one in-flight recording host-wide.
- Native callbacks copy PCM and timestamp into the bounded ring. The worker normalizes layout and sample type to interleaved float stereo at **48 kHz** on the `md_capture_clock_ns()` timeline. Mono is duplicated; qualify the documented stereo/channel-mask mapping before enabling multichannel input, and reject unknown mappings.
- Resample with **`libswresample`** as a separately declared audio dependency; do not rely on an unverified installed FFmpeg component. Owner decision 4 is "whichever performs better": libswresample has hand-written SIMD for x86 and AArch64, and its source is already pinned for the H.264 profile, so it is the default. W4.1 benchmarks it against speexdsp's resampler on the ARM64 targets at matched quality, and swaps if speexdsp wins; the resampler sits behind an internal interface. In the common case all three backends deliver 48 kHz and no resampling runs.
- Clamp non-finite or out-of-range samples before output. Feature start/stop does not alter video cadence.
- Do not acquire audio until a locally armed, authorized consumer exists. On macOS this means enabling audio output on the owning `SCStream`, not creating a second stream.

| Platform | Backend and shipping gate |
|---|---|
| **Linux** | Native PipeWire sink-monitor capture of the locally selected sink (`stream.capture.sink=true`, explicit `target.object`). No microphone, no node fallback, no automatic default-sink following. Portal ScreenCast permission does **not** authorize audio. Qualify sink replacement, missing PipeWire and source revocation; stop on mismatch. |
| **macOS** | ScreenCaptureKit system audio on the video stream; set `excludesCurrentProcessAudio`, inspect the actual `CMSampleBuffer` PCM format, copy before the callback returns. Verify the installed host's TCC identity and the native audio scope; do not describe display selection as app-specific audio isolation. No microphone. |
| **Windows** | Event-driven WASAPI endpoint loopback on a locally named render endpoint; parse `GetMixFormat`; qualify silent buffers, loss and event behavior on ARM64. The endpoint mix may include other sessions — require explicit local acceptance of that scope, and stop on lock or endpoint invalidation. No process-loopback header dependency, no microphone. |

**Live (viewer).**
- Encode 960 samples/channel every 20 ms with libopus in audio mode, 96 kbit/s stereo VBR as the initial profile. Timestamp the first sample.
- The viewer starts audio paused until explicitly unmuted, opens SDL audio only on demand, requests 48 kHz stereo, and converts to the obtained device format if needed.
- Target a **60 ms** jitter buffer, max **120 ms** including SDL-queued audio. Use sequence gaps and Opus PLC for up to three consecutive missing blocks, then silence/rebuffer. Drop late blocks.
- Clear decoder, jitter and SDL queues on revocation, pause, source change or disconnect. Pause/stop the live subscription when viewer playback stops.
- `render.c` keeps ownership of SDL video; client audio owns its device and closes it before SDL shutdown.

**A/V timing.**
- For an `audio-live`-granted extension session, send `video_clock` STATE metadata with each presented candidate's wire video sequence and capture nanoseconds, immediately before that video packet and from the same writer commit point (the `host_capture_sync_packet_sent` commit, ~`main.c:303`). It is reserved as part of the video emission, not a separately queued control entry. These are two socket sends: if the second fails, close the stream as for any partial write. Because the writer increments one shared sequence counter, the viewer pairs a stamp with the video packet whose sequence is the stamp's sequence + 1. Do not reinterpret `MdPacketHeader.timestamp_ms`.
- The viewer joins timestamps by video sequence, discards unmatched stamps on decode failure, and invalidates on discontinuity.
- Audio is the playout clock when healthy: hold early video at most 60 ms; drop presentation of video more than 100 ms late, but keep feeding reference frames to the decoder. Video-only mode is unchanged.

**Record (agent).**
- Start at the next complete 20 ms block; round the requested duration **up** to a block boundary and return the actual duration (still ≤10 s).
- **WAV:** PCM signed 16-bit little-endian, stereo, no ancillary chunks (≤1,920,044 bytes).
- **Ogg Opus:** separate encoder state and libogg muxing with Opus headers, pre-skip, final granule and EOS; cap at 512 KiB. Encode from the same samples, not from the lossy viewer bitstream.
- Silence delivered by the backend is valid audio. Source loss, callback overrun, or a timing gap that cannot be represented as delivered silence **aborts** the clip rather than returning undisclosed partial audio.
- No PCM history before the call, no disk spooling, no recording by default.

### 2.7 File service
`HostFiles` owns pinned root handles and one bounded I/O worker queue.

**Roots.** Policy roots are arrays of `{id, path}` per direction: unique ASCII IDs of 1–32 `[a-z0-9_-]` characters, absolute paths, at most eight roots per direction. The default is **no roots** — not Home, not Downloads. Read roots are operator-curated export directories; write roots are private drop directories, separate from and non-overlapping with export roots and with host configuration/credential directories. No enumeration, arbitrary local absolute paths, automatic opening, directory creation, rename or overwrite. MCP's "roots" concept is unrelated.

1. **Path acceptance and traversal.** Accept UTF-8 relative paths with `/` separators, ≤1024 bytes and ≤16 components. Reject empty components, `.`/`..`, control characters, NUL, backslash, colon, platform device/reserved names, and trailing spaces/dots.
   - Open **relative to the pinned root**, never by canonicalizing a string and reopening it. Only local filesystems with qualified semantics.
   - Walk directories by handle, excluding symlinks/reparse points and mount/volume crossings; refuse non-regular files and multiply linked finals.
   - POSIX: no-follow, descriptor-relative opens; file identity from the open handle.
   - Windows: native handle-relative traversal, retaining non-delete-sharing directory handles. Do not extend the private bearer-file helper into a path-based check-then-open. Verify the exact Windows primitives on CLANGARM64.
   - If safe traversal or atomic no-replace publication is unavailable, disable that root.
2. **Reads.** Open the source once and check size and identity on that handle. Require the operator to publish immutable export files (write elsewhere, then rename). Detect observable size/timestamp/identity changes before each chunk and at EOF, and abort on change; do not claim metadata checks are a snapshot against concurrent same-user writers.
   - Hold only one outstanding read or write chunk per transfer. Include the declared length and verify exact offsets and length; transport integrity comes from the existing authenticated route.
   - Compute an incremental **SHA-256 receipt** over file bytes, expose it at EOF/commit, and verify it on the receiving side when supplied. It detects truncation or mismatch, not a malicious authorized sender.
   - MCP allows retrying the last chunk **on the same live handle**; there is no reconnect or durable resume.
3. **Writes.** Reserve declared bytes before admission.
   - Quotas: at most 4 open handles per authority, 8 per host; **256 MiB** aggregate staged reservations; **512 MiB/day** committed uploads per running host, reset on host restart or UTC-day rollover. Document these as application quotas, not a substitute for a filesystem quota.
   - Create private exclusive staging in the destination directory, append at exact offsets, flush the completed file, recheck lease and destination identity, publish atomically **without replacement**, then sync directory metadata where supported.
   - Commit is the no-replace publication point. If durability confirmation fails after publication, report `io_error` with `published: true` and do not retry.
   - Only reserve directories in which untrusted local users cannot exchange entries during commit. A same-user process with full access to that directory is outside this file boundary.
4. **Cancellation and recovery.** Cancel/abort closes handles and removes staging; a committed final is never deleted. Crash recovery (which runs only while holding the instance lock, §2.1) scans only the configured write roots' private staging area for service-owned stale staging, after acquiring the single-host lock; it never recursively deletes arbitrary paths. A hung native I/O call must not hold dispatch or transport locks; cancellation fences its completion, and a worker that cannot drain disables its service rather than spawning duplicate workers.
5. **Viewer.**
   - **Upload** via `SDL_DROPFILE` or an explicit file chooser. Consume the SDL path once and free it with `SDL_free`; show size and the selected host write root/relative destination; require **Send**.
   - **Download** via **Receive file…** in F1: ask for export-root ID and relative path, then open a local Save As picker before initiating. The chosen filename is local; the host can never supply an absolute destination.
   - Both show progress and Cancel. Where a picker provides only a writable document handle, spool and verify privately before writing; do not claim atomic local publication where the portal cannot provide it.
   - Explicit send/receive and drag-and-drop are the primary paths. Clipboard file copies are also supported (next item).
   - Disable unavailable picker/drag paths rather than widening sandbox access. Screenshots use the same local save primitive.
6. **Clipboard file copies (W3.5, owner decision 10).** When clipboard sync is active and the source clipboard holds file references (`text/uri-list` on Linux, file URLs on the macOS pasteboard, `CF_HDROP` on Windows), the source sends a **file-list offer**: display names, sizes and opaque offer IDs, never host paths. The offer uses the viewer-initiated files-feature operations below on `MD_PKT_FEATURE`; `MD_PKT_CLIPBOARD` is unchanged.
   - **Gating.** Requires the clipboard direction **and** `files-read` (host → viewer) or `files-write` (viewer → host). Missing either: the text clipboard still syncs, and the file offer is dropped with a visible notice.
   - **Host → viewer.** The host opens each offered file when the offer is made, pinning handle and identity (same read rules as item 2). The offer is a one-shot authorization for exactly those files, not a nameable path, so read roots do not apply. Record this explicitly: a principal with `input`, clipboard and `files-read` can copy any file the desktop user can read.
   - **Viewer → host.** Bytes land in a write root (the policy's `clipboard_drop` root ID, or the first write root) under the normal staging, quota and no-replace rules. Only after commit does the host clipboard receive file references to the published files.
   - **Transfer.** Eager on copy, capped at **64 MiB per offer** and 64 files; larger offers are refused with a notice pointing at Send/Receive. Lazy, paste-time transfer through platform virtual-file APIs is a possible later improvement, not baseline. The viewer stores received files in a private spool and sets local clipboard file references to them; where the sandbox cannot expose spool files to other apps (Flatpak without a documents-portal path), clipboard files are disabled on that build.
   - A newer clipboard change cancels an in-flight offer. MCP agents do not see clipboard offers; they use the file tools.

   **W3.5 execution decision (supersedes the original symmetric START design; not an implementation status claim):**
   - Retain §2.3 viewer-only START/COMMAND, strictly increasing viewer IDs and the 4 KiB JSON bound. For host → viewer, the viewer opens one `files-read` START `{"op":"clipboard_watch"}`. The host pins the local sources before sending a STATE with `offer` (32 hex characters), `count` and `bytes`, or a `refused` notice (`too_large` or `not_granted`). The viewer opens a read per `clipboard_offer` and `index`; its open STATE includes the validated basename and size. Transfer at most two entries concurrently, using existing DATA/CREDIT/receipt handling, and expose the private spool only after all entries verify. New offers invalidate old IDs and terminate in-flight reads of the superseded offer.
   - For viewer → host, use a `files-write` START `{"op":"clipboard_offer","count":N,"bytes":T}`, then a write START per `clipboard_offer`, `index`, `name` and `size`. A final COMMAND `{"op":"commit"}` on the offer preflights every destination for no-replace conflicts before publishing. If a later publish still fails, return the published count, first failing index and code, leave already-published files alone, discard remaining staging and do not change the clipboard.
   - Allow one active batch per direction per connection and two per host, each bounded by 64 files and 64 MiB. Keep ordinary handle limits and staging/quota accounting. Report one status-registry operation per batch. Stop, revoke, generation fence, supersession and disconnect release pins and staging.
   - Attempt clipboard-file operations only after the corresponding files feature is negotiated. An older feature-capable host rejects the unknown operation at operation scope; the viewer then quietly disables clipboard files for the connection. Linux file clipboard remains unavailable until a Linux native clipboard backend lands; W3.5 does not add X11 or Wayland backends.


### 2.8 Interactive PTY service
`HostPty` allows one terminal per owner and two per host. It owns operation state (`starting → running → closing → closed`, or `failed`), process ownership, a 64 KiB input queue, a 256 KiB output ring with absolute cursors, and a bounded VT screen.
- Use a terminal parser such as **libvterm** on the host for snapshots and in the client for rendering, with a shared parser profile. Terminal strings are inert.
- Disable OSC clipboard, hyperlink activation, title changes outside the pane, device/file access, and host-side terminal replies other than those required by the supported emulation. Document supported terminal behavior, including alternate screen and UTF-8. No implicit GUI clipboard bridge.
- Focused terminal keys do not go through `viewer_input.c`; F1/Escape keep their existing overlay escape function.
- The viewer gets an explicit **Open terminal** action with a confirmation that the session grants command execution. It uses PTY DATA for input/output and COMMAND for resize, interrupt and close.

**Account and cleanup.** The shell runs as the desktop user, on any desktop where the owner enabled it (owner decision 1). Granting `shell` means trusting that principal with everything the desktop user can do, regardless of the `files-*` grants. The Access page says so ("this grant runs arbitrary commands as you"), as the md-uf86 design does for broad launch entries.
- The per-platform mechanisms below exist for **process cleanup and resource hygiene**, not as a security boundary: closing or revoking a terminal must not leave its process tree running.
- Never run with more privilege than the host itself: no root, SYSTEM or elevated token unless the host already runs that way (which existing startup refuses).
- The shell executable defaults to the user's login shell (`$SHELL`, or PowerShell/`cmd.exe` on Windows); the policy file may override it and its working directory. The agent never supplies the executable; once the shell runs it can of course run anything.
- Remove inherited host descriptors/handles (the bound TLS socket, management socket, signer pipes, credential handles) and host-specific credentials from the child environment.

| Platform | Backend |
|---|---|
| **Linux** | A prestarted, dedicated single-thread launcher using `posix_openpt` and controlling-terminal setup; `forkpty` only inside such a launcher with equivalent descriptor and process-group control. Reuse no GUI-launch helper that cannot guarantee those properties. Place the shell in a systemd user transient scope (or a delegated cgroup) so the whole tree can be killed and an empty group observed; where neither is available, fall back to process-group cleanup and report the reduced guarantee in feature status. Resize with `TIOCSWINSZ`; keep process status and PTY EOF separate. |
| **Windows** | On the qualified ARM64 toolchain, ConPTY with explicit handle inheritance, independent read/write pipe ownership, and suspended start into a non-breakaway, kill-on-close Job before resume. Use `ResizePseudoConsole`; keep draining output while ConPTY teardown runs on a different owner, with bounded supervision. Output is rendered VT, not byte-exact subprocess stdout. Unsupported APIs, unavailable Jobs, or elevated/session-0 contexts disable the feature. |
| **macOS** | The single-thread POSIX launcher with PTY process-group cleanup. This handles every descendant that stays in the session; a process that deliberately detaches (`setsid`, daemonizing, `launchctl`) can outlive the terminal. That limit is documented and accepted. Children do not inherit the host's Screen Recording or Accessibility grants unless TCC attributes them to the host; verify attribution during W5.4 and document the result. |

**Teardown** starts on close, EOF or relevant revocation, kick, lock, idle/absolute deadline, host stop, or output-backpressure expiry. Fence input/output immediately on cancellation or revocation; process cleanup needs no grant. Request graceful terminal shutdown, then force the Job/scope/process group after 2 s; do not mark the slot reusable until cleanup reports completion. If cleanup fails, stop offering shell and mark the host as needing local intervention.

**Audit, no recording.** No transcript recording (owner decision 2). Audit start/refusal, owner/transport, stop reason, exit, byte counts and cleanup outcome — never terminal contents or commands.

### 2.9 Local visibility, safety and packaging

**Visibility and safety.**
- Expose `disabled`, `needs_interaction`, `ready`, `active` and `failed` as host-local feature status in management, with owner, direction and operation ID while active.
- An armed capture path requires a persistent locally visible indicator and a local **Stop** for the duration of capture — not merely an MCP log message. GTK/AppKit render management state; for platforms or launches without a Manager, use the host's locally attached status/stop interface.
- **Do not offer attended sensitive capture from a background invocation that has no qualified local indicator/stop path.** Remote calls never dismiss OS prompts.
- Capture can disclose notifications, revealed passwords and unrelated windows; system audio can disclose unrelated applications. File names, screens and terminal output are untrusted inputs, including as prompts to agents (prompt injection).
- Logs contain operation IDs, status, counts and scope classes — never pixels, audio, paths, file data or terminal text.
- Grant loss discards unpublished bytes and clears viewer media buffers. It cannot erase files already saved or data already disclosed.

**Packaging.**
| Artifact | Decision |
|---|---|
| **Debian / RPM / AUR** | Add build and runtime closure for libpng, libopus, libogg, libswresample and libvterm as applicable, with distro-native dependencies (Debian `libpng-dev`, `libopus-dev`, `libogg-dev`, `libswresample-dev`, `libvterm-dev`; pkg-config requirements in RPM; AUR runtime dependencies matched to its actual native tree). Reuse the existing PipeWire development dependency. Keep POSIX PTY linkage conditional on the toolchain's actual `libutil` requirement. |
| **OCI** | Build with desktop capabilities disabled unless the profile has separately qualified capture/session/indicator, filesystem and supervisor boundaries. Do not grant devices, privileged operation, user-bus mounts or host filesystem access to make smoke tests pass. Existing MCP operations are retained. |
| **Flatpak Client and Manager** | Stage decoder/playback and terminal dependencies for the bundled client, not host PNG/audio capture or the PTY launcher. Add `--socket=pulseaudio` specifically for SDL playback; document its wider OS permission and that the product never opens audio input. Use document/file-chooser portals and sandbox-private staging; no `--filesystem=home`, host filesystem, or new host IPC grant. Validate portal-backed drag-and-drop; if the compositor does not deliver an accessible document, direct users to the picker. |
| **AppImage** | Add viewer dependencies to the measured DSO closure and notices; qualify SDL playback and the picker with the bundled loader on target distributions. No host, shell launcher or encoder in the image. |
| **macOS app / cask** | Add pinned libpng/libopus/libogg/libvterm and the audio-resampling closure to the dependency build and per-app inventory; keep the macOS 13.0 ARM64 floor. `Metadesk.app` carries host dependencies; the Manager app carries only its client-side closure. No Vision, no Tesseract. Qualify signed host capture/recording and helper lifecycle; neither the cask nor the LaunchAgent auto-arms capabilities. |
| **Windows ARM64 MSI** | Add pinned CLANGARM64 library/runtime entries and verify recursive ARM64 imports, system WASAPI/ConPTY availability and native picker support. Stage any required helper through the existing hashed PE inventory and harvest. Keep per-user MSI identity, features, signing, and no automatic task/firewall changes. No WinRT OCR, no MSIX identity, no x64 claim. |

For redistributed dependencies, use exact package/source pins, upstream licence and copyright texts, and applicable corresponding-source offers, including the actual libswresample profile. Record per-artifact closure differences and regenerate notices and SBOMs. Keep host-only dependencies off client-only targets; add audio components without changing the verified H.264 encoder inventory or relying on runtime downloads.

## 3. File-by-file impact
Before landing each slice, verify exact target names and all call sites with a repository search. Paths below were checked on 2026-12-24 unless marked **new**; verify them again before landing, since the tree moves.

| Files | Planned change and dependency |
|---|---|
| `src/host/main.c`; **new** `src/host/host_services.{h,c}`, `src/host/capture_owner.{h,c}` | Extract capture ownership, preserving existing `host_start_capture()`/`host_cache_frame()` behavior where compatible; compose MCP and stream lifecycles; add startup policy and writer arbitration. Keep `capture_sync.c` video-specific. Land the ownership seam with old behavior first; enable co-hosting after lifecycle tests. |
| `src/core/input.c`, `src/core/mcp_tools.{h,c}` | Remove action-tier screenshot behavior; add contextual capability tools and schemas via the provider table. `md_mcp_register_tools()` keeps its signature; `MdMcpToolCtx` is extended. |
| `src/core/mcp_bridge.{h,c}`, `mcp_server.{h,c}`, `mcp_http.{h,c}`, `mcp_stdio.{h,c}`, `mcp_resources.c` | Add provider and caller context; preserve old handlers; use authorized response ownership and bounded writes for new handlers; report effective caps in `session-info`. |
| `src/host/host_mcp.h`, `src/host/mcp_nostr_acl.c` | Extend the grant projection and reusable live adapter, including local deny and ordered invalidation. `src/host/mcp_proxy.c` needs no production change if real response-bound and binary-content tests pass. |
| `src/core/session.{h,c}`, `host_access.{h,c}`, `nostr.c`, `managed_store.c`, `management_ipc.{h,c}`; `src/host/access_cli.c` | Extend signaling, access mask, exact validation, policy grammar/canonical buffers, and local status/stop commands. Before adding the feature field, search for fixed token tables, mask enumerations (including the current subset table), bounded strings (e.g. `md_caps_to_strings(..., max_out)`, `session.h:296`), grants printed by the CLI, and all public model consumers; update the complete set in the same vocabulary landing. No new relay subscription, event or publish protocol. |
| `src/core/packet.h`, `stream.c`; **new** `src/core/feature_wire.{h,c}` | Register the type and its early size bound; expose pure envelope/payload validation, typed feature/kind enums, offset and credit helpers. `packet.c` and base framing signatures are unchanged. Implement stream admission/dispatch in `main.c` and the viewer only after shared vectors pass. |
| `src/core/capture.{h,c}`; **new** `src/host/host_screenshot.{h,c}` | Add the pure checked crop and the host-private PNG worker. Capture metadata lives on the owner; no native buffer pointers are added to `MdFrame`. |
| `src/core/capture_screencapturekit.m`; **new** `src/host/host_audio.{h,c}`, `audio_pipewire.c`, `audio_wasapi.cpp`; **new** `src/client/audio_playback.{h,c}` | Optional timestamped SCK PCM output on the existing stream; Linux/Windows sibling readers; common normalization and codecs; SDL output. Keep `capture_pipewire.c` and `capture_dxgi.cpp` screen paths unchanged unless qualification finds a required failure-signal hook. |
| **New** `src/host/host_files.{h,c}`, `file_root_posix.c`, `file_root_win32.c`; **new** `src/client/file_actions.{h,c}` and platform picker adapters | Root ownership and staging; viewer send/receive, platform pickers, private spool and save. Reuse platform private-file validation primitives only where their contracts match. |
| **New** `src/host/host_pty.{h,c}`, `pty_launcher_posix.c`, `pty_conpty.cpp`; **new** `src/client/terminal_view.{h,cpp}` | PTY operations, launcher IPC/process cleanup and VT screen. Build/install the POSIX helper on every platform where shell is built. |
| `src/client/main.c`, `render.{h,c}`, `ui.{h,cpp}`, `viewer_input.c` | Feature request controls, writer/dispatcher, SDL drop routing and audio lifetime, F1 feature views. `MdOverlayStats` gains borrowed read-only feature state; UI commands are consumed on the UI thread. Clear per-connection feature state in the existing reset path. Add `viewer_input.c` coverage for terminal focus and held-key release; change forwarding only if the existing overlay capture hook cannot enforce this. |
| `src/manager/{host-client.c,access-page.c}`, `src/macos_manager/{access_model.m,access_page.m}` | Extend canonical labels, unchecked review controls, operation metadata and Stop commands. Keep the `MdManagerHost`/`MDHostLink` public lifecycle interfaces; publish additive snapshot fields and ignore absent fields from older hosts. |
| `meson.build`, `meson_options.txt`, `THIRD_PARTY_NOTICES.md` | Per-feature build options and target-private dependencies, helper install rules and test targets. An explicitly enabled but missing dependency fails configuration; optional unsupported builds omit grants and **never register stub tools**. |
| `packaging/linux/debian/build-packages.txt`, `packaging/linux/rpm/metadesk.spec`, `packaging/linux/aur/PKGBUILD`, `packaging/linux/{build.sh,produce.py,Containerfile.producer}` | Native dependencies, profile selection and staging; unqualified OCI capability support stays disabled. Verify producer/manifests against actually staged dependencies. |
| `packaging/flatpak/{org.metadesk.Client.json,org.metadesk.Manager.json,modules.json,build-product.sh,finish-args.md,README.md}`, `packaging/appimage/{assemble.py,README.md}` | Frontend dependency and permission changes and installed feature checks; preserve the client-only closure. |
| `packaging/macos/{deps.lock.json,build-deps.py,build-app.sh,README.md}`, `packaging/windows/{build-arm64.sh,stage.py,runtime-licenses.json,README.md}` | Build pins, staging, profile gates and closure tests. `Metadesk.wxs` and `build-msi.ps1` keep existing feature and identity authoring; use their verified payload path. |
| `docs/{AGENT_API.md,access.md,mcp-auth.md,stream-binding.md,metadesk-spec.md,host-management.md,host-lifecycle.md}` and this plan | Corrected screenshot semantics, tool and wire contracts and limits, new grant grammar, local management, rollback and release gates. Cross-reference md-186e and md-uf86; **no rewrite of md-uf86**. |

## 4. Risks and migration
- **Policy rollback.** No store migration for old entries and no persistent handle recovery. New tokens in private v1 records change old-reader behavior (an old reader denies the principal entirely), even though old streams still negotiate. Release notes must give the upgrade-before-grant and strip-before-rollback procedure. Untouched legacy defaults are preserved.
- **Screenshot behavior break.** Callers that relied on the old tool returning accessibility text must switch to tree tools; callers that expected an image now receive one only after explicit opt-in and result collection. Announce the change rather than keeping two meanings of `metadesk_screenshot`.
- **Biggest qualification risks:** mixed-generation pixels on lock/restart; macOS audio TCC and terminal descendant cleanup; Linux local consent/indicator and sandboxed picker behavior; Windows filesystem and ConPTY semantics; combined-mode cancellation with MCP transport writes in flight. A failed gate disables the affected feature on that platform/profile, never the controls that gate it.
- **Protocol hazard.** Unknown capability tokens currently reject whole requests (`src/core/session.c:202-233`). Any mistake that puts a new token into a legacy array breaks old peers; W1.5 cross-version tests are the guard.
- **Shell on personal desktops.** A granted shell is full control as the desktop user (owner decision 1). The safeguards are the local policy opt-in, the per-principal grant, the Access-page warning, revocation and audit; there is no sandbox. A compromised or misbehaving granted agent can do anything the user can.
- **Clipboard file copies.** Host → viewer clipboard offers bypass read roots by design (§2.7 item 6); `files-read` plus clipboard plus `input` exposes every file the user can read.

## 5. Implementation order and verification

| Phase | Work items | Proof required before enabling |
|---|---|---|
| **0 — md-kdk8 pixel path** | W0.1 capture ownership/cache seam **L**; W0.2 pure crop and bounded PNG **M**; W0.3 remove false success, correct docs/tests **S**. | Existing video and input geometry unchanged. Synthetic padded/unaligned frames, channel order, checked arithmetic, damage-idle cache, unsupported formats, size cap and stale generation. Live Retina/negative origin, rotated/mixed-DPI DXGI, and portal source-relative crop. Verify that denial never acquires pixels on behalf of a call. |
| **1 — Shared runtime and grants** | W1.3a vocabulary/policy/IPC masks **M** (first, no dependencies); W0.4 standalone-MCP capture owner **M**; W1.2 contextual MCP dispatch and auth **L**; W1.1 co-host startup/shutdown **L**; W1.3b local status/stop **M**; W1.4 binary extension and third queue **L**; W1.5 compatibility and policy regression tests **M**. | `test_session.c`: old/new request/accept/ACK/grant revisions, feature-bearing grant round trip, five-field grants unchanged. Management IPC: subset check, formatter bounds, older-Manager edit refusal. `test_host_binding.c`: bind/revoke, staged local deny and regrant races; old binary cross-pairs with existing grants and with new private records. `test_packet.c`: fixed LE vectors. `test_stream.c`: size-before-allocation, unknown-type liveness, credit, cancellation, blocked receiver, uninterrupted control/video. Fuzz feature envelope + command parsing and stateful offset/credit transitions independently. Validate old-field tolerance before enabling default negotiation. |
| **2 — Ship screenshot** | W2.1a MCP adapter **M** (closes md-kdk8; can ship once W0.2, W0.4, W1.2 and W1.3a land, before W1.1/W1.4); W2.1b viewer adapter **M**; W2.2 native/portal save seam **M**; W2.3 packaging/installed checks **M**. | `test_mcp.c` verifies real PNG content, no input dependency, geometry and errors, authorized stdio and live NIP-98, denied legacy HTTP callers, and foreign handles. `test_mcp_http.c` / `test_mcp_proxy.py` exercise near-cap image results through the real proxy, the signed remote path, and revocation with late completions. Save tests prove no incomplete final file on disconnect. **md-9in9** stays deferred. |
| **3 — Files** | W3.1 root/staging service and POSIX backend **L**; W3.2 Windows backend **L**; W3.3 MCP/viewer/stream/picker adapters **L**; W3.4 package and security regression suite **M**; W3.5 clipboard file copies **L**. | Real temporary roots and deterministic race barriers: denied traversal; link/reparse/hard-link rejection; root replacement; denied overwrite; quota/error after staging; retries, offsets, EOF; no auto-open; cancellation around publish. Malformed/oversized base64 and chunks; integrity receipts; byte equality on installed upload/download; concurrent video and clipboard use. Fuzz path and chunk validators: no malformed transfer may write outside its authorized destination. |
| **4 — Audio** | W4.1 common PCM/codec/clip service **L**; W4.2 PipeWire **M**; W4.3 SCK **M**; W4.4 WASAPI **M**; W4.5 SDL/A/V scheduling **L**; W4.6 dependency and installed qualification **L**. | Unit vectors for layout conversion, resampling, timestamp discontinuity, clipping, WAV sample count, Ogg pre-skip/EOS and decoder PLC. Synthetic click/flash fixture: on a clean local route require **p95 live latency ≤250 ms** and **p95 absolute A/V skew ≤100 ms**; record the distributions and verify no growth under congestion. Live record/play on the intended endpoint; verify no microphone capture; exercise pause, lock, endpoint change and revoke; confirm video survives an audio-only failure. |
| **5 — Shell** | W5.1 service/API/VT **L**; W5.2 POSIX launcher/Linux cleanup scope **L**; W5.3 ConPTY/Job **L**; W5.4 macOS PTY backend **M**; W5.5 viewer pane **M**; W5.6 audit, packaging and cleanup qualification **L**. | Benign deterministic TUI fixture: screen/cursor, alternate buffer, UTF-8, resize and interrupt. Ownership, partial writes, flow control, exit/EOF ordering, stale IDs, no clipboard side effects. Prove descendant cleanup and no host-handle inheritance on close, revoke, host loss and backpressure (macOS: cooperative descendants). Deny elevated and wrong-session starts. |

**Cross-cutting verification.**
- Use event barriers and injected clock deadlines, never sleep-based success conditions.
- Every feature release tests denied, allowed and mid-operation-revoked paths on **stdio, HTTP via `mcp-proxy`, and the bound stream** as applicable, including a real remote FIPS run; loopback fixtures do not qualify FIPS.
- Test mixed workloads in one co-host process: one viewer, multiple principals, capture shared once, bounded workers, operation data never crossing principals, normal reconnect without handle adoption.
- Run full Meson suites and installed deb/RPM/AUR, OCI-disabled, both Flatpaks, AppImage, macOS app/cask and Windows ARM64 MSI checks against actually staged binaries and permissions. Record unavailable live lanes as explicit skips, not passes.

## 6. Open questions
All ten owner questions raised by this plan and its critique were answered on 2026-12-24; the decisions are recorded under **Owner decisions** at the top and applied throughout. Items still to verify during implementation (not owner decisions):
- Whether old private-policy `v1:` readers ignore a separate optional features field (W1.3a). This decides whether the upgrade-before-grant rollback rule is still needed.
- Whether TCC attributes a PTY child's screen or accessibility use to the host on macOS (W5.4).
- libswresample vs speexdsp performance on the ARM64 targets (W4.1).
- Whether the md-uf86 launch catalogue should gain an arbitrary-argv mode now that the owner has said arbitrary host control is in scope (md-ga50).

## Appendix A — Background evidence
Curated Phase 2 findings (2026-12-24). External links were gathered by research agents and not re-fetched.

### A.1 Starting point
- None of the four works today. `metadesk_screenshot` is advertised over MCP but `src/core/input.c:593-594` returns 0, and the tool returns accessibility text. `MD_PKT_SCREENSHOT = 0x05` (`src/core/packet.h:28`) has no production sender or receiver. No audio, file or PTY code exists. See `docs/investigations/agent-capabilities-screenshot-audio-files-tty-2026-12-23.md`.
- Pixel-path constraints: `docs/investigations/embedded-ocr-feasibility-2026-12-24.md` (Investigator Findings) — `MdFrame` contract `capture.h:31-64`; CPU BGRA/BGRx on all backends (`capture_pipewire.c:1026`, `capture_screencapturekit.m:356`, DXGI staging); `md_capture_get_output_rect` set only by SCK/DXGI (`capture.c:382-388`); no crop helper (`md_capture_scale_frame` is downscale-only, `capture.c:324-375`); no still encoder.
- Beads: **md-kdk8** (P1, screenshot false success), **md-9in9** (P4, OCR optional after the image tool ships), **md-186e** (P3, files-permission research — folded in here), **md-uf86** (P1, app launch; design-only — no `MD_CAP_LAUNCH`, catalogue or `metadesk_launch*` in `src/`).

### A.2 Host process model
- MCP and stream modes are mutually exclusive (`src/host/main.c:2319-2343`); `--managed` rejects MCP. MCP mode (`main.c:1740-1804`, `mcp_bridge.c:105-113`) owns a11y and optional input; stream mode (`main.c:2791,2911-2954,2994-3000,3054-3058`) owns capture, encoder, a11y, input, agent; clipboard is per connection.
- One viewer at a time, sequentially (`main.c:2994-3027,3247-3275`).
- Threads: capture/encode worker owns steady-state `md_capture_get_frame` (`main.c:688-703,837-864,884-908,2967-2973`); writer drains `HostSendQueue` — 32 control, 3 video, 16 MiB per queue; video overflow drops until keyframe, control overflow closes (`main.c:73-95,220-254,298-308,341-345`); main loop polls clipboard and receives with a 10 ms timeout (`main.c:3119-3161`).
- Grants: bound `granted_caps` vs live `MdHostAccess` (`stream.c:1405-1407,1451`; `host_access.c:374-398,429-446`; `main.c:210-218,1339-1358`).
- Lifecycle patterns: management IPC (`management_ipc.c:609-685,853-919`; `main.c:2669-2673,2724-2732,3314-3318`), session log (`session_log.c:142-215`; `main.c:2545-2561,2665-2667,2731-2740,3317-3325`), capture sync (`host/capture_sync.c:18-54,130-169`).
- Spawn precedent: `managed_launch_spawn_macos.c:23-94` (stdio → `/dev/null`, FD 3, no process group; reaped via `hosts_launch.m:76-95,165-175`); GTK `src/manager/launch.c:66-91` (GSubprocess). No production Windows spawn helper.

### A.3 Session stream protocol
- Header (`packet.h:16-48`, `packet.c:35-59`): `version:u8, type:u8, flags:u16, payload_len:u32, sequence:u32, timestamp_ms:u32`; only `flags` reserved; no channel ID or correlation; sequence caller-supplied (host writer shares one counter, `main.c:276-303`).
- Limits (`packet.h:23-38`; `stream.c:1140-1147,1320-1332,1416-1427`): 16 MiB general; 8 KiB SESSION_CONTROL/STATE/INFO-on-bind; 64 KiB CLIPBOARD; no fragmentation.
- Clipboard precedent `ecad4dc`: `session.h:34`; `session.c:354-355,415-416,576-577`; `client/main.c:584,700-702,859,2382-2392,2507-2510`; `host/main.c:1147,1344-1364,1830-1840,3055-3056,3127-3134`. Off in default grants; host CLI default `both` (`docs/access.md:381-408,420-423`; `host/main.c:1640,2074,2574`).
- No version negotiation (`session.c:126-174,399-406,461-480`); non-v1 header closes (`stream.c:1320-1332,1376-1383`); unknown capability tokens reject (`session.c:202-233,507-512,680-683`); unknown packet types ignored without renewing liveness (`stream.c:1292-1339,1418-1423`).
- Transport: TCP or TCP over FIPS (`stream.c:935-956,1112-1135`; `fips_embed.c:642-679`); 2 s write-stall close (`stream.c:352-410,1140-1224`); 6 s receive watchdog plus whole-frame budget (`session.h:44-48`; `stream.c:1227-1253,1292-1363`); policy-based quality (`quality.c:7-30,74-90`).
- Pinned TLS 1.3 with one-use bind token (`stream.c:236-255,593-670,1086-1103,1410-1456`).
- Tests: `test_stream.c`, `test_packet.c:72-80`, `test_session.c:358-375`, `test_host_binding.c:2036-2078,2233-2245,2380-2431`; no fuzz target. Spec §3 requires a version bump for breaking changes (`metadesk-spec.md:261-314,367-464`).
- Future Android/browser clients would need any new packets (`docs/plans/android-web-clients-investigation-2026-12-18.md:25,43-46,249-298`).

### A.4 MCP server
- Handlers: synchronous, cJSON content array, caps but no identity (`mcp_server.h:35-56`; `mcp_server.c:231-277`; `mcp_http.c:563-580,897-900`).
- `dispatch_mu` serializes parse/route/handler/response write (`mcp_server.c:64-74,403-427`).
- Notifications: server-wide subscriptions; no per-session tool targeting; no `Mcp-Session-Id` (`mcp_server.c:339-394,550-594`; `mcp_http.c:229-239,924-968,1108-1165`).
- Size: 1 MiB inbound (`mcp_stdio.c:125-144`; `mcp_http.c:43,794-812`) → ~768 KiB raw upload; proxy 1 MiB request / 8 MiB response (`mcp_proxy.c:55-56,213,402`) → ~6 MiB raw download.
- Caller classes: stdio, credential-less loopback, bearer, static npub → `MD_MCP_CALLER_ALL_CAPS` (`mcp_server.h:64`; `mcp_server.c:430-435`; `mcp_http.c:495-546,549-574`); live allowlist → real caps, `agent` + optional `input` only (`mcp_nostr_acl.c:143-153`).
- Host availability: `required_caps` plus input readiness (`mcp_tools.c:295-300,594-616`; `host/main.c:1753-1763,2233-2234`).
- Remote MCP over FIPS is a validated deployment (`docs/AGENT_API.md:8-13`; `host/main.c:1628-1639,2235-2240,2263-2289`; `docs/mcp-auth.md:304-324`; `deploy/containers/reference/mesh-validation.md:35-46,221-228`).
- Test fixtures: `tests/test_mcp.c:58-125,209-280,622-889,1400-1525,1956-2032`.

### A.5 Viewer and managers
- SDL2 ≥ 2.28 (`meson.build:489`); Windows uses `sdl2-compat` on SDL3 (`packaging/windows/README.md:87-91`). `SDL_INIT_VIDEO` only (`render.c:310-350`); single event pump (`client/main.c:2250,2423`); no `SDL_DROPFILE` handler; input via `viewer_input.c:58-123`.
- ImGui overlay `ui.cpp:90-148,274-428`; no toasts, progress, consent, save or terminal pane. No audio anywhere.
- Managers: GTK `access-page.c:176-207,302-342`, `host-client.c:96-104`; AppKit `access_page.m:35-51,310-338,574-581,719-739`, `access_model.m:104-114`. `docs/access.md:381-405` lists only five grants.
- Write locations: `accounts.c:279-292,371-372`; `win_private.c:140-142`; `encode_openh264_fetch.c:140-143,250-256`. No Downloads destination.
- Flatpak finish-args: no filesystem, PulseAudio or PipeWire access (`packaging/flatpak/finish-args.md:3-22`).

### A.6 Encoders
- No still or audio encoder in the host; packaged FFmpeg is H.264 only (`packaging/ffmpeg/build-minimal-lgpl.sh:46-50`, `profile-encoders.sh:16-24`). macOS host links AppKit (`meson.build:425-428`); the macOS manager encodes PNG via ImageIO (`snapshot_pages.m:142-148`).

### A.7 External research
**MCP (`2026-07-28`, current):**
- Tool results mix `text`, `image`, `audio`, `resource_link`, `resource`; image/audio blocks are `{"type", "data": <base64>, "mimeType"}` with free-string MIME types; `structuredContent` is a sibling. `resource_link` defers retrieval; `resources/read` still returns base64; no byte ranges. <https://modelcontextprotocol.io/specification/2026-07-28/server/tools>, <https://modelcontextprotocol.io/specification/2026-07-28/schema>
- Stateless across calls; Streamable HTTP dropped `Mcp-Session-Id` and SSE replay; `subscriptions/listen` replaces GET notifications and `resources/subscribe`; older methods still matter. <https://modelcontextprotocol.io/specification/2026-07-28/changelog>
- Progress optional; cancellation via `notifications/cancelled` (stdio) or closing the SSE response (HTTP); Tasks is a Beta extension; elicitation form/URL modes with `input_required` + retry; sampling deprecated; client support partial. <https://tasks.extensions.modelcontextprotocol.io/specification/2026-07-28/tasks>, <https://modelcontextprotocol.io/specification/2026-07-28/client/elicitation>
- No core upload. Experimental Files extension not portable; Anthropic's connector file transfer excludes custom servers. <https://github.com/modelcontextprotocol/experimental-ext-file-uploads/blob/main/specification/draft/file-uploads.md>
- Roots: informational, deprecated, client-filesystem only. Annotations are advisory.
- Terminal prior art: open → send → read/bounded-wait → close with opaque handles, offsets and screen snapshots (SSH Terminal MCP, tmux-mcp, Desktop Commander). Filesystem reference server: configured allowed directories, whole-file base64 media reads.

**Audio:**
- Linux: no portal grants desktop audio (ScreenCast v6 video-only; <https://github.com/flatpak/xdg-desktop-portal/pull/1993> open). PipeWire stream on the sink with `stream.capture.sink=true` + `target.object`, or the sink monitor via pipewire-pulse. No standard consent prompt.
- macOS 13: `capturesAudio`, `excludesCurrentProcessAudio`, `SCStreamOutputTypeAudio`; linear PCM, inspect ASBD; same Screen & System Audio Recording TCC. Microphone needs macOS 15 `captureMicrophone` and separate authorization. <https://developer.apple.com/documentation/screencapturekit/scstreamconfiguration/capturesaudio>
- Windows: WASAPI endpoint loopback (event-driven from 1703; parse `GetMixFormat`); process loopback needs build 20348 and `audioclientactivationparams.h`, not listed in pinned MSYS2 CLANGARM64 headers `14.0.0.r777.g38da246f8-2`; endpoint loopback can capture cross-session audio; no consent prompt. <https://learn.microsoft.com/en-us/windows/win32/coreaudio/loopback-recording>
- Opus: libopus BSD-3; 20 ms / 960 samples, `OPUS_APPLICATION_AUDIO`, ~96 kbit/s; packaged everywhere incl. MSYS2 1.6.1-2. Clips: Ogg Opus per RFC 7845 with WAV fallback. <https://www.rfc-editor.org/rfc/rfc7845>
- SDL2: `SDL_OpenAudioDevice` + `SDL_QueueAudio` (≥2.0.4); own bounded jitter buffer (40–80 ms start); PLC; common clock; drop late video. <https://wiki.libsdl.org/SDL2/SDL_QueueAudio>

**PTY:**
- POSIX: `posix_openpt`/`grantpt`/`unlockpt` or `forkpty` (glibc `<pty.h>`, `-lutil` before 2.34; macOS `<util.h>`); `setsid` + `TIOCSCTTY`; `TIOCSWINSZ`; SIGHUP doesn't reliably kill detached descendants; keep post-fork minimal in a multithreaded host. <https://man7.org/linux/man-pages/man3/openpty.3.html>
- ConPTY: 1809/17763; `STARTUPINFOEX` + `PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE`; drain pipes independently; `ClosePseudoConsole` can block before 24H2/26100; VT re-rendered; MinGW-w64 declares it for `NTDDI_WIN10_RS5`, unverified on the pinned toolchain. <https://learn.microsoft.com/windows/console/creating-a-pseudoconsole-session>
- Precedent: RustDesk Terminal is a separate role; Teleport binds OS logins and records sessions; VS Code Remote runs under the remote login. <https://goteleport.com/docs/reference/architecture/session-recording/>

## References
- `docs/investigations/agent-capabilities-screenshot-audio-files-tty-2026-12-23.md`
- `docs/investigations/embedded-ocr-feasibility-2026-12-24.md`
- `docs/designs/agent-app-launch-2026-12-22.md` (md-uf86; owner decisions 687-692; shell/arbitrary-command rejection 261-267, 309-318, 416-419; grant model 66-75, 224-242)
- `docs/metadesk-spec.md` §1.3 non-goals (36-42), §3 protocol (261-464), Phase 3 milestones (832-838), screenshot fallback (953-955, 1003-1005)
- `docs/access.md`, `docs/AGENT_API.md`, `docs/mcp-auth.md`, `docs/stream-binding.md`, `docs/host-management.md`, `docs/host-lifecycle.md`
- `docs/plans/management-ux-2026-11-14.md:608,822,860` (access matrix: screenshots = `AGENT` + `VIDEO`); `docs/reviews/management-ux-plan-critique-2026-11-14.md:42`; `docs/reviews/slop-audit-mcp.md:295` (malformed regions fall back to full screen); `docs/reviews/slop-audit-media.md:484-485`
- Beads: md-kdk8, md-9in9, md-186e, md-uf86
