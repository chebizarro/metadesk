# Harness setup

These integrations connect the harness directly to the `metadesk_computer`
MCP tool. They do not enable the harness vendor's native computer-use tool;
for raw vendor SDKs see the [adapter libraries](../tools/computer-adapters/README.md).

> **Pre-release:** The local profile is implemented for macOS. Linux and
> Windows reject `--local`; they do not fall back to unguarded input.
> Interactive qualification is separate from the offline safety suite.

Use a host build with capture and input, preferably on a dedicated test
desktop. Make sure OS screen capture and input permissions are granted and
local consent and stop controls are available. Keep normal tool approvals
enabled. Screenshots sent to the harness may also be sent to its model provider.

## Local desktop

The harness launches `metadesk-host --mcp --local --mcp-computer` over stdio
on the desktop it will control. This profile is not for HTTP and does not use
NIP-98. The host asks for local consent, then arms the primary display (or
`--capture-output SEL`). Add exact bundle IDs with `--local-allow-app`; without
one, input is denied. For the CLI snippets, use a POSIX shell with
`metadesk-host` on PATH:

```sh
MD_HOST="$(command -v metadesk-host)"  # or set an absolute path
set -- "$MD_HOST" --mcp --local --mcp-computer --local-allow-app com.apple.TextEdit
MD_SERVER_NAME=metadesk-local
```

### Opt-in native safety checks (macOS)

Use a separate interactive desktop with a disposable TextEdit document. These
checks send real input; don't run them against a working desktop.

1. Start with Accessibility, Screen Recording or Input Monitoring withheld.
   Verify the host diagnoses the missing permission and does not serve MCP.
   Grant each permission to the host or its responsible launcher and restart.
2. Deny the host consent prompt and verify no MCP connection. Restart and
   allow consent. Verify the screenshot shows the selected display and the
   status panel remains visible over normal and fullscreen apps. Before
   resuming, try a harmless input action and check that the host denies it.
3. After focusing the fixture, press **Control–Option–Command–K** and release
   the chord. Send `type` with a harmless string. Check that nothing is typed
   until **Control–Option–Command–L** is pressed and released. Repeat without
   approving, then against an app not in the allowlist; neither should type.
   Check the preview and byte count before approving. A single `key` with
   `repeat` must show both values; a system shortcut must be denied without
   prompting, even in the allowlisted app.
4. Confirm `hold_key` on a letter in the disposable document. Move the
   physical mouse during the hold and verify key-up and the paused indicator.
   Repeat with a trackpad gesture if the macOS event tap exposes it. A new
   action must fail until explicitly resumed. Repeat with
   **Control–Option–Command–J**, then try to resume; input must stay revoked.
   Restart, repeat the hold and close stdin; verify the key is released and
   the indicator disappears.

