# Harness setup

These integrations connect the harness directly to the `metadesk_computer`
MCP tool. They do not enable the harness vendor's native computer-use tool;
for raw vendor SDKs see the [adapter libraries](../tools/computer-adapters/README.md).

> The computer tool is opt-in with `--mcp-computer`. The standalone stdio
> command is `metadesk-host --mcp --mcp-computer`; add `--local` only
> with a build that includes the local consent and stop profile (Item 3).
> These snippets have not been qualified against a live desktop.

Use a host build with capture and input, preferably on a dedicated test
desktop. Make sure OS screen capture and input permissions are granted and
local consent and stop controls are available. Keep normal tool approvals
enabled. Screenshots sent to the harness may also be sent to its model provider.

## Local desktop

The harness launches `metadesk-host --mcp --mcp-computer` over stdio
on the desktop it will control. Stdio does not use
NIP-98. Arm only the intended display before using input. For the CLI snippets below, use a POSIX
shell with `metadesk-host` on PATH:

```sh
MD_HOST="$(command -v metadesk-host)"  # or set an absolute path
set -- "$MD_HOST" --mcp --mcp-computer
MD_SERVER_NAME=metadesk-local
```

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
      "args": ["--mcp", "--mcp-computer"]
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
      "args": ["--mcp", "--mcp-computer"]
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
client drops or resizes images. Inline image delivery is the only adapter
mode in this phase. An image-dropping client is not qualified for pixel
control; use accessibility tools where available rather than sending images
as base64 text or writing them to an unprotected file.

The first result block is text containing JSON metadata. Only an inline PNG
with `coordinate_reference:true` can ground the next pointer action. A zoom
image is for inspection, and `effect:"unverified"` is not proof that the task
succeeded. Stop on `isError:true`; do not automatically replay input.

`hold_key` and `left_mouse_down` require host stdio (not the HTTP proxy).
Use `observe` to return a screenshot together with up to 50 accessibility
marks. Pass a mark's `target_id` and the exact `screenshot_id` from that
observation to a pointer action. If a mark moves or the reference expires,
the host refuses the action. Do not fall back to the box or another pixel
coordinate. Native vendor calls still use pixel or normalized coordinates,
not mark IDs.

See the [desktop replay eval](testing/computer-use.md) for the isolated
qualification procedure.
