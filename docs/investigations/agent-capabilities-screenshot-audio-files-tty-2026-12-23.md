# Investigation: Beyond the accessibility tree — can agents take screenshots, record audio, transfer files, or open a TTY via metadesk?

> **Out of date.** This describes the product on 2026-12-23. Screenshots, audio,
> file transfer (`files-read`, `files-write`) and an interactive shell (`shell`)
> have since shipped as granted features: see [AGENT_API.md](../AGENT_API.md),
> [access.md](../access.md) and [host-pty.md](../host-pty.md). Arbitrary host
> control, including running commands and moving files, is the purpose of the
> app, not something it rules out.

## Summary
**No to all four.** Over MCP, metadesk gives agents the accessibility tree (five read tools, two text resources) and input actions (nine action tools) — nothing else that works. There is no audio capture, no file transfer in either direction, and no TTY/PTY/shell/exec, on MCP or anywhere else in the product. Screenshots are the one misleading case: `metadesk_screenshot` is advertised and callable, but it captures nothing — `src/core/input.c:593-594` is a success no-op, and a successful call returns accessibility tree/delta **text** with no `isError`. The docs (`docs/AGENT_API.md:55,172,236-237`, `docs/metadesk-spec.md:955`) promise a vision fallback that does not exist.

Adjacent features that are real but are not these capabilities: a host-local `metadesk-host capture-frame OUTPUT.raw` diagnostic (raw pixels to local disk), the H.264 video stream to the human viewer, and bidirectional clipboard sync of UTF-8 text (≤64 KiB) between host and viewer. None is reachable from MCP.

Follow-up tracked as **md-kdk8** (screenshot tool reports success without capturing).

## Question Under Test
> The metadesk app provides an accessibility tree to agents via an MCP, but does it also let them take screenshots, record audio or send and receive files? What about opening a TTY?

Four capabilities to classify, each on two axes:
1. **Exposed to agents via MCP** (a tool/resource an agent can call), versus
2. **Present elsewhere in metadesk** (streaming protocol packet, human client/manager UI, spec only, planned only), versus
3. **Absent.**

| Capability | MCP-exposed? | Present elsewhere? | Status |
|---|---|---|---|
| Screenshots (still image capture of screen/window) | Advertised (`metadesk_screenshot`), **not functional** — returns a11y text | Host-local `capture-frame` CLI (raw pixels to disk); live H.264 to human viewer; `MD_PKT_SCREENSHOT` defined but no production sender/receiver | **Advertised but broken** |
| Audio recording / audio capture | No | No — spec §1.3 defers audio streaming | **Absent** |
| File send (agent → host) | No | No — clipboard is UTF-8 text only; spec Phase 3 milestone 3.4 | **Planned only** |
| File receive (host → agent) | No | No — same; artifact retrieval `md-186e` is an open research spike | **Planned only** |
| TTY / PTY / shell / command exec | No | No — `md-uf86` app-launch design is unimplemented | **Absent** |

## Symptoms / Initial Observations (Phase 1)
- Prior investigation `docs/investigations/a11y-xml-ingestion-claim-2026-11-13.md` established the a11y path: native backends → `MdA11yNode` → JSON/compact → delivered as `MD_PKT_UI_TREE`/`MD_PKT_UI_TREE_DELTA` stream packets and as MCP JSON-RPC content (`metadesk://ui-tree` resource, text tool results).
- A workspace-wide content search of `metadesk/` for `screenshot|take_screenshot|record_audio|file_transfer|open_tty|pty|openpty|forkpty` returns **133 matches** — so at least some of these concepts appear somewhere (code, spec, docs, or vendored trees). Not yet classified by location or by whether they are reachable from MCP.
- Repo layout: `src/core`, `src/host`, `src/client`, `src/manager`, `src/macos_manager`, `src/manager_shared`, `protocols/`, `docs/` (designs, plans, reviews, testing), `tools/`, `tests/`. Vendored `imgui_vendor/` and `packaging/ffmpeg/` may produce false-positive keyword hits.

## Initial Hypotheses
- H1: MCP exposes only a11y tree + input-action tools; screenshots/audio/files/TTY are not MCP tools.
- H2: Screenshots are exposed via MCP (image content) because the host already captures video frames.
- H3: Audio exists only as a streamed media track for human clients, not an agent-callable "record" tool.
- H4: File transfer exists (or is specified) at the stream-protocol level (packet types / clipboard / drag-drop) but not via MCP — or is only planned.
- H5: TTY/PTY/shell exec is not implemented at all (or only in spec/plans), or exists as a separate channel distinct from MCP.