See [attended local profile](AGENT_API.md#attended-local-profile) for the
host's authority and OS limits.

## Remote host

On the machine exposing the desktop, use the live host allowlist and grant
the agent's separate principal only `agent`, `input`, and `screenshot` as
needed. Enable those capabilities in the host policy and arm capture/input
locally. Follow [MCP authentication and screenshot grants](mcp-auth.md#screenshot-grants)
for provisioning. The example keeps the backend on loopback behind an existing
TLS reverse proxy; configure the reverse proxy so the exact public URL below
reaches this MCP endpoint without a redirect. NIP-98 signs requests, not the
screen data itself; do not expose screenshots over plaintext public HTTP.

```sh
MCP_URL=https://desktop.example.org/mcp
RELAY=wss://relay.example.org
metadesk-host --mcp-http 7710 --mcp-http-bind 127.0.0.1 \
  --mcp-public-url "$MCP_URL" --mcp-allow-host-list --relay "$RELAY" \
  --mcp-computer
```

On the **harness** machine, use the same exact URL. This example uses the saved
client-role signer. If that is not the intended identity, select a signer
explicitly as described in [mcp-proxy](mcp-auth.md#metadesk-host-mcp-proxy-md-ah914).
Do not put a private key or static signed NIP-98 headers in harness config.

```sh
MD_HOST="$(command -v metadesk-host)"
MCP_URL=https://desktop.example.org/mcp
set -- "$MD_HOST" mcp-proxy "$MCP_URL"
MD_SERVER_NAME=metadesk-remote
```

## Install in the harness

For CLI installation, first run **one** of the launcher snippets above in
the same shell.

### Claude Code

```sh
claude mcp add --transport stdio "$MD_SERVER_NAME" -- "$@"
claude mcp list
```

See [Claude Code MCP setup](https://code.claude.com/docs/en/mcp).

### Codex CLI

```sh
codex mcp add "$MD_SERVER_NAME" -- "$@"
codex mcp list
```

See [Codex MCP setup](https://developers.openai.com/codex/mcp).

### Gemini CLI

```sh
gemini mcp add --transport stdio "$MD_SERVER_NAME" -- "$@"
gemini mcp list
```

See [Gemini CLI MCP servers](https://geminicli.com/docs/tools/mcp-server/).

### Cursor

Merge **one** entry into `.cursor/mcp.json` in a trusted workspace or
`~/.cursor/mcp.json`. Replace the binary path and, for remote, the URL.
On Windows use an absolute path to `metadesk-host.exe` with JSON-escaped
backslashes.

```json
{
  "mcpServers": {
    "metadesk-local": {
      "command": "/absolute/path/to/metadesk-host",
      "args": ["--mcp", "--local", "--mcp-computer", "--local-allow-app", "com.apple.TextEdit"]
    },
    "metadesk-remote": {
      "command": "/absolute/path/to/metadesk-host",
      "args": ["mcp-proxy", "https://desktop.example.org/mcp"]
    }
  }
}
```

See [Cursor MCP setup](https://cursor.com/guides/coding-agent-mcp).

### VS Code

Use **MCP: Open User Configuration** or merge **one** entry into
`.vscode/mcp.json` in a trusted workspace. Replace the paths and URL as above.

```json
{
  "servers": {
    "metadesk-local": {
      "type": "stdio",
      "command": "/absolute/path/to/metadesk-host",
      "args": ["--mcp", "--local", "--mcp-computer", "--local-allow-app", "com.apple.TextEdit"]
    },
    "metadesk-remote": {
      "type": "stdio",
      "command": "/absolute/path/to/metadesk-host",
      "args": ["mcp-proxy", "https://desktop.example.org/mcp"]
    }
  }
}
```

See the [VS Code MCP configuration reference](https://code.visualstudio.com/docs/agents/reference/mcp-configuration).

## Check the connection

Confirm the harness lists `metadesk_computer`, then request
`{"action":"screenshot"}` on a harmless test desktop. Check that the model
receives an image, not only metadata. For a coordinate action, use pixels
in that delivered screenshot and its `screenshot_id`; do not guess when the
client drops or resizes images. For clients that drop inline images,
including Cline Next/SDK and Continue variants, try `"image_delivery":"resource_link"` and read the returned URI
using MCP `resources/read`. The client must support tool-result links and
binary resource contents; support varies by client and version. If that path
also drops the image, use accessibility tools where available rather than
guessing coordinates or writing an unprotected screenshot to disk.

The first result block is text containing JSON metadata. Only a full PNG
(inline or retrieved) with `coordinate_reference:true` can ground the next
pointer action. A zoom
image is for inspection, and `effect:"unverified"` is not proof that the task
succeeded. Stop on `isError:true`; do not automatically replay input.

`hold_key` and `left_mouse_down` require host stdio (not the HTTP proxy).
Omit both the coordinate and screenshot ID to press at the current or
last-injected pointer without moving it. If the mouse-down returns an
observation error after submission, the hold is cancelled; do not continue
the drag. With a streaming viewer, `human_active` means viewer input has
paused the agent; wait for the human to finish and observe again before
resuming. The host supports double-click, triple-click, cursor position, and hybrid
`observe`. Use `observe` to return a screenshot together with up to 50
accessibility marks. Pass a mark's `target_id` and the exact `screenshot_id`
from that observation to a pointer action. If a mark moves or the reference
expires, the host refuses the action. Do not fall back to the box or another
pixel coordinate. Native vendor calls still use pixel or normalized
coordinates, not mark IDs. In `--local` mode, both coordinate and target
actions are subject to the same allowlist and local confirmation rules. Do not
substitute another action when an action returns `unavailable`.

See the [desktop replay eval](testing/computer-use.md) for the isolated
qualification procedure.
