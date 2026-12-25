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

## MCP Handshake

```json
→ {"jsonrpc":"2.0","method":"initialize","id":1,"params":{"protocolVersion":"2025-03-26","clientInfo":{"name":"my-agent","version":"1.0"}}}
← {"jsonrpc":"2.0","id":1,"result":{"protocolVersion":"2025-03-26","serverInfo":{"name":"metadesk","version":"0.1.0"},"capabilities":{"tools":{},"resources":{"subscribe":true}}}}
→ {"jsonrpc":"2.0","method":"notifications/initialized"}
```

## Available Tools

All tools are prefixed with `metadesk_`. Read tools take a fresh accessibility snapshot; actions target accessibility node IDs.

The action tools below exist only when the host has input: they are absent under
`--no-input` or with no input backend. Over authenticated MCP HTTP they also
need the caller's `input` grant. A host-allowlist principal granted only
`agent` sees just the read tools, and an action call returns `isError` naming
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
| `metadesk_set_value` | Set a value directly | `target_id`, `text` |

### Accessibility read tools

| Tool | Arguments | Result (inside text content) |
|------|-----------|------------------------------|
| `metadesk_find` | optional `role`, `label_contains`, `state`, `limit` (default 50), `format` | Flat matching nodes: compact lines or a JSON array of node details |
| `metadesk_subtree` | required `id`; optional `depth` (default 2), `format` | Subtree: compact text or a JSON node object with children |
| `metadesk_node` | required `id` | JSON detail: `id`, `role`, `label`, `state` array, `bounds`, `child_count` |
| `metadesk_focused` | none | JSON `{node, window}`: first focused node and nearest frame/window/dialog/alert ancestor (or null window) |
| `metadesk_windows` | none | JSON array of top-level frames/windows and modal dialogs/alerts: `id`, `role`, `label`, `bounds` |

`role` and `state` use case-insensitive exact matches; `label_contains` is a
case-insensitive substring. Filters combine with AND; matches follow tree order.
`limit` must be an integer from 1 to 500. `depth` must be an integer from 0 to 64,
counting child edges from the selected root (0 returns only that node). An empty
`label_contains` is equivalent to omitting the filter, including unlabelled nodes.
Top-level windows may be nested under desktop/application containers; nested
ordinary windows are excluded, but dialogs and alerts are included even when nested.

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
← {"jsonrpc":"2.0","id":2,"result":{"content":[{"type":"text","text":"[{\"op\":\"update\",\"node\":{\"id\":\"btn_save\",\"state\":[\"pressed\"]}}]"}]}}
```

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
always remain JSON, whether a delta array or a fallback full tree; this option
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
5. Read the tool result (tree delta or replacement snapshot)
6. Repeat from step 3
```

The tool result contains a JSON UI tree delta (or a fallback full JSON tree) after the action was executed. On Linux Wayland, native click-by-ID replies
use a full snapshot after a relevant accessibility change from the target
application, or after a bounded observation deadline if no change arrives.
This reports the state observed, not proof that an application completed an
operation. On the stream API, JSON sessions receive delta packets or full tree
replacements; compact sessions always receive full compact replacements.

For accessibility text, use tree tools such as `metadesk_find` and
`metadesk_subtree`. The old `metadesk_screenshot` tool returned tree text,
not pixels. It is no longer listed, and calling it returns `Unknown tool`.
Screenshot capture over MCP is unavailable until the PNG image tool lands.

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
│  └─ Return tree delta or replacement                    │
├─────────────────────────────────────────────────────────┤
│  Platform HAL                                           │
│  ├─ A11y: AT-SPI2 (Linux), AXUIElement (macOS), UIA    │
│  └─ Input: uinput (Linux), CGEvent (macOS), SendInput   │
└─────────────────────────────────────────────────────────┘
```

## GNOME host prerequisites

The host enables GNOME desktop accessibility when an agent session needs it
and restores the previous setting after the last lease ends. To manage the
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
| **Partial tree** | Some Java apps, legacy toolkits | Use the available tree nodes; no MCP screenshot fallback |
| **No tree** | Games, custom GPU UIs | No accessibility tree or MCP screenshot fallback |