## Background / Prior Research
_Not needed — question is answerable from the workspace. No external facts gathered._

## Investigator Findings
### Classification (checkout at `eeb527e`)

| Capability | MCP | Elsewhere / overall classification |
|---|---|---|
| Screenshot (still image) | **Advertised via MCP but not functional as a screenshot.** An authorized, successful call returns accessibility text, not pixels. | **Present elsewhere:** host-local raw-frame CLI; human-client live video is separate. Still-image wire packet ID is reserved/recognized and exercised by a transport fixture, not implemented end to end in the product. |
| Audio record/capture | No tool, resource, or grant. | **Specified or planned only** for future audio streaming; audio recording/capture is absent in first-party runtime code. |
| File send (agent → host) | No tool, resource, or grant. | **Specified or planned only** as generic Phase 3 file transfer. The existing wire clipboard sends text, not files. |
| File receive (host → agent) | No tool, resource, or grant. | **Specified or planned only** as generic Phase 3 file transfer, with agent artifact retrieval separately an open research spike. |
| TTY / PTY / shell / command exec | No dedicated surface. | **Absent.** The planned catalogue-based app launcher is distinct. Local lifecycle and test tools can start their own processes; ordinary UI input can interact with a terminal already available on the desktop, not open a PTY channel or provide command output/exit status. |

**Surface checked.** The bridge registers tools and resources in `src/core/mcp_bridge.c:103–145`. The complete tool table is five accessibility reads and nine actions when input is ready (`src/core/mcp_tools.c:539–568,595–616`). The only resources are `metadesk://ui-tree` and `metadesk://session-info` (`src/core/mcp_resources.h:21–22`, `src/core/mcp_resources.c:242–272`). The session grants are `video`, `agent`, `input`, `monitor`, and `clipboard` (`src/core/session.h:28–35`). The host packet switch (`src/host/main.c:1339–1579`) handles clipboard, session control (monitor and quality), ping/pong, action, and raw input; the client receive switch (`src/client/main.c:2413–2601`) handles video, ping/pong, full/delta tree, clipboard, session state and session info. Neither has an audio, files, terminal or still-image case.

### 1. Screenshots

