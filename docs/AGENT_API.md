# metadesk — Agent API

MCP (Model Context Protocol) interface for AI agents to drive remote desktops.

## Overview

metadesk exposes a standard MCP server that lets AI agents interact with remote desktops through structured accessibility trees and input actions. Instead of parsing pixels, agents read a semantic UI tree and invoke named actions on UI element IDs.

**Transport options:**
- **stdio** (Phase 1) — `metadesk-host --mcp` communicates via stdin/stdout
- **HTTP+SSE** (Phase 2) — `metadesk-host --mcp-http` on port 7710. Bearer-token and
  NIP-98 auth, the live host-allowlist source and the `metadesk-host mcp-proxy`
  stdio signing shim are described in [MCP HTTP authentication](mcp-auth.md).

### Run MCP alongside the viewer stream

Add `--with-stream` to either `--mcp` (stdio) or `--mcp-http [PORT]`. The
host uses the normal viewer account and negotiation options; no viewer has
to connect before MCP can serve. In stdio mode, stdout carries only JSON-RPC.
EOF on stdin stops the combined host. Either transport can still run on its own.

For HTTP, `--mcp-allow-host-list` uses the stream host's saved host role,
live allowlist and local denies, without a second relay subscription.
`--managed --with-stream` requires a pre-bound account and noninteractive
capture and input backends. It does not enable managed MCP-only mode.

If a capability policy enables any feature, stop older hosts on this desktop
before starting the new host. Older binaries do not take the per-desktop
instance lock. Capture is armed locally; a screenshot or audio-enabled
capture profile pins the selected display while retaining video quality
controls. Use `--no-capture` to disable pixels and system audio.


## Quick Start

```bash
# Start metadesk in MCP mode
metadesk-host --mcp

# Or pipe to your agent process
my-agent | metadesk-host --mcp
```

The host reads JSON-RPC 2.0 messages from stdin and writes responses to stdout, one JSON object per line.

## Harness setup

See [Harness setup](computer-use.md) for local stdio and signed remote
configuration in Claude Code, Codex CLI, Gemini CLI, Cursor, and VS Code.

## MCP Handshake

```json
→ {"jsonrpc":"2.0","method":"initialize","id":1,"params":{"protocolVersion":"2025-03-26","clientInfo":{"name":"my-agent","version":"1.0"}}}
← {"jsonrpc":"2.0","id":1,"result":{"protocolVersion":"2025-03-26","serverInfo":{"name":"metadesk","version":"0.1.0"},"capabilities":{"tools":{},"resources":{"subscribe":true}}}}
→ {"jsonrpc":"2.0","method":"notifications/initialized"}
```

## Available Tools

All tools are prefixed with `metadesk_`. Read tools query the accessibility tree; actions target accessibility node IDs.

