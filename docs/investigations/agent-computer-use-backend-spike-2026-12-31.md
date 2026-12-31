# Investigation: Metadesk as a drop-in "computer use" backend for any agent harness

## Summary
**Feasible, and most of the hard parts already exist.** The host already has every input primitive
a vision computer-use model needs. `md_input_*` provides absolute move, click at any button, button
down/up, key down/up/repeat, wheel, and text. It also has frame-tagged geometry mapping
(`action_point_to_frame`, md-383x) and a native-resolution capture-to-PNG path. The gap is the
**MCP surface**, not the platform layer:

1. Every action tool is addressed by a11y `target_id`, so pixel-grounded models (Claude
   `computer`, OpenAI `computer`, Gemini `click_at`) have no tool they can use.
2. Screenshots take two async calls, come back at native resolution, and stop at 5 MiB. On HiDPI
   displays they exceed vendor image limits (Anthropic GA: 2576px long edge), and harnesses
   (Claude Code) silently resize them, so returned coordinates stop matching the screen.
3. There is no turnkey "drive *this* machine" mode with take-over and kill-switch UX.

**Recommendation:** add one `metadesk_computer` MCP tool. Its action vocabulary should be the union
of Anthropic `computer_20251124` and OpenAI GA `computer`. Coordinates are in the space of the
screenshot the server last returned, and the **server owns the downscale-and-inverse-map step**.
Screenshots are synchronous and inline, and a screenshot is returned automatically after actions
(optional). Every action also accepts a `target_id`, and an `observe` action returns screenshot +
compact a11y marks (Set-of-Mark). That hybrid is the differentiator over pixel-only servers and
reuses the existing a11y engine. Then ship a `--local` profile, safety UX, harness install
snippets, and thin API adapters for raw SDK loops that use vendors' native computer tools.
Estimated size: Phase A (usable from Claude Code / Codex / Gemini CLI on a local desktop) is about
1–2 weeks. The full plan is about 4–6 weeks.

## Question
Claude (computer-use tool) and OpenAI (CUA / `computer_use_preview`, Codex) supply desktop control
inside their own harnesses. Many harnesses (Claude Code CLI without the desktop app, Codex CLI,
Gemini CLI, Cursor, Goose, OpenClaw, Hermes, custom SDK loops) have no local computer control.
What would it take for Metadesk to be the component that lets an agent in **any** harness drive
a desktop seamlessly — local (the same machine) or remote?

## Baseline / Symptoms (Phase 1)
- **Branch baseline matters.** `master` (`10391cf`) is ~220 commits behind on agent features.
  `feature/agent-capabilities` (`4da19df`) and `perf/av-streaming` (`e24e53f`, which contains it)
  carry the md-72z1 epic: async screenshot (`metadesk_screenshot` → `pending` handle →
  `metadesk_screenshot_get` → MCP `image` PNG block), host files (`metadesk_files_*`), audio, and
  a PTY/shell service. `release-integration` equals master. `master:docs/AGENT_API.md` is stale.
  This spike evaluates `perf/av-streaming`.
- MCP transports: stdio (`metadesk-host --mcp`), HTTP+SSE (`--mcp-http`, port 7710) with bearer /
  NIP-98 auth, `metadesk-host mcp-proxy` stdio signing shim, per-principal grants
  (`agent`, `input`, `video`, `monitor`, `clipboard`, plus feature grants such as screenshot / files-read /
  files-write / shell).
- **Action model is accessibility-node-centric.** Every action tool (`click`, `dbl_click`,
  `right_click`, `type`, `key_combo`, `scroll`, `focus`, `set_value`) takes a `target_id`
  (a11y node). No coordinate-addressed click, mouse move, drag, button down/up, hold-key,
  triple-click, middle-click, cursor-position, or wait primitive is exposed.
- Screenshot is a two-call async protocol (`pending` + `retry_after_ms: 100`), with a geometry
  fence required for regions. Vision-native computer-use models expect a one-shot screenshot
  returned inline, and often expect one after every action.
- Known prior pain: whole-tree action results (md-t18t, closed), macOS SwiftUI target refusal
  (md-m5um, closed), occlusion mis-hits (md-ixkl, closed), AX misses late-launched apps (md-2keg, closed),
  app launch (md-uf86, open).

## Initial Hypotheses
- H1: The main capability gap is a **coordinate/pixel action surface** compatible with the
  Anthropic `computer` tool and the OpenAI `computer_use_preview` action vocabulary (click(x,y), move,
  drag, scroll at point, key, type, wait, screenshot), including screenshot↔input coordinate
  scaling (logical vs physical pixels, HiDPI, multi-monitor).