- **Advertised and callable, conditionally.** The description is “Capture a screenshot (region or full screen)” and the sole parameter is optional `region` (four integers); omitting it is valid (`src/core/mcp_tools.c:58–61,205–225,556–557`). Action tools register only when input is ready and require `agent | input`, not `video` (`src/core/mcp_tools.c:595–616`). `tools/list` filters by caller grant and `tools/call` checks grants before the handler (`src/core/mcp_server.c:159–175,219–250`).
- **What the call actually returns, from the code.** `tool_handler` encodes `MdAction` and calls `md_agent_handle_action_mcp_with_guarantee` (`src/core/mcp_tools.c:268–306`). The type maps to `screenshot` (`src/core/action.c:22`). `agent_execute_locked` parses it, checks readiness and calls the generic input executor, not an accessibility click route (`src/core/agent.c:224–247,283–305`). The common branch is exactly `case MD_ACTION_SCREENSHOT: return 0; /* handled at session level */` (`src/core/input.c:593–594`): a **success no-op**, with no platform input vtable call for screenshots. It falls through the normal post-action bookkeeping (action count, settle and tree-cache invalidation; `src/core/agent.c:306–318`). No region crop, frame acquisition or encoder is invoked.
- **Response on success:** the MCP agent calls `agent_render_update_locked`, which returns a JSON accessibility delta if available and small enough, otherwise a full tree if it can walk one. The bridge configures action results as JSON even when the resource uses compact text (`src/core/agent.c:324–351,416–433`; `src/core/mcp_bridge.c:104–113`). The server wraps this as `result.content: [{"type":"text","text":"<serialized tree or delta>"}]`; **`isError` is omitted on success**, with optional desktop-accessibility metadata. There is no image item, MIME/data pair, or file link. The Wayland action guarantee is click-only, so there is no guarantee-only success for screenshot (`src/core/agent.c:237–243`; `src/core/mcp_tools.c:251–263,309–325,575–584`; `src/core/mcp_server.c:247–278`).
- **Responses on failure:** if input was unavailable at registration, no such tool is registered and a direct call gets JSON-RPC `Unknown tool`; if registered but caller grants are missing, the result has `isError: true` and names the missing grant(s) (e.g. `Error: tool 'metadesk_screenshot' requires the 'input' grant, which this MCP principal lacks`). If input is lost after registration, the handler returns `isError: true` with `Error: input capability unavailable`. If execution fails later **or** execution succeeds but no a11y update can be rendered, the null-result branch returns `isError: true` with `Error: input capability unavailable or action execution failed`. A malformed `region` is a tool error (for example, `'region' must be an array of exactly 4 integers [x, y, w, h]`). These are not image-acquisition errors (`src/core/mcp_tools.c:205–225,276–313,595–616`; `src/core/mcp_server.c:181–202,219–242,272–278`).
- **No missing “session level” image step.** Stdio and HTTP host startup explicitly says “MCP mode has no capture pipeline”, supplies fallback dimensions for input, and passes only the a11y/input side into the bridge (`src/host/main.c:1729–1790`). In the streaming host, `MD_PKT_ACTION` invokes `md_agent_action_update` and queues only `MD_PKT_UI_TREE_DELTA` or `MD_PKT_UI_TREE`; the separately produced video is enqueued as `MD_PKT_VIDEO_FRAME` and decoded in the viewer (`src/host/main.c:403,1448–1466`; `src/client/main.c:2415–2443`). The spec’s annotated JPEG example (`docs/metadesk-spec.md:955`) is not this implementation.
- **Exhaustive first-party `MD_PKT_SCREENSHOT` references under `src`, `tests`, `tools`:** `src/core/packet.h:28` defines `0x05`; `src/core/stream.c:1293–1309` counts nonempty packets of this type for liveness, not JPEG validation or application dispatch; `tests/test_fips_embed.c:172–176` sends a synthetic `fill(...)` payload **from the fixture client**, and `tests/test_fips_embed.c:294–300` checks receipt/type/sequence/length/bytes in the fixture host. No production host sender or production client receiver. History corroborates the split: `e30b2e1` introduced the enum name in `packet.h`, `43b86d9` added the MCP tool, `4b153d7` added the fixture usage, and `f5ac0cc` added liveness recognition; scoped Git searches did not show an image sender/receiver removed from the host or client.
- **Actual still capture elsewhere.** `metadesk-host capture-frame OUTPUT.raw [DISPLAY]` dispatches before normal host startup (`src/host/main.c:2010–2013`). The diagnostic starts a local capture backend, gets one frame and writes raw CPU pixels via `fwrite(frame.data, 1, frame.data_size, file)`; it requires an available desktop/backend, permission and a CPU buffer, and starts no listener/session (`src/host/capture_cli.c:1–51`). `tools/capture_frame.c:8–14` and `tools/e2e/matrix.py:152` are diagnostic/harness code; GTK UI snapshot tests (`tests/test_manager_access.c:26–38`, `tests/test_manager_ui.c:119–135`) are not screenshot controls in the Manager. No user-facing still capture/export path was found in the viewer or Managers.
- **Tests distinguish exposure from operation.** `tests/test_mcp.c:686–711,721–747,1487–1511` checks input loss, list membership and grant refusal, not successful image content. `tests/test_action.c:120–133,290–307` checks parse/encode; `tests/test_agent.c:272–301` expects failure without a stream. The FIPS fixture checks transport bytes, not capture or image encoding.

### 2. Audio capture / recording

- The spec explicitly says “Audio streaming (deferred to a later phase)” (`docs/metadesk-spec.md:38–42`). Nothing in the complete MCP, capability or packet inventories above supplies audio input, output, recording or streaming (`src/core/packet.h:23–38`). No first-party backend, client/Manager track, or audio feature test was found.
- PipeWire is genuinely linked on Linux, but the capture stream negotiates `SPA_MEDIA_TYPE_video` (`meson.build:376,399–407`; `src/core/capture_pipewire.c:1187–1217`). macOS registers `SCStreamOutputTypeScreen` and rejects other sample types (`src/core/capture_screencapturekit.m:164–170,621–626`); “System Audio Recording” at line 330 is part of the OS permission label, not an audio path. Windows platform capture links D3D/DXGI, and the viewer initializes `SDL_INIT_VIDEO` (`meson.build:410–449`; `src/client/render.c:310`). The `audio` token in `src/core/a11y_vocab.h:133` is a role spelling, not a capture API. FFmpeg linkage is not a track: the decoder is H.264 (`meson.build:55–56`; `src/core/decode.c:1–17`). No first-party Opus/PCM, WASAPI/CoreAudio capture, SDL audio init or PTY library linkage was found in the product Meson manifests; there is no first-party CMake build (the tracked `CMakeLists.txt` is in an ImGui vendor example). SDK names in `packaging/windows/sources.lock.json:33,41–43,66` describe pinned third-party headers, not runtime wiring.