The action tools below exist only when the host has input: they are absent under
`--no-input` or with no input backend. Over authenticated MCP HTTP they also
need the caller's `input` grant. A host-allowlist principal granted only
`agent` sees the read tools but no input actions, and an action call returns `isError` naming
`input` (see [MCP HTTP authentication](mcp-auth.md#per-principal-tool-capabilities-md-5km)).

| Tool | Description | Required Params |
|------|-------------|-----------------|
| `metadesk_click` | Click a UI element | `target_id` |
| `metadesk_dbl_click` | Double-click a UI element | `target_id` |
| `metadesk_right_click` | Right-click a UI element | `target_id` |
| `metadesk_type` | Type text into an element | `target_id`, `text` |
| `metadesk_key_combo` | Press a key combination | `keys` (array) |
| `metadesk_scroll` | Scroll at an element | `target_id`, optional `dx`/`dy` |
| `metadesk_focus` | Focus an element | `target_id` |
| `metadesk_set_value` | Replace the text in the focused element | `target_id`, `text` |

### Accessibility read tools

| Tool | Arguments | Result (inside text content) |
|------|-----------|------------------------------|
| `metadesk_find` | optional `role`, `label_contains`, `state`, `limit` (default 50), `format`, `scope` | Flat matching nodes: compact lines or a JSON array of node details |
| `metadesk_subtree` | required `id`; optional `depth` (default 2), `format`, `scope` | Subtree: compact text or a JSON node object with children |
| `metadesk_node` | required `id` | JSON detail: `id`, `role`, `label`, `state` array, `bounds`, `child_count` |
| `metadesk_focused` | none | JSON `{node, window}`: first focused node and nearest frame/window/dialog/alert ancestor (or null window) |
| `metadesk_windows` | optional `scope` | JSON array of top-level frames/windows and modal dialogs/alerts: `id`, `role`, `label`, `bounds` |

`role` and `state` use case-insensitive exact matches; `label_contains` is a
case-insensitive substring. Filters combine with AND; matches follow tree order.
`limit` must be an integer from 1 to 500. `depth` must be an integer from 0 to 64,
counting child edges from the selected root (0 returns only that node). An empty
`label_contains` is equivalent to omitting the filter, including unlabelled nodes.
Top-level windows may be nested under desktop/application containers; nested
ordinary windows are excluded, but dialogs and alerts are included even when nested.

On macOS, `find`, `windows`, and `subtree` with `id="desktop"` default to
`scope="frontmost"`: they only inspect the current frontmost app. Use
`scope="all"` to include background GUI apps and windows (for example, when
looking for a window in another app). This can still take tens of seconds for
`find` or `windows` on a busy desktop. Desktop subtrees walk only to the
requested depth. A subtree by a non-desktop ID, `node`, `focused`, the
`metadesk://ui-tree` resource, and other platforms are unaffected by this scope.

### Role vocabulary

Canonical role names are defined in `src/core/a11y_vocab.h`. Backends normalise
native and AT-SPI role names at the boundary. `metadesk_find` accepts aliases:
for example, `frame` matches `window` and `push button` matches `button`.
Unknown external roles and states retain case-insensitive literal matching.

`find` and `subtree` default to `format="compact"`; use `format="json"` per call.
Targeted compact output includes all roles, including labels and panels;
roles without an abbreviation retain their raw role string.
The other three read tools always return JSON. Invalid arguments, missing nodes,
missing focus, and unavailable snapshots return text content with `isError: true`.
An unmatched find returns an empty list/text; no windows returns an empty array.

### Example: Click a button

```json
→ {"jsonrpc":"2.0","method":"tools/call","id":2,"params":{"name":"metadesk_click","arguments":{"target_id":"btn_save"}}}
← {"jsonrpc":"2.0","id":2,"result":{"content":[{"type":"text","text":"{\"outcome\":\"ok\",\"action\":\"click\",\"target_id\":\"btn_save\",\"method\":\"AXPress\",\"target\":{\"id\":\"btn_save\",\"role\":\"button\",\"label\":\"Save\",\"state\":[\"enabled\",\"visible\",\"showing\"],\"bounds\":{\"x\":100,\"y\":50,\"w\":80,\"h\":30},\"child_count\":0},\"observed\":\"after\",\"elapsed_ms\":118}"}]}}
```

The result is a compact report, described under [Action results](#action-results).

### Example: Type text

```json
→ {"jsonrpc":"2.0","method":"tools/call","id":3,"params":{"name":"metadesk_type","arguments":{"target_id":"input_search","text":"hello world"}}}
```

### Example: Key combo

```json
→ {"jsonrpc":"2.0","method":"tools/call","id":4,"params":{"name":"metadesk_key_combo","arguments":{"keys":["ctrl","s"]}}}
```

## Available Resources

| URI | Description | MIME Type |
|-----|-------------|-----------|
| `metadesk://ui-tree` | Current accessibility tree | `application/json` or `text/plain` |
| `metadesk://session-info` | Session state and metadata | `application/json` |

The UI tree resource defaults to compact (`text/plain`). Start the host with
`--mcp-tree-format=json` to select JSON (`application/json`), or
`--mcp-tree-format=compact` to select compact explicitly. This option also works
with `--mcp-http`; it does not change read-tool defaults. MCP action-tool results
are always a compact JSON report ([Action results](#action-results)); this option
only controls the UI tree resource. Existing clients should pass
`--mcp-tree-format=json` to retain the previous JSON resource format.

### Read the UI tree

Example with `--mcp-tree-format=json`:

```json
→ {"jsonrpc":"2.0","method":"resources/read","id":5,"params":{"uri":"metadesk://ui-tree"}}
← {"jsonrpc":"2.0","id":5,"result":{"contents":[{"uri":"metadesk://ui-tree","mimeType":"application/json","text":"{\"v\":1,\"ts\":1700000000000,\"root\":{\"id\":\"n1\",\"role\":\"window\",\"label\":\"gedit - untitled\",\"state\":[\"visible\",\"active\"],\"bounds\":{\"x\":0,\"y\":0,\"w\":1920,\"h\":1080},\"children\":[{\"id\":\"n42\",\"role\":\"button\",\"label\":\"Save\",\"state\":[\"enabled\"],\"bounds\":{\"x\":100,\"y\":50,\"w\":80,\"h\":30},\"children\":[]}]}}"}]}}
```

### Read session info

```json
→ {"jsonrpc":"2.0","method":"resources/read","id":6,"params":{"uri":"metadesk://session-info"}}
← {"jsonrpc":"2.0","id":6,"result":{"contents":[{"uri":"metadesk://session-info","mimeType":"application/json","text":"{\"session_id\":\"abc-123\",\"state\":\"active\",\"capabilities\":[\"agent\",\"input\"],\"tree_format\":\"json\",\"action_count\":5}"}]}}
```

## Resource Subscriptions

Subscribe to get notified when the UI tree changes:

```json
→ {"jsonrpc":"2.0","method":"resources/subscribe","id":7,"params":{"uri":"metadesk://ui-tree"}}
← {"jsonrpc":"2.0","id":7,"result":{}}

// When the tree changes, the server sends:
← {"jsonrpc":"2.0","method":"notifications/resources/updated","params":{"uri":"metadesk://ui-tree"}}

// The agent then reads the updated tree:
→ {"jsonrpc":"2.0","method":"resources/read","id":8,"params":{"uri":"metadesk://ui-tree"}}
```

## Agent Interaction Loop

```
1. Initialize MCP connection (handshake above)
2. Read metadesk://ui-tree to get the full accessibility tree
3. Reason about the UI tree, decide on an action
4. Call the appropriate tool (e.g. metadesk_click)
5. Read the tool result (a compact action report)
6. Repeat from step 3, reading more of the tree with the read tools when needed
```

### Action results

Each action tool returns one text item holding a compact JSON report of a few
hundred bytes. An action never walks the desktop: it locates the target from
the last read (or a bounded search of the target's application) and reports
only a small target neighbourhood. On macOS, focus the target before calling
`type` or `set_value`. The host checks the requested target holds AX focus before
posting keys, then reads its AXValue back. A matching **change** confirms a
replacement (`set_value`, including clearing with an empty string) or insertion
at the previous selection (`type`). An unchanged value, masked or unavailable
value, or unexpected transformation by the app does not confirm delivery.
An arbitrary `key_combo` has no declared effect to verify and always reports
unconfirmed on macOS when posted. A reported focused node is not evidence of
shortcut delivery. Inspect the UI before retrying any unconfirmed action: the
app may still have handled it.

```json
{"outcome":"ok","action":"click","target_id":"ax812:6f2a1c40","method":"AXSelected",
 "note":"selected the row containing the target",
 "target":{"id":"ax812:6f2a1c40","role":"label","label":"Drafts","state":["visible","showing"],
           "bounds":{"x":140,"y":300,"w":48,"h":16},"child_count":0},
 "observed":"after","elapsed_ms":112}
```

| Field | Meaning |
|-------|---------|
| `outcome` | `ok`; `refused` (nothing was sent, `reason` says why); or `failed` (the target was accepted but injection failed); or `unconfirmed` (macOS keyboard delivery could not be verified; MCP sets `isError: true`, but keys may have reached the app) |
| `action`, `target_id` | The action and target as requested |
| `method` | How the action was carried out (table below); absent when refused before any method ran |
| `confirmed` | `false` when a macOS keyboard action cannot be verified, or when a native `AXPress`/`AXPick` returns "cannot complete". The host does not automatically retry |
| `guarantee` | `occlusion-unverified` for Linux Wayland click-by-ID, which cannot tell whether another window covers the control |
| `note` / `reason` | On success, why a fallback ran; on refusal, failure, or unconfirmed keyboard delivery, why |
| `target` | The target node: `id`, `role`, `label`, `state`, `bounds`, up to 24 direct children, and `child_count` with `children_truncated` when there are more. `observed` is `after` when read after the action, or `before` when it could no longer be read (a closed menu item, a removed row) |
| `focused` | For actions without a target (`key_combo`), the node holding focus afterwards, where the backend can report it |
| `elapsed_ms` | Time taken by the host, including the settle delay |

| Method | Platform and meaning |
|--------|----------------------|
| `AXPress`, `AXPick` | macOS click: the element's press action, or pick for menu items |
| `AXSelected` | macOS click or focus on a table or outline row, or on a cell or label inside one: the row is selected (AXSelected or the table's AXSelectedRows) and the selection checked |
| `AXFocused` | macOS focus: the app and window are raised, AXFocused set and checked |
| `AXRaise` | macOS focus on a window |
| `coordinate-click` | A pointer click at the target's centre. macOS uses it for `dbl_click` and `right_click`, and for click or focus only when no accessibility action applies. It first requires the native hit test there to return the target, an element inside it, or a close non-container ancestor, and the window server to report the target's own window frontmost at that point. Windows uses it after the UI Automation hit test |
| `atspi-action` | Linux X11 click by ID through AT-SPI, with the hit verified |
| `atspi-action-occlusion-unverified` | Linux Wayland click by ID through AT-SPI (see `guarantee`) |
| `type-text`, `key-events`, `select-all-and-type` | `type`, `key_combo` and `set_value`: keys go to the current keyboard focus, so focus the target first |
| `scroll-events` | `scroll` at the current pointer position |

A refusal acts on nothing and its `reason` names the cause, for example: the
accessibility tree is unavailable (with the permission and pane to grant); the
target is not in the current tree of its process (it closed or changed: find
it again); the target is disabled or has no on-screen bounds; or the click
point hits another element or lies under another process's window, which the
reason names. Over MCP, `refused` and `failed` results set `isError: true` and
still carry the report.

On Linux Wayland, click-by-ID reports after a relevant accessibility change
from the target application, or after a bounded observation deadline if no
change arrives. The report shows the state observed, not proof that an
application completed an operation. On the stream API, JSON sessions receive
delta packets or full tree replacements; compact sessions always receive full
compact replacements.

For accessibility text, use tree tools such as `metadesk_find` and
`metadesk_subtree`. Screenshots return pixels, not a tree or OCR text.

## Screenshots

The screenshot tools require a libpng-enabled host, `screenshot` in the
capability policy's `enabled` list, a locally armed and healthy capture source,
and the caller's `agent` and `screenshot` grants. They work in standalone MCP
and with `--with-stream`, where MCP uses the stream's capture source even before
a viewer connects. They work with `--no-input`; `--no-capture` disables them. Stdio receives enabled grants unless narrowed by
the policy's `stdio` list. For HTTP, only a [live NIP-98 grant](mcp-auth.md#screenshot-grants)
can authorize pixels. No tool call can arm capture, prompt for OS permission,
restart a lost source, or switch the selected output.

| Tool | Exact arguments | Result |
|---|---|---|
| `metadesk_screenshot` | `{}` for the full frame; optional `geometry` fence; `region: [x,y,w,h]` requires `geometry` | `pending` with `handle` and `retry_after_ms: 100` |
| `metadesk_screenshot_get` | `{handle}` | `pending`, or `ready` with metadata and an MCP `image` block (`mimeType: image/png`, padded base64 `data`) |
| `metadesk_capability_cancel` | `{feature: "screenshot", handle}` | `closed`; cancels pending work or discards a retained result |

Metadata is JSON in the first `text` block. It includes `state`, `handle`,
`source` (`"current"`, the pinned capture source), source `width` and `height`,
output `region`, `geometry` and `capture_ns` (decimal strings; the capture time
uses the host monotonic clock), and `frame_seq`. Read `geometry` from a full
result and send it back unchanged to crop. Regions are top-left, half-open,
integer coordinates in delivered frame pixels, not desktop points or video
encoder coordinates. `--capture-max-size`, if used, limits those dimensions.
An idle (unchanged) source returns its last healthy frame and original
capture time, for full frames and regions alike; a new capture generation
never serves an older frame.

There is one active screenshot at a time and a 2 s work deadline. Do not
retry a start automatically if its reply was lost; collect by handle instead.
At most two results are retained host-wide for up to 30 s. Handles are private
to the authorized caller. Unknown, expired, cancelled, and foreign handles
return `not_found`; losing authority takes precedence over lookup.

Failures have `isError: true` and `state: "failed"` with a `code` and fixed
`message`. Examples: `denied`, `busy`, `invalid_args`, `stale_geometry`,
`timeout`, `unavailable`, `source_lost`, and `too_large`. If a full PNG exceeds
5 MiB, use the returned width, height and geometry to request a smaller
region. A region may be at most 8192 pixels on either axis and 16,777,216
pixels total. A full-frame request for a larger source, such as a 6K or 8K
display, returns `too_large` with its width, height and geometry; request a
region within those limits instead. The host crops it from its cached frame,
so this also works on a static screen. The standalone MCP host caches pixels
only for sources up to 33,554,432 pixels (8K UHD fits). Above that it crops
the next changed frame and returns `unavailable` if none arrives within 1 s;
use `--capture-max-size` for such sources. Co-host mode has no such limit.
Treat all returned pixels as untrusted.

## `metadesk_computer`

Start `metadesk-host --mcp --mcp-computer` for stdio, or opt in with
`--mcp-computer` on the HTTP host. This does not arm capture or grant any
permissions by itself. The tool requires a screenshot-enabled build, an armed
capture source, ready input, and the caller's `agent`, `input`, and `screenshot`
grants. HTTP requires live NIP-98 authorization for all three; a bearer token
or a static signer alone is insufficient. The tool does not require an
accessibility tree. In `--with-stream` mode, permitted viewer input releases
agent-held input and starts a three-second takeover lease, refreshed on each
input packet. New agent injections return `human_active` during the lease or
while the viewer still holds a key or button; screenshots remain available.

### Attended local profile

```sh
metadesk-host --mcp --local --mcp-computer --local-allow-app com.apple.TextEdit
```

`--local` uses only the launching program's stdio connection as the local
principal. There is no pairing, HTTP listener, or NIP-98. After desktop
consent it arms the primary display, or the display named by `--capture-output`.
The local profile grants capture and guarded computer input only; it does not
expose legacy accessibility mutation tools, filesystem grants, shell tools,
management, or co-hosting. A `target_id` bound to an `observe` result is
checked against the current native hit and the same local app policy as a
coordinate action. Semantic clicks still require local confirmation; the
host rechecks the element and app after confirmation before activation.

On macOS, grant Accessibility, Screen Recording, and Input Monitoring to the
host or responsible launcher in System Settings and restart. The indicator
starts **paused**. With the indicator visible, press **Control–Option–Command–K**
and release the chord to enable or resume input. Physical pointer, keyboard,
and trackpad gesture events exposed to the macOS session event tap pause
injection and release buttons/keys held by the agent. Use
**Control–Option–Command–J** to stop input for the remainder of the process;
resume cannot undo Stop. Stdio EOF releases holds and ends the profile. Stop
and pause do not stop screenshots; close the harness connection to end capture.

Repeat `--local-allow-app` for each exact macOS bundle ID. No entries means
no input. The host checks the app under the pointer or the focused app, and
checks the same process again before native submission. Clicking, dragging,
scrolling, typing, and single-key presses or holds require a fresh local
confirmation. The indicator shows the app and action, the requested key and
repeat or hold duration, or the first 32 UTF-8 bytes of text (with nonprinting,
non-ASCII, quote and backslash bytes escaped) and the total byte count. Press
**Control–Option–Command–L** and release the chord within five seconds to
approve that request. A left-button hold also permits dragging within the
same process. Plain pointer movement and releasing an agent-held button do
not require confirmation. Local input denies all chords and pointer modifiers,
even for allowlisted apps. Modifier-plus-scroll counts as a chord: macOS can
consume it for system Accessibility Zoom instead of sending it to the app. Only single letters, digits, Space, Enter, Backspace,
Delete and arrow keys are allowed through `key` and `hold_key`; use `type`
for other text. Function/media keys and system shortcuts such as Spotlight,
Force Quit, Lock Screen, and app switching cannot be approved. Missing app inspection, permission loss,
Secure Keyboard Entry, or missing confirmation fails closed. This is not an
OS sandbox or a guarantee that an app will perform only the intended effect;
use a dedicated desktop and keep harness approvals enabled.

Linux (including Wayland) and Windows reject the local profile. Wayland
ScreenCast and RemoteDesktop portal consent do not supply a global Stop or
reliable takeover/app inspection. On Windows, UIPI also prevents a standard
host from injecting into elevated applications; do not elevate the host to
work around it. See [local desktop setup and native checks](computer-use.md#local-desktop).

### Calls and results

Call `{"action":"screenshot"}` to get a PNG in one call, with no collection
handle. The first MCP content block is JSON encoded as text; the second, when
present, is an inline image:

```json
{
  "content": [
    {"type":"text","text":"{\"state\":\"ready\",\"effect\":\"none\",\"injection\":\"none\",\"screenshot_id\":\"s-example\",\"width\":1280,\"height\":720,\"scale\":{\"x\":0.5,\"y\":0.5},\"fresh\":false,\"coordinate_reference\":true}"},
    {"type":"image","mimeType":"image/png","data":"<base64 PNG>"}
  ]
}
```

`max_long_edge` is 320–1568, default 1280. Each scale is the ratio of the
returned axis to the source region; no upscaling occurs. If the source is too
large to capture, configure `--capture-max-size`. If the PNG exceeds 5 MiB,
request a smaller edge. Use only the latest `coordinate_reference:true`
image's `screenshot_id` for pointer actions. The reference is private to the
authenticated caller, expires after 30 seconds, and becomes stale on delivery
of a replacement, source geometry change, or revocation. Coordinates are
integer `[x,y]` pixels in the delivered image, with `[0,0]` at top left;
`coordinate_space:"normalized_1000"` instead uses `[0,999]` per axis. `zoom`
accepts a half-open `region:[x1,y1,x2,y2]` in full-image pixels and keeps the
original coordinate reference (`coordinate_reference:false` on the zoom).

- `mouse_move`, `left_click`, `right_click`, `middle_click`, `double_click`,
  `triple_click`, `left_mouse_down`, and `scroll` take `coordinate` or
  `target_id`, plus `screenshot_id`. Clicks optionally take up to four distinct
  `key_modifiers`. Double and triple clicks send two or three native
  left-button press/release pairs at the same point, nominally 10 ms between
  presses; application recognition is not verified. `left_click_drag` takes
  `start_coordinate` plus either `coordinate` or `target_id` as its
  destination, or a `path` of 2–64 points. Scroll
  accepts signed `dx` and `dy` detents (−120…120, not both zero), or
  `scroll_direction:"up"|"down"|"left"|"right"` plus `scroll_amount:1…120`.
  Scroll also accepts up to four distinct `key_modifiers` outside `--local`.
  The host moves to the destination first, then holds the modifiers during
  wheel injection and releases them before any post-action capture.
- `left_mouse_up` has no coordinate. `left_mouse_down` may omit both its
  destination and `screenshot_id` to press without moving the pointer, at the
  current or backend's last-injected position. The local profile checks the
  app at the live pointer before confirmation and again before submission.
  `left_mouse_down` and `hold_key` require stdio, where connection teardown
  can release held edges. A retained button also expires after 30 seconds.
  Do not use screenshot expiry as a release; issue `left_mouse_up` when finished.
- `type` takes nonempty UTF-8 `text` up to 1,023 bytes, subject to native input
  support. `key` takes 1–8 HAL key names in `keys`, with optional `repeat`
  (1–10). `hold_key` takes one `key` for `duration_ms` 1–5,000. `wait` takes
  `duration_ms` 1–10,000.
- `screenshot_after` defaults to `true` for input and `wait`. The host waits
  up to 400 ms for a post-action frame and may return the last healthy frame
  marked `fresh:false`; `fresh:true` means the image was captured after the
  action, not that the desktop completed it. `screenshot_after:false`
  returns only the text block.
- `cursor_position` takes no extra arguments and returns a text result with
  `screenshot_id`, `coordinate:[x,y]`, `in_bounds:true`, and `source:"native"`
  (macOS, Windows, or X11) or `source:"last_injected"` (for example on
  Wayland). The fallback is the caller's last successful pointer injection
  in the same capture geometry, not a live pointer reading. A native cursor
  outside the image gives `coordinate:null` and `in_bounds:false`. Take a
  screenshot or observe first: without a current reference it returns
  `stale_geometry`; with a reference but neither position source, it returns
  `unavailable`. The uinput backend refuses declared Wayland sessions even
  if `DISPLAY` points at XWayland; the Wayland backends do not use X11
  pointer queries as live readback.
- `image_delivery` defaults to `inline`. Set it to `"resource_link"` to
  receive the same metadata and a link instead of the inline image block.
  This applies only when a screenshot is returned.

Call `{"action":"observe"}` for the same scaled PNG plus accessibility marks
in the text metadata, for example:

```json
{
  "a11y_status": "ok",
  "marks_truncated": false,
  "marks": [{"id":"1","role":"button","name":"Save","bbox":[44,19,124,52]}]
}
```

Marks are numbered strings in tree order, up to 50. Boxes are half-open
`[left,top,right,bottom]` in delivered screenshot pixels, clipped to the
image. On macOS the marks come from the frontmost application's accessibility
query, even though the screenshot covers the armed output. `marks_truncated`
means the mark cap or accessibility walker omitted nodes. If accessibility
cannot be read, the PNG is still returned with
`a11y_status:"unavailable"` and `marks:[]`. The PNG has no drawn overlay.

Pass a mark's string ID as `target_id` with **that observe result's**
`screenshot_id`; for example `{"action":"left_click","target_id":"1",
"screenshot_id":"s-example"}`. The host re-resolves the original node and
checks its unscaled bounds. Unknown, missing, moved, or unverifiable marks
return `stale_target`; expired, replaced, or foreign references return
`stale_geometry`. No fallback to the recorded box or a supplied coordinate
occurs. Unmodified primary clicks use the exact-element accessibility action
when supported; pointer gestures require a fresh native hit on the target.

### Read an image resource

For a client that can read MCP resources but drops inline images, request
`{"action":"screenshot","image_delivery":"resource_link"}`. The second
tool-result block is `{"type":"resource_link","uri":"metadesk://computer-image/<id>",
"name":"Metadesk screenshot","mimeType":"image/png"}`. Use that exact URI
in `resources/read` on the same MCP connection/principal. The result has
one `contents` item with `uri`, `mimeType:"image/png"`, and a base64
`blob`. It is not a filesystem path or an HTTP GET endpoint.

Links are published only after successful delivery of the tool result.
The host retains at most two linked PNGs (up to 5 MiB decoded each) per
MCP context for 30 seconds; reads do not extend expiry. A third link evicts
the oldest. Links are not listed or subscribable. They are fenced to the
issuing stdio connection or live NIP-98 signer, the capture generation,
and the original `agent` + `input` + `screenshot` grants. Disconnecting
stdio, closing a signer's last HTTP notification stream, loss of grants,
changing capture geometry, or stopping the host invalidates the link.
HTTP POSTs are stateless: normal completion of a POST is not a disconnect;
clients without a notification stream rely on expiry and the other
revocation fences. If the client no longer has access or a link expires,
`resources/read` returns a resource-not-found error. Do not replay input to
retrieve a missing image; ask for a new observation if needed.

An input result with `injection:"submitted"` has `effect:"unverified"`.
`injection:"possibly_partial"` means some input may have reached the desktop
before failure. If injection succeeded but observation failed, the error
retains `injection:"submitted"` and includes `observation_code`. For
`left_mouse_down`, this combination means the host cancels the hold and
attempts release: do not continue a drag. For independent capture, send
`left_mouse_down` with `screenshot_after:false` and then request a screenshot.
If cleanup cannot release a held edge, new input stays blocked. Each later
input request that reaches recovery tries release once and does not inject
that request. It returns `input_release_failed` if still blocked, or
`input_recovered` if release succeeded. Observe the desktop before attempting
new input. Errors use
`isError:true` and include `code` and `message` in the first block. Admission
errors may omit injection metadata. A transport disconnect or a timeout
without injection metadata does not prove that no input occurred. Never
replay input automatically; obtain a new screenshot and reassess.

## Host files

When the host's capability policy configures file roots, `agent` principals
also granted `files-read` or `files-write` get chunked file tools. Each tool is registered
only for a direction the host can serve. Read tools work only on export roots,
write tools only on drop roots, and roots are never enumerated beyond their IDs.

| Tool | Grant | Purpose |
|---|---|---|
| `metadesk_files_list_roots` | either | Root IDs for `direction` `read` or `write` |
| `metadesk_files_stat`, `metadesk_files_open_read` | `files-read` | Stat or open an exact `{root, path}`; returns `pending` with a handle |
| `metadesk_files_read_status` | `files-read` | Collect the open or stat result (`size`, `next_offset`, or the failure) |
| `metadesk_files_read` | `files-read` | `{handle, offset, max_bytes ≤ 262144}`, returning base64 `data`, `next_offset` and `eof` |
| `metadesk_files_finish_read`, `metadesk_files_cancel_read` | `files-read` | Close or abandon a read |
| `metadesk_files_open_write`, `metadesk_files_write`, `metadesk_files_write_status`, `metadesk_files_commit_write`, `metadesk_files_cancel_write` | `files-write` | Staged upload, published without replacing an existing name |

Root rules, quotas (16 MiB per MCP file) and timeouts are in
[host file roots](host-file-roots.md). To collect test outputs from an app the
agent launched (`md-186e`), see
[retrieving test artifacts](host-file-roots.md#retrieving-test-artifacts-from-launched-apps).
`files-read` is separate from `launch` (`md-uf86`) and `shell`, and neither
implies it.

### Agent file workflow

These tools are the agent's way to download and upload files. They need no
viewer window, drag-and-drop or picker. Human viewers and scripts use
**Send file…**, **Receive file…** or `metadesk-client --send-file` /
`--receive-file` instead ([viewer file transfer](access.md#viewer-file-transfer)).

**Grants.** Each direction needs host setup and a grant to the calling
principal, which also needs the `agent` capability:

1. The host owner lists `files-read` and/or `files-write` in the capability
   policy's `enabled` list (and in `stdio` for a stdio agent) and configures
   export roots (`read_roots`) and drop roots (`write_roots`). See
   [host file roots](host-file-roots.md).
2. An authenticated HTTP (NIP-98) agent is granted `files-read` or
   `files-write` as a feature grant: from a Manager's Access page, or with the
   `metadesk-host access` feature-grant commands where the installed host
   provides them. A stdio agent's grant is the policy's `stdio` list.
3. Revoking the grant, closing the MCP connection, or a local Stop
   (`metadesk-host access stop files-read OPERATION_ID`) ends open handles.
   The Managers' activity view and `access features` show each operation.

**Download (host → agent), `files-read`:**

1. `metadesk_files_list_roots {"direction":"read"}` returns `roots`, the
   export root IDs. Roots are never listed beyond their IDs, so the agent
   must know the exact relative path.
2. Optional: `metadesk_files_stat {"root","path"}` returns `pending` and a
   `handle`; `metadesk_files_read_status {"handle"}` then reports `complete`
   with `size`, or the failure.
3. `metadesk_files_open_read {"root","path"}` returns `pending` and a
   `handle`. `metadesk_files_read_status {"handle"}` reports `open` with
   `size`.
4. `metadesk_files_read {"handle","offset","max_bytes"}` (`max_bytes` at
   most 262144). A `pending` reply means repeat the same request; the
   repeat returns base64 `data`, its `offset`, `next_offset` and `eof`.
   Repeating a request also replays the most recent chunk if a reply was
   lost. Set `offset` to `next_offset` until `eof` is `true`. The final
   chunk carries `sha256` of the whole file: hash the assembled bytes and
   compare.
5. `metadesk_files_finish_read {"handle"}` closes the handle
   (`metadesk_files_cancel_read` abandons it).

**Upload (agent → host), `files-write`:**

1. `metadesk_files_list_roots {"direction":"write"}` returns the drop root IDs.
2. `metadesk_files_open_write {"root","path","size"}` declares the exact size
   (at most 16 MiB) and returns `pending` and a `handle`;
   `metadesk_files_write_status {"handle"}` reports `open`.
3. `metadesk_files_write {"handle","offset","data"}` sends contiguous base64
   chunks of at most 256 KiB decoded, starting at offset 0. Repeat a
   `pending` request until it reports `next_offset`, then send the next chunk
   from there.
4. `metadesk_files_commit_write {"handle"}` returns `pending`; repeat it
   until it reports `published: true` and the `sha256` of the staged bytes,
   which must equal the hash of what you sent. The host publishes without
   replacing: if the name exists, the result is `name_exists` and the
   existing file is untouched. Choose a new path.
5. `metadesk_files_cancel_write {"handle"}` abandons the upload; the host
   removes its staging and publishes nothing.

```json
→ {"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"metadesk_files_read","arguments":{"handle":"<32 hex>","offset":0,"max_bytes":262144}}}
← … "text":"{\"state\":\"pending\",\"handle\":\"<32 hex>\"}" …
→ (the same request again)
← … "text":"{\"state\":\"open\",\"size\":3,\"next_offset\":3,\"sha256\":\"26a66b061e8f48f39927c312f25293959729eee95978e2892d49d3512a5cc092\",\"data\":\"AAH/\",\"offset\":0,\"eof\":true}" …
```

**Limits.** 16 MiB per MCP file and 256 KiB per chunk; exact relative paths
of up to 1024 bytes and 16 components, without `..`, absolute or drive
paths; handles are private to the caller. Failures have `isError: true`,
`state: "failed"` and a `code`: `invalid_args`, `not_found`, `denied`,
`busy`, `too_large`, `offset_conflict`, `name_exists`, `timeout`,
`cancelled` or `io_error`. Timeouts and quotas are in
[host file roots](host-file-roots.md). `tests/test_host_binding.c`
(`files_agent_workflow`) runs this sequence end to end over stdio MCP.

## Error Handling

| Code | Meaning |
|------|---------|
| `-32700` | Parse error (malformed JSON) |
| `-32600` | Invalid request (missing jsonrpc/method) |
| `-32601` | Method not found / unknown tool |
| `-32602` | Invalid params (missing required arguments) |
| `-32603` | Internal error (server not initialized) |

Tool-level errors return `"isError": true` in the result:

```json
← {"jsonrpc":"2.0","id":9,"result":{"content":[{"type":"text","text":"Error: missing target_id"}],"isError":true}}
```

For action tools, check the report's outcome even when the tool returns an
error. In particular, an unconfirmed keyboard action may already have changed
the UI; read the UI before deciding whether to retry.

## Architecture

```
┌─────────────────────────────────────────────────────────┐
│  AI Agent (Claude, GPT, etc.)                           │
│  ├─ Reads UI tree (resources/read)                      │
│  └─ Sends actions (tools/call)                          │
├─────────────────────────────────────────────────────────┤
│  MCP Transport (stdio or HTTP+SSE)                      │
│  JSON-RPC 2.0 — one message per line                    │
├─────────────────────────────────────────────────────────┤
│  MCP Server Core                                        │
│  ├─ tools/list, tools/call → MdMcpTools                 │
│  └─ resources/read, subscribe → MdMcpResources          │
├─────────────────────────────────────────────────────────┤
│  MdAgent (action handler)                               │
│  ├─ Parse action → resolve target via a11y tree         │
│  ├─ Inject input via platform HAL                       │
│  ├─ Observe accessibility change or settle             │
│  └─ Return a compact action report                      │
├─────────────────────────────────────────────────────────┤
│  Platform HAL                                           │
│  ├─ A11y: AT-SPI2 (Linux), AXUIElement (macOS), UIA    │
│  └─ Input: uinput (Linux), CGEvent (macOS), SendInput   │
└─────────────────────────────────────────────────────────┘
```

## GNOME host prerequisites

The host enables GNOME desktop accessibility when an agent session needs it
and restores the previous setting after the last lease ends. Over MCP HTTP,
the lease covers a burst of requests and ends after an idle grace, 60
seconds by default (`--accessibility-grace SECONDS`). To manage the
setting yourself, start the host with `--no-enable-accessibility`; if the
setting is off, enable it before trying agent actions. Already-running
Chromium or Electron apps may need a restart after enabling it. See
[desktop accessibility and HTTP leases](host-management.md#desktop-accessibility).

Click-by-ID verifies the hit on X11. On Wayland it activates eligible
accessibility controls directly and reports `occlusion-unverified`: it cannot
tell whether another window covers the control. GTK3 and GTK4 were exercised;
Qt, Chromium and Electron were not runtime-tested in this release round.

## Accessibility Coverage Tiers

| Tier | Applications | Strategy |
|------|-------------|----------|
| **Full tree** | GTK4, Qt, Electron, browsers, most native apps | A11y tree only |
| **Partial tree** | Some Java apps, legacy toolkits | Use available nodes; optionally collect a screenshot with a separate grant |
| **No tree** | Games, custom GPU UIs | No accessibility tree; separately authorized screenshots may still work |

### macOS system audio recording

ScreenCaptureKit system audio requires macOS 13 or later and a build with host
audio enabled. To opt in locally, enable `audio-record` (agent clips),
`audio-live` (viewer playback) or both in the capability policy and set
`audio_source` to `"system"`; either feature arms the same SCStream audio
output. Callers still need the effective `audio-record` or `audio-live` grant. Audio comes from the system mix (excluding the host's
own process), not from a microphone; selecting a display is **not** an audio
isolation boundary. The host does not transcribe audio.

Grant Screen Recording (called **Screen & System Audio Recording** on newer
macOS versions) to the installed host's actual TCC identity before launch.
Check the signed executable/bundle in the launch context used in production:
approval for a terminal, Manager, developer build or test binary does not
establish approval for the installed host. Restart the host after assigning
permission. The audio backend checks prior authorization without requesting
it; MCP does not prompt or re-arm capture remotely. `--no-capture` disables
this source. An audio-only failure withdraws audio readiness without
requiring the video stream to restart.