- H2: The main *integration* gap is ergonomic: a one-shot synchronous screenshot, an optional
  auto-screenshot after an action, a tool shape the vision models were trained on, and a turnkey local
  setup (`metadesk-host --mcp` against the user's own desktop without pairing/streaming overhead).
- H3: Harness compatibility varies on MCP **image content** support. Some harnesses drop or
  mis-render `image` blocks, so a fallback is needed (resource link / file path / base64 text).
- H4: The hybrid a11y+vision story (Set-of-Mark: overlay node IDs on screenshots) would be a
  differentiator over pure-pixel computer use, and is mostly assembling existing pieces.
- H5: Local driving of the user's *own* live desktop has safety/UX needs (visible
  "agent is driving" indicator, human take-over/kill switch, per-app scoping, confirmation for
  sensitive actions) that the remote-viewer model already partly covers via session/grant machinery.

## Background / Prior Research
Three web explore probes (2026-12-31). Their source URLs are kept in the session log. Key facts:

**Vendor contracts (what models are trained on).**
| Vendor | Tool | Actions | Coordinates | Result |
|---|---|---|---|---|
| Anthropic | `computer_20250124` / `computer_20251124` (beta), `computer_toolset_20260801` (GA, one named member per action) | screenshot, cursor_position, left/right/middle/double/triple_click (opt. coordinate + modifier), mouse_move, left_click_drag, left_mouse_down/up, scroll(direction, amount, coordinate?), type, key (GA: `repeat`), hold_key(duration), wait(duration), zoom(region) | top-left px in the **full screenshot**; harness downscales and inverse-maps. GA rejects images >2576px long edge / ~4.8k visual tokens | image only for screenshot/zoom (GA). The legacy demo returns a PNG after most actions |
| OpenAI | `computer_use_preview` → GA `{type:"computer"}` | click(x,y,button left/right/wheel/back/forward), double_click, move, scroll(x,y,scroll_x,scroll_y px), drag(path[]), keypress(keys[]), type(text), wait, screenshot; GA batches `actions[]` | screenshot px | one `computer_call_output` screenshot after the batch; `pending_safety_checks` → `acknowledged_safety_checks` |
| Google | Gemini 2.5 Computer Use (browser-flavoured) | click_at, hover_at, type_text_at(press_enter, clear_before_typing), scroll_at/scroll_document, drag_and_drop, key_combination, navigate, go_back/forward, wait_5_seconds | **normalized 0–999** grid | URL + PNG after every action; `safety_decision` confirmation |

Claude Code (macOS, interactive) and Claude Desktop Cowork have a built-in local `computer-use`
MCP, but it is product-specific (`mcp__computer-use__*`), not a stable interface, and absent from
Linux, headless, remote, and other harnesses. Codex desktop computer use is likewise a product
feature. **That gap is Metadesk's opening:** cross-OS (macOS / Windows / Linux X11 + Wayland),
local or remote over Nostr/FIPS, and available in any MCP harness.

**Harness MCP image support (does an `image` tool-result reach the model?).** Yes: Claude Code
(may resize/compress, 25k output-token default), Codex CLI, Gemini CLI, Cursor ≥0.49, VS Code
Copilot, Goose, Roo, Zed, OpenClaw ≥2026.8.1, LangChain adapters, OpenAI Agents SDK, Claude Agent
SDK. **No / broken:** Cline Next/SDK (sends base64 as text), Continue (dropped). Windsurf and Claude
Desktop's chat path are unverified. Implication: inline `image` is the right default, but
(a) the server must control image size itself, and (b) a fallback (`resource_link` / file path,
plus the a11y text observation) is needed for broken clients. Current MCP stable is 2026-07-28: a
stateless core, `subscriptions/listen` replacing resource subscriptions, and Tasks moved to an
opt-in extension. MCP has no official computer-use extension; MCPB (formerly DXT) is the local
packaging format.

**Existing open-source servers.** Cua Driver (AX tree + screenshot, element tokens *or*
screenshot-local pixels, guarded batches that check window identity/geometry, background input).
Windows-MCP (UIA `Snapshot` + separate `Screenshot`, scale cap, `WaitFor`, desktop lease / user
takeover). `@mcp-s/computer-use-mcp` (macOS AX + image, background input). ScreenEnv/E2B (pixel-only
VMs). Playwright MCP (text snapshot with refs, actions return an updated snapshot; the most reliable
and token-cheap pattern for browsers). UFO2/OmniParser (Set-of-Mark: merge UIA with visual boxes).
Some (Scrapybara, Simular) expose an `act` tool that runs *their* agent; that is the wrong shape
for a backend. Lessons: **default to refs, keep pixels as fallback; bind actions to the observation
they came from (geometry/generation); verify effects rather than delivery; make images selective
and never silently change the coordinate space; enforce safety outside the prompt.**