### 3. File send and receive

- `MD_PKT_CLIPBOARD = 0x23` is a **bound stream**, text only, “<=64 KiB valid UTF-8, no NUL” (`src/core/packet.h:31`; byte limit `src/core/clipboard.h:9`). `md_clipboard_poll` and `md_clipboard_receive` check direction/UTF-8, and receive writes to the native **clipboard**, not a path (`src/core/clipboard.c:16–30,32–50,64–72`). Client → host: `src/client/main.c:2382–2390` sends, `src/host/main.c:1343–1364` receives. Host → client: `src/host/main.c:3128–3134` sends, `src/client/main.c:2507–2511` receives. Grant and negotiated direction matter; the viewer’s `--clipboard` is not an MCP tool (`src/client/main.c:1849–1854`). No file/list-of-files payload, drag-drop file protocol, upload/download RPC or file-returning resource was found. `tests/test_clipboard.c` covers the text limits and grant/directions (`meson.build:1550–1559`), not file transfer.
- Manager file UI does not imply host transfer: the macOS picker scans a local host QR image (`src/macos_manager/hosts_page.m:1161–1175`) or imports a local `metadesk-hosts/1` address book (`:1441–1457`), not a session file. Production Manager and shared code showed no session file-transfer action. The client `--output` flag selects a display ID, not a download path (`src/client/main.c:1842–1848`).
- The spec names “File transfer over FIPS session channel” as contingent Phase 3 milestone 3.4 (`docs/metadesk-spec.md:38–42,832–838`). `bd --readonly show md-186e` returned **OPEN/P3**: written recommendation only for test-output retrieval, possible separately granted `files` access versus VM tooling; explicitly no implementation. The launch design says artifacts have no channel, and owner decision 5 defers them (`docs/designs/agent-app-launch-2026-12-22.md:599–605,674–678,683–694`). This is not an upload design or an existing host-to-agent route.

### 4. TTY / PTY / shell / command execution

- No remote terminal channel, PTY allocator exposed to peers, process execution action, or stdin/stdout/exit-status API was found in the action, packet, MCP, or management dispatchers. Local credential entry uses `termios`/console echo controls on **existing stdin** (`src/host/account_cli.c:58–95`). POSIX `pty.openpty`/`pty.fork` are test harnesses (`tests/access_private_session.py:78–79`, `tests/test_account_cli.py:70`). `CreateProcess` is fixture startup in `tests/test_management_win32.c:43,66–67` and `tools/e2e/windows-fixture.cpp:124`; `execv` is a host lifecycle fixture in `tests/test_mcp.c:2717`; `Popen` is harness supervision (`tools/e2e/observe.py:82`, `tools/e2e/matrix.py:72`); `tools/win/run-interactive.ps1:34–46` is an out-of-band VM helper, not a remote feature of Metadesk.
- Manager launch means **start the local Metadesk video client**, not arbitrary process execution on its host: GTK selects `metadesk-client` (`src/manager/hosts-page.c:725–730`); AppKit starts that client with `--managed-session-fd` via `posix_spawn` and redirects standard descriptors to `/dev/null` (`src/macos_manager/hosts_launch.m:157–178`; `src/core/managed_launch_spawn_macos.c:64–83`). The FD is a private manager/client control channel, not a terminal (`src/client/main.c:2671–2683`). No screenshot, audio, file transfer or terminal facility found in `src/manager_shared` either.
- `bd --readonly show md-uf86` returned **OPEN/P1** (consented app launch/unattended host startup; implementation children also open). The proposed “host-local catalogue with typed parameter slots” is a separate, unimplemented design (`docs/designs/agent-app-launch-2026-12-22.md`). Its owner decisions postdate the issue’s note about awaiting decisions (`:683–694`). Neither the planned `launch` grant nor the proposed tools are in the current registries. Exact `bd --readonly search` queries `screenshot`, `audio`, `file transfer`, `terminal`, `pty` each returned “No issues found matching”; those are query results, not proof that no related issue exists (the two IDs above were checked directly).

