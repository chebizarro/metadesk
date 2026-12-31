# Harness setup

These integrations connect the harness directly to the `metadesk_computer`
MCP tool. They do not enable the harness vendor's native computer-use tool;
for raw vendor SDKs see the [adapter libraries](../tools/computer-adapters/README.md).

> **Pre-release:** `--mcp-computer` is the Item 2 opt-in placeholder throughout
> these examples and the [bundle manifest](../packaging/mcpb/manifest.json).
> Replace it with the shipped flag if it changes. Local setup also depends on
> the Item 3 `--local` profile. The configuration below has not been qualified
> against a live desktop for this release.

Use a host build with capture and input, preferably on a dedicated test
desktop. Make sure OS screen capture and input permissions are granted and
local consent and stop controls are available. Keep normal tool approvals
enabled. Screenshots sent to the harness may also be sent to its model provider.

## Local desktop

The harness launches `metadesk-host --mcp --local --mcp-computer` over stdio
on the desktop it will control. This profile is not for HTTP and does not use
NIP-98. Arm only the intended display. For the CLI snippets below, use a POSIX
shell with `metadesk-host` on PATH:

```sh
MD_HOST="$(command -v metadesk-host)"  # or set an absolute path
MD_COMPUTER_FLAG=--mcp-computer       # ITEM 2 PLACEHOLDER
set -- "$MD_HOST" --mcp --local "$MD_COMPUTER_FLAG"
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
MD_COMPUTER_FLAG=--mcp-computer       # ITEM 2 PLACEHOLDER
MCP_URL=https://desktop.example.org/mcp
RELAY=wss://relay.example.org
metadesk-host --mcp-http 7710 --mcp-http-bind 127.0.0.1 \
  --mcp-public-url "$MCP_URL" --mcp-allow-host-list --relay "$RELAY" \
  "$MD_COMPUTER_FLAG"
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
      "args": ["--mcp", "--local", "--mcp-computer"]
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
      "args": ["--mcp", "--local", "--mcp-computer"]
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