## Investigator Findings
Code read on `spike/computer-use-backend` (base `perf/av-streaming` @ `2c3ac8c`).

- **Input substrate is complete.** `src/core/input.h`: `md_input_mouse_move`, `md_input_button_down/up`,
  `md_input_click(x,y,button)` (1/2/3 = left/middle/right), `md_input_dbl_click`, `md_input_key_edge`
  (down/up), `md_input_key_repeat`, `md_input_release_held`, `md_input_scroll(dx,dy)`,
  `md_input_key_combo`, `md_input_type_text`, with backends for CGEvent, SendInput, uinput, Wayland
  virtual-pointer, and the RemoteDesktop portal. The viewer wire protocol (`input_event.h`, MD_PKT_INPUT)
  already carries BUTTON_DOWN/UP and KEY_DOWN/UP/REPEAT with a `frame_w/frame_h/frame_pkt_seq` tag so
  the host can rescale viewer coordinates to the current capture (md-383x). Nothing new is needed at
  the platform layer for drag, hold_key, triple/middle click, or mouse_move.
- **A coordinate path already runs under the a11y tools.** `md_input_execute_action` resolves
  click/dbl/right through `action_point_to_frame(inp, region[0], region[1])`, which maps a global
  point into capture-frame pixels and rejects points outside the captured output. A pixel tool is a
  thin wrapper: screenshot px → (inverse downscale) → global/output point → the same function.
- **MCP surface is a11y-only** (`src/core/mcp_tools.c` ~L39–54, L531+). Click/dbl/right/type/key_combo/
  scroll/focus/set_value all require `target_id`. There is no move, drag, down/up, hold, wait,
  cursor_position, middle/triple click, or zoom.
- **Screenshot tool** (`mcp_tools.c` L575–684): `metadesk_screenshot` (optional `region` + required
  `geometry` fence) returns a handle; `metadesk_screenshot_get` returns `image/png`. The description says
  "Do not automatically retry", which is awkward for models trained on a one-shot screenshot.
  `host_screenshot_encode` crops and writes **native-resolution RGB PNG** with **no downscale**, capped at
  `HOST_SCREENSHOT_PNG_MAX` = 5 MiB. Consequences: (a) Retina/4K/5K frames exceed Anthropic GA's
  2576px limit and many harness budgets; (b) busy high-res frames can hit TOO_LARGE; (c) any resize the
  harness does is invisible to the server, so pixel coordinates the model returns are off by the
  harness's scale factor.
- The existing `geometry` generation fence is exactly the "bind actions to observations" primitive the
  OSS servers recommend. Reuse it as the `screenshot_id` that pixel actions reference.

## Investigation Log
- Phase 1: branch baseline and AGENT_API/tool inventory (see Baseline).
- Phase 1.5: three web probes: vendor contracts, harness image support, OSS servers (see Background).
- Phase 2: code read of input.h/input.c, input_event.h, mcp_tools.c, host_screenshot.c. H1 confirmed
  (the gap is surface, not substrate). H2 confirmed (sync + scaling + local profile). H3 confirmed
  (Cline Next and Continue drop images; Claude Code resizes). H4 plausible (a11y engine + screenshot both
  exist; overlay rendering is new work). H5 open: the viewer session/grant model covers authorization, but
  local "agent is driving" UX and human-takeover detection do not exist yet.

## Root Cause / Gap Analysis
| Need for seamless any-harness computer use | Status | Gap |
|---|---|---|
| Pixel-addressed actions in the vendor vocabulary | substrate ✅, MCP ❌ | new tool over existing `md_input_*` |
| One-shot inline screenshot | async 2-call | sync wrapper with bounded internal wait |
| Server-owned scaling / stable coordinate space | ❌ (native PNG, 5 MiB cap) | downscale to target long edge, record scale per screenshot id, inverse-map |
| Screenshot after action (optional) | ❌ | `screenshot_after` flag; settle delay / frame-change wait |
| Hybrid refs + pixels (Set-of-Mark) | a11y ✅, screenshot ✅, overlay ❌ | `observe` action: image + numbered compact node list (+ optional drawn marks) |
| Fallback for image-dropping clients | ❌ | `image_delivery: inline \| resource_link \| file`; text a11y observation always available |
| Local "drive this machine" turnkey mode | partial (`--mcp` stdio exists) | `--local` profile: no pairing, single-user principal, auto-arm primary display |
| Safety on a live user desktop | grants ✅ | on-screen indicator, hotkey kill switch, human-input takeover lease, release held keys on disconnect, per-app allowlist, confirm-sensitive hook |
| Use from raw SDK loops with native vendor tools | ❌ | adapters: Anthropic `computer` / OpenAI `computer_call` / Gemini fn-calls → Metadesk |