### Host and client CLI inventory

| Entry point / parser | Commands and flags in source |
|---|---|
| Host top-level (`src/host/main.c:1991–2025,3339–3347`) | `session`, `requests`, `capture-frame`, `account`, `access`, `mcp-proxy`; standalone `--fetch-openh264`, `--version`, Windows `--managed-stop`. |
| Host child commands | `session list/kick`, `requests list/approve/deny` with `--socket` or `--host-key`, optional `approve … --remember` (`src/core/management_ipc.c:998–1038`). `capture-frame OUTPUT.raw [DISPLAY]` or `--help` (`src/host/capture_cli.c:6–13`). `account list/add/label/remove/pair/bind-role/unbind-role/check-fips-host`, with `--config-dir`, `--help`, `pair --relay`, and `bind-role --secret-stdin` / `--fips-node` (`src/host/account_cli.c:16–32,149–215`). `access list/add/remove/migrate` with `--config-dir`, `--relay` (`src/host/access_cli.c:11–55`). `mcp-proxy URL` with `--key-file`, `--bunker`, `--dbus-signer`, `--socket-signer`, `--no-sse`, `-h/--help` (`src/host/mcp_proxy.c:510–526`). |
| Host normal options (`src/host/main.c:2090–2289`) | `--port`, `--bind`, `--fps`, `--bitrate`, `--no-nvenc`, `--openh264-path`, `--encoder`, `--no-enable-accessibility`, `--managed`, `--publish-session-log`, `--attended`, `--management-socket`, `--no-capture`, `--capture-unattended`, `--capture-forget-on-stall`, `--capture-consent-timeout-ms`, `--capture-output`, `--capture-max-size`, `--npub`, `--fips-control`, `--fips-mode`, `--fips-config`, `--fips-stun`, `--fips-ready-timeout`, `--bunker`, `--dbus-signer`, `--socket-signer`, `--auto-signer`, `--relay`, `--input-backend`, `--input-wayland-display`, `--clipboard`, `--no-input`, `--mcp`, `--mcp-http`, `--mcp-http-bind`, `--mcp-tree-format` (space or `=`), `--mcp-token-file`, `--mcp-allow-file`, `--mcp-allow-host-list`, `--mcp-public-url`, `--mcp-allow-npub`, `-h/--help`. The MCP file flags are local auth configuration, not transfer (`:1764–1781,2257–2262`). |
| `metadesk-client` (`src/client/main.c:1817–1916,2671–2683`) | No public subcommands; `--host` or positional address, `--port`, `--max-size`, `--bitrate`, `--fps`, `--output`, `--clipboard`, `--monitor-control`, `--save-quality`, `--no-display`, `--timeout`, `--fips-control`, `--fips-mode`, `--fips-config`, `--fips-stun`, `--pin`, `--managed`, `--npub`, `--bunker`, `--dbus-signer`, `--socket-signer`, `--auto-signer`, `--relay`, `-h/--help`; private POSIX `--managed-session-fd`. |

### Eliminated hypotheses

- **H1 (no screenshot tool): false as to advertisement.** It is in the action table and can be dispatched. **H2 (returns an image because the host captures video): false.** The no-op can return a successful tree/delta, not a still image. The screenshot wire ID is not wholly unused (fixture send/receive), but it is not a production sender/receiver pair.
- **H3 (a human-client audio track exists): not supported.** The permission wording, accessibility role and multimedia dependencies do not create an audio track.
- **H4 (clipboard or drag/drop is file transfer): false.** The clipboard is bounded UTF-8 text and Manager import is local; Phase 3 and the artifact spike are not implemented transfers.
- **H5 (there is an alternate terminal channel): not supported.** Local console handling, child-process helpers, and desktop key injection are not a managed PTY or command API. The planned app launcher is not a shell design.

### Evidence limits

First-party working-tree inspection of `src`, `tests`, `tools` (including `tools/e2e`), protocol files, build manifests and the relevant spec/design; excluded vendored ImGui/FFmpeg, subprojects and build output from feature searches. Read-only Beads queries and scoped Git history were supplemental. Ran the existing `./build-embed/test_mcp` core fixture: exit 0, **388 checks passed**; it is a pre-existing build not proven to match this checkout, and its loopback/desktop lifecycle cases are fixtures. The successful screenshot result above is derived from current source, **not a live MCP screenshot call**; no current-checkout rebuild, live host/client capture, Manager interaction, cross-platform hardware or permission test, or file/audio/PTY integration run. No claim about capabilities supplied by an external desktop app, VM/SSH tooling or third-party forks.

