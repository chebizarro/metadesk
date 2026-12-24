# metadesk

FIPS-native remote desktop with native accessibility trees for AI agents and H.264 video for humans. Nostr keypairs as identity. Zero central authority.

## What is this?

metadesk lets AI agents and humans control remote desktops over the FIPS encrypted mesh network, using [nostrc's `fipsd`](https://github.com/chebizarro/nostrc/tree/master/fipsd), the C implementation of FIPS. Unlike traditional remote desktop tools, it gives AI agents direct access to the platform's native accessibility tree — the same semantic structure used by screen readers — so agents can read UI elements and interact by ID instead of parsing pixels.

**Two client modes, one host:**

| Mode | Transport | Interface |
|------|-----------|-----------|
| **Agent** | MCP (JSON-RPC 2.0) | Accessibility tree + named actions |
| **Human** | H.264 video stream | SDL2 window + Dear ImGui overlay |

Both modes connect to the same host daemon and can run simultaneously.

## Install

On Linux, or a Mac with Apple silicon:

```sh
curl -fsSL https://raw.githubusercontent.com/chebizarro/metadesk/master/install.sh | sh
```

[`install.sh`](install.sh) takes the newest [release](https://github.com/chebizarro/metadesk/releases) and installs what fits:

| System | Installed | Needs |
|---|---|---|
| Ubuntu 24.04 and 26.04, Debian 13, and systems based on them | host and client (`.deb`) | `sudo` |
| Fedora 44 | host and client (`.rpm`) | `sudo` |
| other Linux with glibc 2.39 or newer | client only, in `~/.local` | nothing |
| macOS 13 or newer, Apple silicon | `Metadesk.app` and `Metadesk Manager.app` | nothing |

To pass options, add them after `sh -s --`: `--dry-run` only says what it would do, `--portable` installs just the client without root on any Linux, `--manager` adds the graphical Manager on Linux (the `metadesk-manager` package on Ubuntu and Debian, a Flatpak elsewhere), `--version TAG` picks a release; `--help` lists the rest. Run it again to update. Downloads are checked against the release's `SHA256SUMS`. The packages are pre-releases and not signed. There is no Intel Mac package.

**Windows 11 ARM64:** The separately built, unsigned MSI includes the host,
viewer, NIP-46 signer backend and embedded mesh node. There is no qualified
x64 MSI. The Start-menu shortcuts do not select mesh; run the installed
executables with the options in the [embedded node guide](#embedded-node-no-daemon).
See the [Windows installer guide](packaging/windows/README.md) for signer
setup and direct-IP firewall requirements.

**macOS Homebrew prerelease (Apple silicon):** Once the personal tap is
published, see the [cask install and first-launch guide](packaging/homebrew/README.md).
The ad-hoc apps are not notarized; Homebrew does not remove macOS approval
requirements.

## Architecture

```
┌─────────────────────────────────────────────────┐
│  Clients                                        │
│  AI Agent (MCP stdio/HTTP)  │  Human (SDL2+ImGui)│
├─────────────────────────────────────────────────┤
│  libmetadesk (C17, cross-platform core)         │
│  ┌────────────┐ ┌────────────┐ ┌─────────────┐ │
│  │ Encode/    │ │ Agent      │ │ Session     │ │
│  │ Decode     │ │ A11y tree  │ │ Nostr auth  │ │
│  │ FFmpeg     │ │ Input HAL  │ │ NIP-44/51   │ │
│  └────────────┘ └────────────┘ └─────────────┘ │
├─────────────────────────────────────────────────┤
│  Platform HAL (compile-time selected)           │
│  Capture:  PipeWire │ ScreenCaptureKit │ DXGI   │
│  A11y:     AT-SPI2  │ AXUIElement      │ UIA    │
│  Input: portal/uinput│ CGEvent         │ SendInput│
├─────────────────────────────────────────────────┤
│  Transport: TCP over FIPS TUN (fd00::/8)        │
│  Identity:  secp256k1 keypair (Nostr nsec/npub) │
└─────────────────────────────────────────────────┘
```

## Components

| Binary | Description |
|--------|-------------|
| `metadesk-host` | Host daemon — captures screen, walks a11y tree, handles input injection |
| `metadesk-client` | Human video client — SDL2 display with ImGui overlay |
| `libmetadesk` | Shared library — all core logic, no UI dependencies |

## Building

### Prerequisites

**All platforms:** FFmpeg (≥6.0), libyuv, libsecp256k1, libwebsockets, cJSON, libb2, [nostrc](https://github.com/chebizarro/nostrc) (CI and packaging pin `e61df5198`; installed SDK requires libnostr ≥2.6.0)

**FIPS runtime:** nostrc's `fipsd` (0.1.0 or later), running as an external daemon with TUN enabled, `.fips` DNS/address derivation available, the control socket enabled, and peer discovery/reachability owned by FIPS. This is the only FIPS implementation metadesk targets; the pin used for the container mesh reference is recorded in [mesh-validation.md](deploy/containers/reference/mesh-validation.md).

**Linux additionally:** PipeWire (≥0.3.65), AT-SPI2 (≥2.48), libudev (≥252), D-Bus  
**macOS additionally:** ScreenCaptureKit (macOS 13+), Xcode command line tools

### Build

Choose one nostrc source, then build and test:

```bash
# Installed SDK (produced by packaging/linux/build-nostrc.sh)
PKG_CONFIG_PATH=/path/to/sdk/lib/pkgconfig meson setup build -Dnostrc_discovery=installed

# Or: dedicated CMake build tree
meson setup build -Dnostrc_root=/path/to/nostrc -Dnostrc_build_dir=/path/to/nostrc/_build

meson compile -C build
meson test -C build
```

### Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `client` | `true` | Build the human video client (requires SDL2) |
| `signer_nip46` | `false` | NIP-46 Nostr Connect remote signer |
| `signer_nip55l` | `false` | NIP-55L D-Bus local signer |
| `signer_nip5f` | `false` | NIP-5F Unix socket signer |
| `nostrc_discovery` | `auto` | Use installed nostrc pkg-config packages, or select `build-tree` and supply source/build paths |
| `nostrc_root` | `""` | Path to nostrc source tree (for uninstalled components) |
| `storage_profile` | `portable` | Where local secrets such as the embedded FIPS node key live: `portable` keeps owner-only files; `native` uses the OS secure store and falls back to the file where none is usable. Packaging scripts for OS packages set `native` |
| `fips_embedded` | `auto` | In-process FIPS node from nostrc's `libfipsnode` (found with pkg-config). Enables `--fips-mode embedded` in `metadesk-host` and `metadesk-client`; without it they use the external daemon for FIPS sessions |

## FIPS Runtime Setup

In daemon mode (the default), Metadesk does not run or manage FIPS. Install nostrc's `fipsd` (its packages also ship `fipsctl`), then start and configure it before starting `metadesk-host` or connecting with `metadesk-client`. See [Connecting by host identity](docs/host-resolution.md) for address forms, pins, and relay selection.

Required daemon capabilities for the current metadesk path:

- TUN adapter routing for `fd00::/8` and `.fips` address resolution.
- Control socket enabled for `show_status`, `show_peers`, and `show_sessions` readiness checks.
- Peer reachability configured in FIPS, either through static peers or Nostr rendezvous (`node.rendezvous.nostr.enabled`, `node.rendezvous.nostr.advert_relays` and `node.rendezvous.nostr.dm_relays`, `peers[].via_nostr`, and advertised UDP/TCP/Tor transports as appropriate).
- STUN, traversal signaling, relay adverts, retry/cooldown, ACLs, and mesh route maintenance handled by FIPS, not metadesk.

On Linux and macOS, metadesk looks for the daemon control socket in the `fipsd` client order unless overridden by metadesk configuration: `/run/fips/control.sock`, then `/var/run/fips/control.sock` on macOS, then `$XDG_RUNTIME_DIR/fips/control.sock`, then `/tmp/fips-control.sock`. The socket is normally mode `0770` and group `fips`; add the user running metadesk to that group and re-login if needed.

Readiness failures are reported before the TCP stream is opened:

- daemon unavailable or permission denied on the control socket;
- daemon error or non-ready TUN/control state;
- peer not configured or not discovered by the local FIPS daemon;
- peer present but route/session still converging before the bounded retry expires.

On Windows the FIPS daemon control endpoint is loopback TCP at
`127.0.0.1:21210` by default. `--fips-control PORT` takes a numeric port.
It provides routing hints, not proof of the daemon or peer's identity. It is
separate from the authenticated [host management named pipe](docs/host-management.md#endpoint-and-peer-trust).
See [Windows build and qualification](docs/testing/windows-build.md) for the
compile-only CI gate and the separate native fixture coverage.

### Embedded node (no daemon)

Built with `libfipsnode`, `metadesk-host` and `metadesk-client` can carry the FIPS node in their own process: no `fipsd`, no TUN adapter, no root or administrator rights. The [Windows ARM64 MSI](packaging/windows/README.md),
macOS DMG and Linux native packages include it. The Windows embedded node has
no relay rendezvous in this release (md-yxlk); use `--fips-mode embedded` and
`--fips-config FILE` with static peer addresses as described in the
[Windows packaging guide](packaging/windows/README.md). The Windows Start-menu
shortcuts do not select embedded mode.

On Linux and macOS, use the relay-rendezvous flow below:

```
metadesk-host   --fips-mode embedded --fips-stun stun:stun.example:3478   [signer and relay options]
metadesk-client --fips-mode embedded --fips-stun stun:stun.example:3478 --npub <host account npub>
```

In this flow, neither side needs to know the other's address or node beforehand: the two nodes meet through the relays metadesk already uses for this account's signaling (`--relay`).

- `--fips-stun URL` (repeatable, at least one) names the STUN server the node asks for its public address, which it needs in order to be found behind a NAT. None is built in: pick one you trust to see your IP address. The node then publishes a small advert under its own key on the `--relay` relays and accepts connection offers only from the one node named in the session being set up: the host admits the client's node when it accepts the session request, the client admits the host's node when it reads the acceptance, and each releases it when the session ends. Until then the node answers nobody. Two nodes behind the same NAT exchange their local addresses with each other so they can connect directly.
- For built-in rendezvous, configure at least one shared `--relay` on both sides that advertises NIP-1 and NIP-40 (event expiration) in its NIP-11 document and requires neither payment nor proof of work. `libfipsnode` probes the configured relays; the default signaling relay is not guaranteed to qualify, and metadesk does not substitute another relay. Host and client say at start-up whether their node can be found (`FIPS node rendezvous: on 1 of 1 relay, address advert accepted`). If no configured relay can carry built-in rendezvous, the host stays up in a degraded state and the client reports the unusable configuration; correct the relays and restart the host. With `--fips-config` they warn and can still try listed peers; if the node is on a relay but has no address to give, the warning points at the STUN server. This needs libfipsnode ABI 5 or newer: with an older library the node only logs `rendezvous startup failed` and sessions time out.
- `--fips-config FILE` replaces all of that with a `fipsd` YAML file (`transports`, `peers`, `node.rendezvous`) for static peers or other transports; it cannot be combined with `--fips-stun`. Its `tun`, `dns`, `node.control` and `node.native_api` sections are ignored.
- Known limit: with a libfipsnode older than ABI 5, a client closed and reopened within about half a minute can fail to reconnect on its first try (with ABI 5 it reconnects, in about nine seconds on loopback).
- The node has its own key, not the account key, so it works with every signer including remote ones. It is created on first use, one per role (host, client). Where it is kept depends on how metadesk was installed:
  - **OS packages** (`.deb`, the macOS app, the Windows installer; built with `-Dstorage_profile=native`): the OS secure store (Secret Service, Keychain, or DPAPI-protected storage) as a "Metadesk secret" item. On a machine with no usable secure store, such as a headless host with no unlocked keyring, it falls back to the owner-only file below and logs a warning saying so. If the store has no key yet when it becomes usable, that key moves into it and the file is removed. If the store already holds a key (a desktop machine where the host is sometimes started over SSH, say), the file is a second node identity used only while the store is out of reach; sessions work with either, but a peer that allow-lists the node by key sees two nodes.
  - **One-click installs** (AppImage, Flatpak, plain builds; `-Dstorage_profile=portable`, the default): an owner-only file, `fips-host/node.key` or `fips-client/node.key` under metadesk's state directory (`$XDG_STATE_HOME/metadesk` or `~/.local/state/metadesk`; `%LOCALAPPDATA%\metadesk` on Windows).

  The start-up log names the location used. The state directory may also hold the node's `peers.allow`, `peers.deny` and `hosts` files. Removing the key (the file, or the store item) gives that role a new node identity.
- Each side's account names its node in the encrypted session request and acceptance (`fips_node`). The client dials the node the host named; the host admits only the node the client named. The pinned TLS certificate and the one-use token are required as in every other mode.
- `--fips-mode auto` chooses at start-up and prints the choice: if a `fipsd` answers on its control socket (the default path, or `--fips-control`), it uses the daemon; otherwise it starts the embedded node, provided `--fips-stun` or `--fips-config` was given and the build has it. With `--bind`/`--host`, or with neither of those two options, it stays on the daemon path. `auto` is not the default yet.
- Both Managers validate the same FIPS preferences for new client connections.
  Use **Preferences** in the GTK Manager (GSettings when the schema is
  installed, otherwise the `[fips]` group in `manager.ini`), or see
  [macOS FIPS preferences](docs/manager-macos.md#fips-preferences). Choose
  `daemon`, `embedded` or `auto`; use an absolute configuration path or STUN
  servers, not both, when applicable. Invalid applicable settings stop the
  launch instead of changing transports. Explicit direct routes ignore these
  preferences. The settings are local, not synced with hosts or applied to
  the host service.
- `--fips-mode daemon` (the default) is the daemon path described above. `--fips-mode embedded` excludes `--bind`/`--host` and `--fips-control`.
- The two sides of a session need not use the same mode:
  - **Embedded client, daemon host.** A host behind `fipsd` names no node, so the client dials the node that carries the host account's own key, which is the daemon's. With the built-in configuration the client looks for it over the relays, so the host's daemon has to run Nostr rendezvous on one of them and accept the client's node (its discovery policy decides; the client's node key is not its account key). With `--fips-config`, list the daemon as a peer.
  - **Daemon client, embedded host.** The client checks local daemon health, sends the request, then dials the node the host's acceptance names. It does not wait for a route to the host account key before sending. The host answers only a node carrying the client account's key, so the client's daemon must run with that key. The daemon must also be able to find the host's node: by rendezvous on a shared relay, or with the node listed as a peer. If the host names no node either, the client stops with the usual peer set-up guidance.

  Both run in `meson test` against a stand-in for the daemon's mesh node, and have passed against a real `fipsd` and TUN device with statically listed peers on Linux (`tools/e2e/fips-mixed-daemon.sh`; see `docs/testing/e2e-matrix.md`). A daemon and an embedded node finding each other by relay rendezvous has not been run.

### Optional `fips-gateway`

`fips-gateway` is optional infrastructure for Linux LAN bridge deployments, shipped with nostrc's `fipsd` packages. It lets non-FIPS LAN hosts reach mesh destinations through a DNS proxy, virtual IPv6 pool, and nftables/proxy-NDP NAT rules managed by the FIPS gateway service. It is Linux-only, runs outside metadesk, reads FIPS `gateway.*` configuration, and has its own gateway control socket. metadesk does not start, stop, configure, or supervise `fips-gateway`, and does not assume ownership of its nftables or proxy-NDP lifecycle.

For normal metadesk host/client sessions, run `fipsd` on each participating Linux or macOS machine and let metadesk open TCP over the daemon-managed FIPS route. Use `fips-gateway` only when an operator intentionally wants a LAN segment bridged into the mesh.

## Usage

### Host (MCP agent mode)

```bash
# Start with MCP stdio transport (pipe to your AI agent)
metadesk-host --mcp

# Or with HTTP+SSE transport on port 7710
metadesk-host --mcp-http
```

### Host (video streaming)

```bash
# Start the host daemon (listens on port 7700)
metadesk-host
```

### Client (human)

```bash
# Connect to a host by Nostr public key
metadesk-client npub1<host-pubkey>
```

With a bound client role and explicit `--relay` configuration, use **Quick
connect** in the overlay to switch to a saved favorite or recent host without
restarting. Edit the address book in the manager. The overlay reads existing
recents but does not record the outcome of a switch; the manager records its
own launches. See [the managed-store documentation](docs/managed-store.md#sdl-quick-connect).

## Agent API (MCP)

metadesk exposes a [Model Context Protocol](https://modelcontextprotocol.io) server with 9 tools and 2 resources. Agents read the UI tree, invoke actions on element IDs, and receive deltas showing what changed.

### Tools

The nine tools and their parameters are documented in the
[Agent API Guide](docs/AGENT_API.md#tools) (the authoritative MCP surface).

### Resources

| URI | Description |
|-----|-------------|
| `metadesk://ui-tree` | Current accessibility tree (subscribable) |
| `metadesk://session-info` | Session state, capabilities, action count |

### Example Interaction

```jsonc
// 1. Initialize
→ {"jsonrpc":"2.0","method":"initialize","id":1,"params":{
     "protocolVersion":"2025-03-26",
     "clientInfo":{"name":"my-agent","version":"1.0"}}}

// 2. Read the UI tree
→ {"jsonrpc":"2.0","method":"resources/read","id":2,
   "params":{"uri":"metadesk://ui-tree"}}

// 3. Click a button by its accessibility node ID
→ {"jsonrpc":"2.0","method":"tools/call","id":3,
   "params":{"name":"metadesk_click","arguments":{"target_id":"btn_save"}}}
// ← Response includes the UI tree delta showing what changed
```

See [docs/AGENT_API.md](docs/AGENT_API.md) for the complete integration guide.

## Session Negotiation

Start with the host's public key, a [connection link or QR](docs/host-resolution.md#share-or-open-a-host-address),
or a NIP-05 name. The Managers can show private availability for saved hosts
and browse opt-in public announcements (see [discovery controls](docs/host-management.md#private-availability)).
Neither status grants access. With libfipsnode ABI 6 LAN support, the GTK and
macOS Managers can show **Seen on LAN** when a saved host's sealed private reply
names a node found on the local network. See [LAN discovery and its limits](docs/host-resolution.md#lan-discovery).

The client sends a fresh encrypted Nostr direct message to the verified host.
The host checks its [private allowlist and local denies](docs/access.md), or an
operator can approve a request in explicit attended mode. The acceptance names
the granted capabilities, certificate pin and one-use stream proof. The
client connects over FIPS or an explicitly configured direct route, verifies
the pinned TLS 1.3 certificate and binds before streaming. On loss, a retry
requires new authorization through [fresh negotiation](docs/stream-binding.md#transport-limits-and-recovery).

## Secret Storage

All cryptographic material is retrieved at startup from [1Password Connect](https://developer.1password.com/docs/connect/) and held in locked memory. No secrets are stored in config files or environment variables; configuration holds `op://` references only, never secrets.

## Testing

The test suite covers all core modules:

```bash
meson test -C build
```

```
 1/21 packet round-trip               OK
 2/21 JSON-RPC 2.0 message layer      OK
 3/21 session JSON + state machine    OK
 4/21 FIPS control socket client seam OK
 5/21 FIPS address derivation         OK
 6/21 signer abstraction              OK
 7/21 1Password Connect secrets       OK
 8/21 capture convenience API         OK
 9/21 action parse/encode             OK
10/21 bitrate controller AIMD         OK
11/21 MCP stdio transport             OK
12/21 a11y tree serialisation         OK
13/21 TCP stream transport            OK
14/21 agent action handler            OK
15/21 MCP server core                 OK
16/21 input injection                 OK
17/21 signed session log              OK
18/21 nostr NIP-44                    OK
19/21 IPC Unix domain sockets         OK
20/21 encode/decode round-trip        OK
21/21 MCP HTTP+SSE transport          OK
```

## Project Structure

```
metadesk/
├── src/
│   ├── core/           # libmetadesk — cross-platform core (per-file layout: spec §6)
│   ├── host/           # metadesk-host daemon
│   └── client/         # metadesk-client (SDL2 + ImGui)
├── tests/              # unit + integration suites
├── tools/              # Diagnostic utilities
├── imgui_vendor/       # Vendored Dear ImGui sources (client)
└── docs/               # Specification and API docs
```

The authoritative per-file layout (with every platform backend) lives in
[spec §6 Directory Structure](docs/metadesk-spec.md#6-directory-structure);
the tree above is a top-level orientation only.

## Documentation

- [Full Specification](docs/metadesk-spec.md) — architecture, wire formats, session negotiation, roadmap
- [Agent API Guide](docs/AGENT_API.md) — MCP integration with examples

## Status

**Pre-release — active development.** The core library and MCP agent interface are functional. Platform backends are implemented for Linux and macOS. Windows support is planned for Phase 3.

## License

metadesk is [MIT licensed](LICENSE), Copyright (c) 2026 Chris Daley
(project started 2026-04-13). Dependencies retain their own licenses; see
[Third-party notices](THIRD_PARTY_NOTICES.md). Bundled releases use LGPL-only
FFmpeg, hardware/OS H.264 encoders, and an optional separately downloaded
Cisco OpenH264 runtime, not bundled GPL codecs. Distro packages use system
FFmpeg under the distro's licensing.