## Recommendations
**Proposed tool contract: `metadesk_computer`** (one tool keeps the schema small for harnesses and
mirrors how models were trained; keep the existing a11y tools for now).

```jsonc
{ "action": "screenshot|observe|zoom|cursor_position|mouse_move|left_click|right_click|middle_click|
             double_click|triple_click|left_click_drag|left_mouse_down|left_mouse_up|scroll|type|key|
             hold_key|wait",
  "coordinate": [x, y],          // px in the screenshot identified by screenshot_id (default: latest)
  "start_coordinate": [x, y],    // drag
  "target_id": "ax:…",           // alternative to coordinate for every pointer action
  "text": "…", "key_modifiers": ["shift"], "repeat": 1,
  "scroll_direction": "up|down|left|right", "scroll_amount": 3,
  "duration": 1.0, "region": [x1,y1,x2,y2],
  "screenshot_id": "…",          // reuses the geometry/generation fence
  "screenshot_after": true }     // default true for actions; returns image + {screenshot_id, scale, w, h}
```
- Screenshots are downscaled server-side to a configurable long edge (default 1280–1568px, honouring a
  harness hint such as `max_long_edge`). The response always reports `{width, height, scale, screenshot_id}`.
  `zoom` returns a native-resolution crop, but coordinates stay in full-screenshot space (Anthropic semantics).
- Accept an optional `coordinate_space: "screenshot" | "normalized_1000"` so Gemini-style models work unchanged.
- `observe` = screenshot + compact list `[{id, role, name, bbox_in_screenshot_px}]` for on-screen
  interactive nodes. A later option draws numbered marks onto the image.
- Errors are actionable text ("point outside display 2"), never a silent no-op. Each result includes a
  short `effect` hint (focused window/title changed or not) so the model verifies effects rather than delivery.

**Phases**
- **A — Pixel computer tool (≈1–2 wk).** `metadesk_computer` with full action set over `md_input_*`;
  sync screenshot; server-side downscale + inverse map via `action_point_to_frame`; `screenshot_after`;
  multi-monitor = choose display/armed source; held-key release on disconnect. Validate with Claude Code,
  Codex CLI, Gemini CLI on macOS + Linux (X11 + Wayland portal) + Windows.
- **B — Local profile + safety (≈1 wk).** `metadesk-host mcp --local` (no pairing, auto-arm, local principal);
  menubar/tray "Agent is driving" indicator; global hotkey kill switch that revokes the `input` grant; pause
  agent input while the human moves the mouse or types (takeover lease); per-app allowlist; optional confirm
  hook for sensitive actions (passwords fields, payment, system settings), modelled on vendor safety checks.
- **C — Hybrid grounding (≈1–2 wk).** `observe` with marks; `target_id` on every pointer action; stale-ref
  detection against `screenshot_id`. This is the differentiator: refs where AX is good, pixels where it is not.
- **D — Reach (≈1 wk).** `image_delivery` fallback; MCPB bundle; copy-paste install snippets
  (`claude mcp add`, Codex `config.toml`, Gemini `settings.json`, Cursor/VS Code `mcp.json`); remote use via
  the existing `--mcp-http` + NIP-98 / `mcp-proxy`. Thin adapter library (Python/TS) that executes Anthropic
  `computer` tool_use, OpenAI `computer_call.actions[]`, and Gemini function calls against Metadesk, so raw
  SDK loops keep the vendor's native (best-trained) tool.
- **E — Eval.** A small OSWorld-style task set (open app, fill form, drag file, menu navigation) run per
  harness × OS, tracking success rate, steps, and image tokens for pixel vs hybrid.

## Preventive Measures / Risks
- **Coordinate drift** (HiDPI, mixed-DPI multi-monitor, display reconfiguration): always reference a
  `screenshot_id`; reject actions against stale geometry rather than guessing; property-test the
  downscale→inverse-map round trip.
- **Live-desktop safety:** prompt injection from on-screen content, agent fighting the human for the cursor,
  stuck modifiers. Enforce in the host (grants, kill switch, takeover lease, `md_input_release_held`), not in
  tool descriptions.
- **OS permissions:** macOS TCC (Accessibility + Screen Recording) for the local profile; Wayland portal
  consent prompts; Windows UIPI (cannot inject into elevated windows). Surface these as setup diagnostics.
- **Harness variance:** some clients drop images (Cline Next, Continue). Keep the text observation useful on its own.
- **Token cost:** auto-screenshots after every action are expensive. Default on for `computer`, but allow
  `screenshot_after:false` and the cheaper a11y `observe`.
- Follow-up issues are filed in beads under the spike epic (epic `md-iphb`: `.1` computer tool, `.2` scaling, `.3` local + safety, `.4` hybrid observe, `.5` reach, `.6` eval).