## Investigation Log

### Phase 1 — Triage
**Hypothesis:** The question is answerable from the workspace; no external facts needed.
**Findings:** Existing convention under `docs/investigations/`; keyword search showed 133 hits to classify. Phase 1.5 skipped.
**Conclusion:** Confirmed.

### Phase 2 — Context builder + first Oracle pass
**Hypothesis:** H1–H5 above.
**Findings:** 29 files selected (MCP server/tools/resources/bridge, action/agent, packet/stream/session, capture, clipboard, spec, AGENT_API, app-launch design). Oracle's static answer: none of the four usable via MCP; screenshot advertised but apparently not producing pixels. It flagged that `input.c`, `host/main.c`, `client/main.c` and `tests/test_mcp.c` bodies were not in its view.
**Conclusion:** Needs verification of the flagged gaps.

### Phase 3 — Pair investigator
**Hypothesis:** Claims A–F from the first pass, to be proved or disproved with file:line evidence.
**Findings:** See `## Investigator Findings`. All claims held with one correction: `MD_PKT_SCREENSHOT` is not wholly unreferenced — `tests/test_fips_embed.c:173,298` sends and receives synthetic bytes under that type as a transport fixture. Existing `./build-embed/test_mcp` ran: exit 0, 388 checks (pre-existing build, not proven to match this checkout).
**Conclusion:** Confirmed.

### Phase 4 — Orchestrator spot-checks
**Hypothesis:** The pair's load-bearing claims are accurate.
**Evidence (re-read/re-searched independently):**
- `src/core/input.c:593-594` — `case MD_ACTION_SCREENSHOT: return 0; /* handled at session level */`.
- `MD_PKT_SCREENSHOT|MD_ACTION_SCREENSHOT|metadesk_screenshot` across `src`, `tests`, `tools`: 17 matches in 9 files — `action.c:22`, `action.h:25`, `input.c:593`, `mcp_tools.c:556-557`, `packet.h:28`, `stream.c:1301`, plus `tests/test_action.c`, `tests/test_fips_embed.c`, `tests/test_mcp.c`. No hit in `src/host/` or `src/client/`.
- `src/host/main.c:1756` — `"MCP mode has no capture pipeline"`.
- `openpty|forkpty|posix_openpt|SCStreamOutputTypeAudio|MD_PKT_AUDIO|MD_PKT_FILE|MD_CAP_AUDIO|MD_CAP_FILE` across `src`, `tests`, `tools`: one match, `tests/access_private_session.py:78` (test harness).
- `docs/metadesk-spec.md:40,42,837,955` and `docs/AGENT_API.md:55,172,236-237` say what the report quotes.
**Conclusion:** Confirmed.

### Phase 4 — Oracle synthesis
**Question:** Any missed path; severity of the screenshot gap; security implication of the grant gating.
**Findings:** No alternate path: `metadesk://session-info` is metadata only, stdio and HTTP+SSE share one registry, `mcp-proxy` forwards MCP requests rather than desktop packets, and the clipboard grant adds no MCP handler. Screenshot gap is both a correctness bug and a doc bug. Grant gating (`agent|input`, not `video`) is harmless today but would become a pixel-disclosure issue if capture were wired in unchanged.
**Conclusion:** Folded into the sections below.

## Conclusions

### What agents actually get over MCP
- Five accessibility read tools, nine action tools (registered only when input is ready), and two text resources: `metadesk://ui-tree` and `metadesk://session-info` (`src/core/mcp_tools.c:539-568,595-616`; `src/core/mcp_resources.c:242-272`).
- Every registered handler produces text content. There is no image, audio, or blob producer.
- Session grants are `video`, `agent`, `input`, `monitor`, `clipboard` (`src/core/session.h:28-35`). There is no audio, files, or launch/terminal grant.

### Root cause of the screenshot gap
The screenshot verb was added to the action vocabulary and the MCP tool table, and a packet ID was reserved, but the producer was never written:
1. `src/core/mcp_tools.c:556-557` registers `metadesk_screenshot` as an ordinary action tool.
2. The shared handler routes it through `md_agent_handle_action_mcp_with_guarantee` → `agent_execute_locked` → `md_input_execute_action`.
3. `src/core/input.c:593-594` returns `0` with the comment `/* handled at session level */`.
4. No session-level handler exists. MCP mode has no capture pipeline (`src/host/main.c:1754-1756`), and the streaming host answers `MD_PKT_ACTION` with only tree or delta packets (`src/host/main.c:1448-1466`).
5. Because execution "succeeded", the agent renders an a11y update and the tool returns it as `type:"text"` with no `isError`.

The result is a silent false success, which is worse than an explicit error: an agent following the documented vision fallback will believe it captured the screen.

### Eliminated hypotheses
- **H2 (screenshots work via MCP image content):** eliminated — no frame acquisition, crop, or encoder in the path; no image content item anywhere.
- **H3 (audio exists as a human-client track):** eliminated — macOS registers only `SCStreamOutputTypeScreen`, PipeWire negotiates video only, viewer initialises `SDL_INIT_VIDEO` only, no audio packet or capability.
- **H4 (file transfer exists at stream level):** eliminated — only `MD_PKT_CLIPBOARD`, bounded UTF-8 text written to the native clipboard, never to disk; not reachable from MCP.
- **H5 (a TTY channel exists somewhere):** eliminated — the only PTY/exec/spawn code is test harness, local credential prompts, or the Manager spawning the local `metadesk-client`.
- **H1 (MCP is a11y + input only):** confirmed in effect, with the caveat that a non-functional screenshot tool is also advertised.

### Caveats on scope
- An agent with input access can drive a terminal emulator that is already open on the desktop and read whatever text it exposes through accessibility. That is UI automation, not a PTY: no stdout/stderr stream, no exit status.
- A separately authorised **video client** receives H.264 and could decode frames. That is the human viewer protocol, not an MCP screenshot.
- Static analysis plus one existing unit-test run. No live MCP `metadesk_screenshot` call was made against a running host.

## Recommendations
1. **Stop the false success (minimal fix).** In `src/core/input.c:593-594`, or better in `src/core/mcp_tools.c` before dispatch, make `MD_ACTION_SCREENSHOT` return an explicit `isError: true` "screenshot capture is not implemented" — or drop the entry at `src/core/mcp_tools.c:556-557` from `tool_defs` so it is not listed. Add a `tests/test_mcp.c` case asserting whichever behaviour is chosen.
2. **Correct the docs now.** `docs/AGENT_API.md:55,172,236-237` and `docs/metadesk-spec.md:953-955,1004-1005` should state that screenshot fallback is not implemented. Partial-tree and no-tree applications are currently unsupported for agents rather than "screenshot fallback".
3. **If implementing properly:** give `host_run_mcp()` (`src/host/main.c:1729-1790`) a capture context; honour platform capture consent and the existing `--capture-*` policy flags; validate `region` against display bounds and scaling; encode a bounded still and return MCP image content (`type:"image"`, `mimeType`, base64 `data`) within the 1 MiB MCP message limit (`src/core/mcp_server.h`); return clear errors on denial, failure, or oversize.
4. **Fix the grant before wiring pixels.** The tool is gated on `agent|input` (`src/core/mcp_tools.c:595-616`). Implemented as-is, a principal without `video` could read pixels. Require `video` or a dedicated screenshot grant, and do not require `input` for what is a read.
5. **Decide the fate of `MD_PKT_SCREENSHOT`.** Either implement the host sender and client receiver or mark `src/core/packet.h:28` reserved/unimplemented, and stop using it as the arbitrary type in `tests/test_fips_embed.c`.
6. **Audio, files, TTY:** no action beyond keeping docs honest. They are correctly listed as non-goals or Phase 3 (`docs/metadesk-spec.md:40,42,837`); `md-186e` and `md-uf86` already track the adjacent design work.

## Preventive Measures
- Require a producer-to-consumer test before a capability is documented or listed: for a screenshot tool, assert an image content item with decodable bytes and expected dimensions, not list membership or a successful JSON-RPC envelope.
- Do not land a stub that returns success. An unimplemented verb should fail loudly at the layer that owns it.
- Treat a comment that defers responsibility to another layer (`/* handled at session level */`) as a claim to verify in review: name the handler or file the gap.
- When adding an MCP tool, derive its required grant from what it reads or writes, not from which table it was easiest to register in.
