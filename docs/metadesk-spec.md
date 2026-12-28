# metadesk — Project Specification
**v0.2 — DRAFT**

FIPS-native remote desktop and agent control plane. Nostr keypairs as identity. Platform-native accessibility trees for agent clients. H.264 video for human clients. Zero central authority.

| Field | Value |
|---|---|
| Project | metadesk |
| Organisation | Soul Factory / OpenClaw |
| Status | Phase 2 — implementation in progress |
| Phase 1 target | T7610 host (Linux) → dev laptop client (macOS), LAN |
| Language | C17/C++17 (C++ only for Dear ImGui overlay; Objective-C for macOS backends) |
| Build system | Meson |
| Target platforms | Linux, macOS, Windows |

---

## 1. Purpose & Scope

metadesk is a FIPS-native remote desktop system with two parallel client modes: a human video client and an agent semantic client. It uses Nostr keypairs (secp256k1) as the sole identity and access control mechanism, with FIPS providing encrypted mesh transport. There are no accounts, no central servers, no shared secrets beyond the node nsec.

The codebase is cross-platform from day one. Platform-specific functionality (screen capture, accessibility trees, input injection) is isolated behind stable C interfaces with per-platform backend implementations selected at compile time.

### 1.1 What This Project Is

- A screen capture and streaming host daemon (Linux, macOS, Windows)
- A human video client (SDL2 + Dear ImGui, all platforms)
- An agent semantic client consuming native accessibility trees over FIPS
- A Nostr-based session negotiation layer (NIP-44 encrypted DMs, NIP-51 allowlists)
- A thin integration with an external FIPS daemon for control-socket readiness checks and final TCP-over-FIPS stream transport

### 1.2 What This Project Is Not

- A general-purpose VPN (FIPS handles that layer)
- A replacement for FIPS itself (metadesk runs on top of the FIPS TUN interface and control socket)
- A vision-model computer use system (the native accessibility tree is the primary agent interface; authorized MCP callers can separately collect screenshots)

### 1.3 Non-Goals

- Audio streaming (deferred to a later phase)
- Multi-monitor selection (Phase 3)
- File transfer (Phase 3)

---

## 2. Architecture

### 2.1 Layer Diagram

```
┌────────────────────────────────────────────────────────────┐
│  Platform UI layer                                         │
│  Human: SDL2 window + Dear ImGui overlay (all platforms)   │
│  Agent: structured JSON / compact-text API               │
├────────────────────────────────────────────────────────────┤
│  C17 core  (libmetadesk — no UI deps)                      │
│  ┌──────────────┐  ┌──────────────┐  ┌────────────────┐   │
│  │ Frame pipeline│  │ Agent channel│  │ Session / auth │   │
│  │ capture HAL  │  │ a11y HAL     │  │ NIP-44 DMs     │   │
│  │ libyuv        │  │ tree delta   │  │ NIP-51 allowlst│   │
│  │ FFmpeg        │  │ input HAL    │  │ libsecp256k1   │   │
│  └──────────────┘  └──────────────┘  └────────────────┘   │
├────────────────────────────────────────────────────────────┤
│  Platform HAL backends (compile-time selected)             │
│  Capture:  PipeWire (Linux) │ ScreenCaptureKit (macOS)     │
│            DXGI (Windows)                                   │
│  A11y:     AT-SPI2 (Linux) │ AXUIElement (macOS)           │
│            UI Automation (Windows)                          │
│  Input:    uinput (Linux)  │ CGEvent (macOS)                │
│            SendInput (Windows)                              │
├────────────────────────────────────────────────────────────┤
│  Transport                                                  │
│  BSD sockets → FIPS TUN (fd00::/8 npub-derived IPv6)       │
│  FIPS daemon owns discovery, STUN, traversal, routes         │
├────────────────────────────────────────────────────────────┤
│  Identity                                                   │
│  secp256k1 keypair (Nostr nsec/npub)                        │
│  Stored in 1Password Connect — never in config files        │
└────────────────────────────────────────────────────────────┘
```

### 2.2 Process Model

The normal runtime uses an external FIPS daemon plus metadesk host/client processes. FIPS owns mesh discovery and reachability; metadesk owns remote-desktop capture, session authorization, packet formats, and the final TCP stream over the daemon-managed route.

| Process | Role | Key Dependencies |
|---|---|---|
| `fipsd` | External FIPS mesh daemon (nostrc's C implementation); owns TUN, `.fips` DNS/addressing, overlay discovery, STUN/NAT traversal, peer ACLs, retry/cooldown, and routes | nostrc `fipsd` 0.1.0 or later, run as system service or operator-managed process |
| `metadesk-host` | Capture, encode, a11y walk, session auth | FFmpeg + platform capture/a11y/input backends; local FIPS control socket access |
| `metadesk-client` | Human video client and/or agent transport endpoint | SDL2/ImGui for video; local FIPS control socket access |

### 2.2.1 External FIPS Runtime Contract

Daemon mode targets nostrc's `fipsd` (0.1.0 or later). Linux and macOS use a
Unix-domain control socket. Windows uses bounded TCP on `127.0.0.1:21210` by
default, or the numeric port configured with `--fips-control`. The Windows
control transport does not authenticate the daemon; readiness replies are
routing hints and cannot replace account authentication, pinned TLS, or the
stream proof. See [Windows qualification](testing/windows-build.md) for which
checks have run. Embedded FIPS and explicit direct TCP do not require the
external daemon. Daemon-mode requirements are:

- TUN adapter routing for `fd00::/8` and `.fips` DNS/address derivation.
- Control endpoint enabled, with `show_status`, `show_peers`, and `show_sessions` available for readiness checks.
- Peer reachability configured in FIPS, either by static peers or by Nostr overlay discovery (`node.rendezvous.nostr.enabled`, operator-selected `node.rendezvous.nostr.advert_relays` and `node.rendezvous.nostr.dm_relays`, `peers[].via_nostr`, and appropriate UDP/TCP/Tor advert settings).
- FIPS-owned overlay adverts, traversal signaling, STUN, UDP hole punching, retry/cooldown, ACLs, and mesh route maintenance.

On Linux and macOS, metadesk follows the FIPS client-side socket discovery order unless explicitly overridden: `/run/fips/control.sock` if `/run/fips` exists; `/var/run/fips/control.sock` on macOS and FreeBSD if `/var/run/fips` exists; `$XDG_RUNTIME_DIR/fips/control.sock` if `XDG_RUNTIME_DIR` is set and non-empty; then `/tmp/fips-control.sock`. Packaged services normally create a mode `0770`, group `fips` socket; users running metadesk must have permission to connect.

Before dialing the frame channel, metadesk distinguishes these readiness failures:

- daemon unavailable, socket missing, or permission denied;
- daemon returned an error or has non-ready TUN/control state;
- target npub is not configured or not discovered by the local FIPS daemon;
- target npub appears in FIPS state but has no usable link/session before the bounded readiness poll expires.

A locally derived `fd00::/8` address is only a deterministic address fallback. It is not proof that the daemon has discovered the peer or installed a route. The final TCP dial happens only after the local daemon reports suitable peer/session readiness.

### 2.2.2 Optional FIPS Gateway

`fips-gateway` is FIPS-owned infrastructure, not a metadesk component. It is useful when an operator wants unmodified LAN hosts to reach mesh destinations through a Linux gateway using a DNS proxy, virtual IPv6 pool, and nftables/proxy-NDP NAT rules. It is Linux-only, reads FIPS `gateway.*` configuration, exposes its own gateway control socket, and must be installed, configured, started, monitored, and upgraded outside metadesk.

Normal metadesk sessions do not require `fips-gateway`; run FIPS directly on the Linux or macOS machines participating in the metadesk session. metadesk must not add lifecycle control for `fips-gateway`, must not own gateway nftables/proxy-NDP setup, and must not treat a gateway as a substitute for local FIPS daemon readiness.

### 2.3 Platform HAL Interfaces

Three hardware abstraction interfaces isolate all platform-specific code. No platform headers appear outside their respective backend files.

#### 2.3.1 Capture HAL

```c
// src/core/capture.h
typedef struct MdCaptureBackend {
    int   (*init)(MdCaptureCtx *ctx, MdCaptureConfig *cfg);
    int   (*start)(MdCaptureCtx *ctx);
    int   (*get_frame)(MdCaptureCtx *ctx, MdFrame *out);
    void  (*release_frame)(MdCaptureCtx *ctx, MdFrame *frame);
    void  (*stop)(MdCaptureCtx *ctx);
    void  (*destroy)(MdCaptureCtx *ctx);
} MdCaptureBackend;

// Implemented by each backend:
MdCaptureBackend *md_capture_backend_create(void);
```

| Platform | Backend file | API used |
|---|---|---|
| Linux | `capture_pipewire.c` | PipeWire xdg-desktop-portal, DMA-BUF |
| macOS | `capture_screencapturekit.m` | ScreenCaptureKit (macOS 13+), Objective-C++ |
| Windows | `capture_dxgi.cpp` | DXGI Desktop Duplication, Direct3D 11 |

**Output selection** (`MdCaptureConfig.output`, host `--capture-output SEL`). The default (unset) is the primary display. A bare decimal is always an index into the backend's display list.

| Platform | `SEL` forms |
|---|---|
| Windows (DXGI) | `N` (index in DXGI enumeration order) or a GDI device name such as `\\.\DISPLAY2` (prefix optional, case-insensitive) |
| macOS (ScreenCaptureKit) | `N` (index in `SCShareableContent.displays` order), `id:N` (`CGDirectDisplayID`, decimal or `0x` hex; stable across reorders), or the display name as shown by `NSScreen.localizedName` (case-insensitive, must be unique) |
| Linux (PipeWire) | Not supported: the ScreenCast portal dialog picks the source, so the host rejects the flag |

An unknown or ambiguous selection fails capture and logs every available display with its index, id/name, size and desktop origin. After a successful start, `md_capture_get_output_rect()` reports the selected display's global desktop bounds. The host copies them into `MdInputConfig.output_*`, and `md_input_map_to_output()` maps the client's frame-relative pointer coordinates into that display. Without this mapping, clicks would land on the display at the desktop origin. Agent actions (`md_input_execute_action`) carry global accessibility coordinates instead. They are converted back to frame space, and a target that is not on the captured display is refused.

**Size cap** (`MdCaptureConfig.max_width`/`max_height`, host `--capture-max-size WxH`). This is for bandwidth-limited sessions. Frames are captured at the display's native pixels by default: backing pixels on macOS Retina, physical pixels on Windows, the compositor's monitor stream size on Linux. A cap scales the frame down to fit inside `WxH`:

- Aspect is kept (`md_capture_fit_size`): the binding side equals its cap and the other side is rounded.
- A frame is never scaled up.
- `0` leaves a side unbounded, so `1920x0` caps only the width.

A cap at the display's point size (`1512x982` on a 14" MacBook Pro) captures at point resolution. A cap is used instead of a scale divisor because it bounds encode cost the same way on any display density and leaves displays already within the cap untouched.

The output rectangle does not change. `md_input_map_to_output` already scales between the frame size (`screen_*`) and the rectangle (`output_*`), so input and agent actions need no change.

| Platform | Size cap |
|---|---|
| macOS (ScreenCaptureKit) | Supported. Scaled in hardware through `SCStreamConfiguration` width/height, and re-applied when the display changes mode |
| Windows (DXGI) | Supported (md-jie5). Each output's desktop image is scaled on the GPU before the staging copy by an area-averaging pixel shader (no aliasing at any ratio), so only the scaled image is read back. Rotation, "all" (the cap bounds the composed frame) and the composited pointer (drawn at its scaled position, shape scaled) follow. An unrotated single output stays zero-copy |
| Linux (PipeWire) | Supported (md-awgm). xdpw and mutter offer monitor streams at one fixed size, so format negotiation cannot shrink them. Each acquired SHM frame is box-filtered on the CPU (`md_capture_scale_frame`) into a backend-owned buffer, and `wait_size` publishes the fitted size. The PipeWire buffer stays borrowed until `release_frame`, as for an unscaled frame. Only frames the consumer takes are scaled. On the aarch64 reference VM, 1920×1080 to 1280×720 adds about 2 ms of delivery latency |

#### 2.3.2 Accessibility Tree HAL

```c
// src/core/a11y.h
typedef struct MdA11yBackend {
    int   (*init)(MdA11yCtx *ctx);
    int   (*get_tree)(MdA11yCtx *ctx, MdA11yTree *out);
    int   (*subscribe_changes)(MdA11yCtx *ctx, MdA11yChangeCb cb, void *userdata);
    void  (*destroy)(MdA11yCtx *ctx);
} MdA11yBackend;

MdA11yBackend *md_a11y_backend_create(void);
```

| Platform | Backend file | API used |
|---|---|---|
| Linux | `a11y_atspi.c` | AT-SPI2 (`libatspi-2.0`) |
| macOS | `a11y_axui.m` | `AXUIElement` / NSAccessibility (Objective-C++) |
| Windows | `a11y_uia.cpp` | UI Automation (`UIAutomationClient`) |

#### 2.3.3 Input Injection HAL

```c
// src/core/input.h
typedef struct MdInputBackend {
    int   (*init)(MdInputCtx *ctx);
    int   (*mouse_move)(MdInputCtx *ctx, int x, int y);
    int   (*mouse_button)(MdInputCtx *ctx, int button, int pressed);
    int   (*mouse_scroll)(MdInputCtx *ctx, int dx, int dy);
    int   (*key_event)(MdInputCtx *ctx, uint32_t keysym, int pressed);
    int   (*type_text)(MdInputCtx *ctx, const char *utf8);
    void  (*destroy)(MdInputCtx *ctx);
} MdInputBackend;

MdInputBackend *md_input_backend_create(void);
```

| Platform | Backend file | API used |
|---|---|---|
| Linux Wayland | `input_portal.c` | RemoteDesktop v2+ portal / libei ≥ 1.2, preferred by `auto` when available and initialized |
| Linux platform fallback / X11 | `input_uinput.c` | uinput (`/dev/uinput`) via ioctl; refuses known Wayland sessions before device creation |
| macOS | `input_cgevent.m` | `CGEventCreateMouseEvent` / `CGEventCreateKeyboardEvent` |
| Windows | `input_sendinput.cpp` | `SendInput` |

Linux `--input-backend portal|uinput|wayland` overrides never fall back;
`wayland` requires the optional wlroots build and an explicit socket. `auto`
probes RemoteDesktop only when `XDG_SESSION_TYPE=wayland`, then tries the
platform backend if portal discovery or initialization fails. X11, headless,
macOS and Windows keep their platform backend. Portal denial/revocation never
authorizes native input on Wayland: uinput rejects that session, and a lost
running portal session fails closed rather than switching backends.

Portal input currently has its **own** session and 0600 restore token
(`$XDG_STATE_HOME/metadesk/remote-desktop.token`, defaulting to
`~/.local/state/metadesk/remote-desktop.token`). Capture uses a separate
ScreenCast session/token: two permissions may be needed. Shared-session
consent, persistence and stream-to-EI `mapping_id` coordination are tracked by
**md-kmoa**. Do not claim paired consent or Flatpak qualification from native
input testing. See [portal input tests](testing/input-portal.md).

### 2.4 Component Boundary

The C++ core (`libmetadesk`) exposes a callback interface upward to the UI layer and calls downward only through the HAL interfaces. No platform headers appear in core headers. This allows headless operation for agent-only deployments and future UI layer replacement without touching the pipeline.

```c
// Core → UI callbacks (host side)
on_session_request(npub, capabilities)  // → allow/deny
on_frame_encoded(buf, len, pts)

// Core → UI callbacks (client side)
on_frame_decoded(buf, width, height, pts)
on_ui_tree_update(tree_delta_json)
on_session_state_change(state)

// UI → Core commands
cmd_connect(npub)
cmd_send_action(action_type, target_id, payload)
cmd_disconnect()
```

---

## 3. Wire Formats

> **Stability note:** Wire formats defined here are versioned. The `version` field is mandatory in all packet types. Breaking changes require a version increment. Do not change formats between Phase 1 and Phase 2 without incrementing.

### 3.1 Packet Structure (Frame Channel)

All packets on the frame channel use a simple TLV header followed by payload. Sent over a FIPS-addressed TCP stream (FIPS provides encryption; no additional encryption at this layer).

```c
// Frame channel packet header (16 bytes, little-endian)
struct MdPacketHeader {
    uint8_t  version;      // protocol version, currently 1
    uint8_t  type;         // MdPacketType enum
    uint16_t flags;        // reserved, set to 0
    uint32_t payload_len;  // bytes following this header
    uint32_t sequence;     // monotonic sequence number
    uint32_t timestamp_ms; // capture timestamp
};

typedef enum {
    MD_PKT_VIDEO_FRAME   = 0x01,
    MD_PKT_ACTION        = 0x02,
    MD_PKT_UI_TREE       = 0x03,
    MD_PKT_UI_TREE_DELTA = 0x04,
    MD_PKT_SCREENSHOT    = 0x05, /* reserved */
    MD_PKT_INPUT         = 0x06,  // raw human input, client → host (§3.1.1)
    MD_PKT_PING          = 0x10,
    MD_PKT_PONG          = 0x11,
    MD_PKT_SESSION_INFO  = 0x20,
} MdPacketType;
```

The `sequence` of every host → client packet comes from one per-stream counter, which restarts at 0 for each bound client.

#### 3.1.1 Raw Input Format (Client → Host) — `MD_PKT_INPUT`

The human video client forwards mouse and keyboard input as a little-endian binary payload (`src/core/input_event.h`):

```
offset 0   u8   kind        1 MOVE, 2 BUTTON (click), 3 WHEEL, 4 KEY (combo), 5 TEXT
                            6 BUTTON_DOWN, 7 BUTTON_UP, 8 KEY_DOWN, 9 KEY_UP, 10 KEY_REPEAT
offset 1   u8   detail      buttons: 1 left, 2 middle, 3 right; legacy KEY: modifier mask
offset 2   i16  x           MOVE/button events: frame x; WHEEL: dx
offset 4   i16  y           MOVE/button events: frame y; WHEEL: dy
offset 6   u16  text_len    key name or TEXT bytes that follow (at most 256)
offset 8   text_len bytes of UTF-8
then       u16  frame_w     the decoded frame the point was mapped onto:
           u16  frame_h     its size (0x0 when no frame is shown) and the
           u32  frame_seq   sequence of the video packet it was decoded from
```

MOVE and button-event points are pixels of the decoded frame that is on screen. The 8-byte frame tag after the text lets the host interpret a point against that frame, even when the host has changed geometry since (§9.3, md-383x). The host ignores bytes after the tag; they are reserved for later fields.

Compatibility: the tag was appended without a header `version` bump. The payload length tells the two forms apart, and a version bump would also break video for a mixed pair.

- A host built before the tag parses the 8-byte header and the text, then ignores the trailing tag. It maps points as it always did.
- A current host rejects a payload without the tag (`8 + text_len` bytes) and drops it, keys included. It does not guess the geometry of an untagged point.

The original frame-tag upgrade still requires compatible video/geometry peers.
Held input is a separate, additive v1 extension:

- The viewer offers optional boolean `input_edges: true` in its session
  request. The host echoes true in the authenticated acceptance only if
  offered and INPUT is granted. Missing/false means legacy; a viewer rejects
  an unsolicited true or an echo without INPUT. Bind and ACK are unchanged.
- Only when echoed does a viewer send button/key edges. A new viewer with
  an old host sends one legacy click per mouse down and key combos with the
  legacy modifier mask. An old viewer with a new host does the same. No
  event is sent in both formats. The host ignores unnegotiated edge kinds
  and applies the same INPUT authorization to every kind.
- A button down maps its point as before. An up uses its point if it still
  maps, otherwise releases at the current pointer location (the viewer can
  send `(-1,-1)` for a positionless up). Orphan ups and duplicate downs
  do nothing. Key edges use the key name, zero detail and no coordinates.
  In edge mode the viewer sends physical US positions, including punctuation
  and distinct left/right modifiers. F1 and Escape remain local controls.
- Each SDL repeat for a still-held key other than a modifier or lock emits
  `KEY_REPEAT` (kind 10, key name, zero detail and no coordinates). This is a
  one-shot event, not a new down, tap, or repeat lease. The host requires an
  active INPUT grant and that the named key is still in its held set. Windows
  sends another down without an intervening up; macOS posts a CGEvent down
  marked as autorepeat. Linux uinput and GNOME portal ignore kind 10: uinput
  exposes `EV_REP`, and the compositor/toolkit handles repeat for held portal
  keys. This keeps repeat at a single source per backend.
- Windows/macOS software repeat follows the viewer's configured delay and
  rate. It incurs link latency and can show jitter; it never schedules more
  events on the host if the input stream stalls. Linux keeps its native
  timing and stops on release or the existing receive-silence teardown.
  `8129a78` hosts safely ignore unknown kind 10; old edge viewers do not send
  it, so explicit repeat on Windows/macOS needs both peers updated. Peers
  without `input_edges` keep legacy SDL repeats and the TEXT operation is
  unchanged.
- The viewer releases its pointer holds on window leave or overlay pointer
  capture, and its key holds on overlay keyboard capture. Focus loss,
  local overlay shortcuts, and deliberate disconnect release both. A held
  key/button is not reasserted on focus return or reconnect. The host
  releases buttons first, then keys in reverse press order on grant loss,
  cancellation/revocation, disconnect, receive-silence expiry (6 seconds),
  and shutdown. The reliable ordered stream carries every transition; no
  separate input heartbeat is needed. The host stops admitting input if
  its backend reports a teardown release failure.
- Agent actions and MCP remain atomic, without new persistent primitives.
  This keeps hold ownership tied to a live human stream, not to independent
  RPC calls. An atomic combo does not release a key the viewer already holds;
  a click on an already held button is refused.

### 3.2 Action Format (Agent → Host)

Actions are JSON-encoded, sent as `MD_PKT_ACTION` payload. JSON prioritises debuggability and LLM readability over throughput — actions are low-frequency.

```json
{
  "v": 1,
  "action": "click",
  "target_id": "node_42",
  "payload": {
    "text": "hello",
    "keys": ["ctrl", "s"],
    "dx": 0,
    "dy": 3,
    "region": [x, y, w, h]
  }
}
```

Valid action values: `click`, `dbl_click`, `right_click`, `type`, `key_combo`, `scroll`, `focus`, `set_value`.

The legacy `screenshot` token still parses for compatibility but execution
fails as unsupported. It does not capture pixels or produce an action update.

`target_id` is omitted for `key_combo`. `payload` fields are action-specific.

Primary `click` by ID requires the input grant and a ready input capability.
The guarantee depends on the host session:

| Host | Check and action |
|---|---|
| Windows | Fresh element centre and exact UI Automation `ElementFromPoint` runtime ID, then coordinate pointer input. The hit is a snapshot; the desktop can change before input. |
| macOS | System-wide AX point hit at the fresh centre, rechecked against the ID before `AXPress` on that exact element. No pointer fallback. |
| GNOME X11 | Active output, topmost X11 client correlated to the AT-SPI toplevel, and a toolkit hit at the current centre of a sensitive target. GTK4 uses window-relative geometry correlated to the native 1:1 client area; an inert label directly inside the named button counts as part of that button. The X11 hit is rechecked before exact-element AT-SPI activation. No pointer fallback. |
| GNOME Wayland | Exact live AT-SPI application and element ID, positive showing/visible/sensitive states, no reported minimisation, and the centre inside the toplevel and available ancestor bounds. Direct AT-SPI activation; **desktop placement and occlusion are unverified**. No pointer fallback. |

Both GNOME paths require the toolkit to report `SENSITIVE`; `ENABLED`
alone does not establish that the user can operate the control, and is not
required in addition to `SENSITIVE` (GTK4 does not publish it).
Providers that publish neither state are refused. An exact-element Action
must still be available.

On Wayland, the ID binds the target to the same unique AT-SPI bus name and
object path in the live application tree. An inactive window can be eligible: focus does not establish
visibility, and requiring focus would prevent background activation.
The host refuses locally clipped/off-screen centres, but cannot tell whether
a compositor places the entire window off a visible output or covers it.
State checks rely on what the toolkit exposes; absent required positive
states or missing/ambiguous identity, bounds or action cause refusal. A
covered but otherwise eligible control may activate. The host logs
`path=atspi-action-occlusion-unverified` on success. MCP appends a
guarantee text item without changing the tree/delta text; JSON wire updates
add `"action_guarantee":"occlusion-unverified"` to the full-tree envelope or
first delta entry. Compact wire updates have no metadata slot and stay
unchanged. This metadata applies to the action that produced the update,
not to the tree or later actions.

Linux `dbl_click`, `right_click` and `focus` by ID still require a
verified global hit and are refused without one. Explicit coordinate
actions are unchanged.

### 3.3 UI Tree Formats

Two formats are defined. The host sends whichever the client negotiated during session setup. Both formats are platform-agnostic — the HAL normalises all platform accessibility APIs into a common node model before serialisation.

#### Role vocabulary

Canonical role names come from `src/core/a11y_vocab.h`. Backends normalise native
and AT-SPI role names at the boundary. `metadesk_find` accepts aliases such as
`frame` for `window` and `push button` for `button`.

#### 3.3.1 Full tree (structured JSON) — `MD_PKT_UI_TREE`

```json
{
  "v": 1,
  "ts": 1700000000000,
  "root": {
    "id": "node_1",
    "role": "window",
    "label": "gedit - untitled",
    "state": ["visible", "active"],
    "bounds": { "x": 0, "y": 0, "w": 1920, "h": 1080 },
    "children": []
  }
}
```

#### 3.3.2 Compact interactable list — token-efficient

```
v1 ts:1700000000000
WIN[1] gedit - untitled
  BTN[42] Save *enabled*
  BTN[43] Undo *enabled*
  TXT[44] <focused> 'Hello world...'
  MNU[45] File
  MNU[46] Edit
```

#### 3.3.3 Delta packets — `MD_PKT_UI_TREE_DELTA`

JSON sessions receive JSON delta arrays in `MD_PKT_UI_TREE_DELTA`, carrying changed nodes with an `"op"` field: `"add"` | `"remove"` | `"update"` (or a full JSON snapshot when a delta is unavailable or too large). Compact sessions receive a full compact snapshot replacement in `MD_PKT_UI_TREE` after each action; compact deltas are not supported.

---

## 4. Session Negotiation

### 4.1 Flow

1. Resolve and verify the host account. When using a FIPS daemon, check local
   daemon health before signaling, not the route to the host account.
2. Send a fresh, correlated v1 `session_request` in a sealed NIP-17 direct
   message (DM). The host checks live delivery, freshness and authorization.
   If accepted, it replies with `session_accept` naming the same request ID,
   the session and grant, a certificate pin and a one-use stream token.
3. Use an explicit TCP route or the FIPS node named by the acceptance (the
   pinned account key if no node is named). Verify the pinned TLS 1.3
   certificate before sending `session_bind` in `MD_PKT_SESSION_INFO`.
   The host checks the exact grant before consuming the token and sending a
   token-free ACK. The client verifies it before using the stream.
4. After transport loss, a reconnect starts again with a new request and
   proof, not a resumed grant. See [stream binding](stream-binding.md) for
   correlation, deadlines, retry and mixed-version rules, and
   [host resolution](host-resolution.md) for relay routing.

The [local Manager launch protocol](stream-binding.md#local-manager-launch-protocol)
is version 3; network session messages and framing remain v1. After losing a
bound session, the Manager shows **Retrying** with **Disconnect** available.
It returns to Connected only after a fresh bind ACK, or displays the terminal
reason if recovery ends. The Manager and its video client must use the same
launch version.

#### Slow host startup and consent

`session_request` may advertise `startup_wait: true`. The signed request's
`issued_at`/`expires_at` still fence **ingress** and the attended approval
inbox (10 seconds with the viewer's default timeout). The host must claim a
fresh, authorised reservation and record its startup deadline before sending
a correlated NIP-17 `session_pending` (v1, `request_id`, `startup_until`). It
requires relay acknowledgement before starting slow capture or route setup.
If acknowledgement fails, it attempts a correlated refusal bearing the same
deadline: the viewer may already have received the interim.
The deadline covers the configured consent budget plus bounded startup and
reply time, at most 240 seconds from request issuance. It does not extend
the signed request itself or permit replay after a restart.

A viewer only arms the extension from a live notice from its expected host,
matching its outstanding request and received before its original monotonic
deadline. Repeats cannot renew it. A late `session_accept` or
`session_reject` must echo the same `startup_until`. A final reply received
within the original deadline can arrive before the interim on another
relay. Final acceptance still rechecks the grant, role, capture/output and
TLS; the pinned TLS bind still consumes a separate short-lived one-use
proof. An approved reservation can be cancelled/revoked during startup.

| Viewer | Host | Behaviour |
|---|---|---|
| New | New | Displays waiting for host approval/startup, then accepts or reports a correlated refusal or deadline expiry. |
| New | Old | The old host ignores the opt-in; the original request deadline and replies still apply. |
| Old | New | No interim or extension; original deadline and v1 reply shape still apply. |

A portal deadline or local cancellation is reported as a refusal, not as
no response. No authenticated answer before the initial client deadline is
reported as no answer (unreachable or not yet approved). Session/agent
implementations use the same pending and reject JSON. Standalone MCP HTTP
and stdio do not negotiate a Nostr desktop stream or run capture consent;
their HTTP authentication/transport errors remain separate.

### 4.2 Access Control

- The host's private NIP-51 allowlist (kind 30000) grants capabilities per
  client key. Remembered admission requires loaded policy and a positive
  intersection of the requested, listed and locally supported capabilities.
  Unattended requests without a grant get no signed reply. Explicit attended
  mode permits local operator approval, including **Allow Once**.
- Each winning policy replacement is enforced as it is applied. Removal,
  zero grants, or an unreadable or review-only winner invalidate remembered
  authority. A reduction before bind aborts the negotiation; after bind it
  narrows a `live_grants` stream or disconnects a legacy client. Increases
  never widen a bound stream. A relay outage alone does not revoke a bound
  grant; new remembered admissions require loaded policy. Allow Once is
  independent of remembered policy.
- A local management removal denies that client here before relay publication.
  A remote re-add does not override a still-present local block. An opted-in
  client stops automatic retry if it receives the authenticated `session_end`
  revocation notice; the notice is best-effort, not a condition of enforcement.
  See [headless session access](access.md) for grant syntax, local durability
  and **Allow Again**. Discovery never confers authority.
- Metadesk uses kind **37474** for opt-in public host announcements. A NIP to
  register the kind is being drafted (`md-84ok.24`); the kind is not registered.
  See [host management](host-management.md#public-announcement) for the format
  and expiry rules.

### 4.3 Ports

| Port | Protocol | Purpose |
|---|---|---|
| 7700 | TCP over FIPS | Frame channel (video + agent tree + actions) |
| 7701 | UDP over FIPS | Reserved for future low-latency action channel |
| 2121 | UDP | FIPS daemon transport (`fipsd` default) |

---

## 5. Dependencies

Dependencies are grouped by scope: cross-platform (required on all targets) and platform-specific (compiled only on the relevant platform).

> **Version policy:** All versions below are minimum versions tested against the Phase 1 target environments (T7610 Ubuntu 24.04, macOS 13 Ventura). Vendor or pin only if a system package is unavailable or outdated.

### 5.1 Cross-Platform Dependencies

Required on Linux, macOS, and Windows.

| Library | Min Version | Role | Notes |
|---|---|---|---|
| FFmpeg (`libavcodec`, `libavutil`) | ≥ 6.0 | H.264 encode and decode | Homebrew / vcpkg on non-Linux |
| `libyuv` | ≥ r1845 | Colorspace conversion | vendor from chromium/libyuv if no package |
| `nostrc` | — | Nostr C library: events, keys, relay pool, NIP-44/17/51 | github.com/chebizarro/nostrc |
| `libgo` | — | Go-style concurrency runtime (channels, goroutines, waitgroups) | bundled with nostrc |
| `libsecp256k1` | ≥ 0.3.2 | Nostr keypair ops, NIP-44 ECDH | Transitive via nostrc |
| `SDL2` | ≥ 2.28 | Human client frame display | Homebrew: `sdl2` |
| Dear ImGui | ≥ 1.90 | Human client overlay UI | vendor as submodule |
| `cJSON` | ≥ 1.7.17 | JSON encode/decode for wire formats | Homebrew: `cjson` |
| `libb2` / blake2 | ≥ 0.98 | Session ID generation | Homebrew: `b2-sum` or vendor |

### 5.2 Platform-Specific Dependencies

#### Linux

| Library | Min Version | Role | Acquire |
|---|---|---|---|
| `libpipewire-0.3` | ≥ 0.3.65 | Screen capture (capture HAL backend) | `apt: libpipewire-0.3-dev` |
| `libatspi-2.0` | ≥ 2.48 | Accessibility tree (a11y HAL backend) | `apt: libatspi2.0-dev` |
| `libudev` | ≥ 252 | uinput device creation (input HAL backend) | `apt: libudev-dev` |

#### macOS

| Framework | Min OS | Role | Notes |
|---|---|---|---|
| ScreenCaptureKit | macOS 13.0 | Screen capture (capture HAL backend) | System framework, no install needed |
| NSAccessibility / AXUIElement | macOS 10.10 | Accessibility tree (a11y HAL backend) | System framework, no install needed |
| CGEvent / CoreGraphics | macOS 10.6 | Input injection (input HAL backend) | System framework, no install needed |

macOS backend files are Objective-C++ (`.m` / `.mm`). Meson must enable `objcpp` for these targets.

> **macOS permission requirements:** ScreenCaptureKit requires Screen Recording permission. AXUIElement requires Accessibility permission. Both must be granted to the host in System Settings → Privacy & Security (Accessibility is **Device Control and Data Access** on macOS 27). The host launched from the app bundle is listed as **Metadesk**; a host started from a terminal is attributed to the terminal app. For headless daemon use, see OQ-6 and OQ-7.

#### Windows

| API | Min OS | Role | Notes |
|---|---|---|---|
| DXGI Desktop Duplication | Windows 8 | Screen capture (capture HAL backend) | System API, no install needed |
| UI Automation | Windows 7 | Accessibility tree (a11y HAL backend) | System API, no install needed |
| `SendInput` (Win32) | Windows XP | Input injection (input HAL backend) | System API, no install needed |

### 5.3 Meson Platform Selection

```meson
# Platform HAL backend selection
if host_machine.system() == 'linux'
  capture_src  = 'src/core/capture_pipewire.c'
  capture_deps = [dependency('libpipewire-0.3')]
  a11y_src     = 'src/core/a11y_atspi.c'
  a11y_deps    = [dependency('atspi-2')]
  input_src    = 'src/core/input_uinput.c'
  input_deps   = [dependency('libudev')]

elif host_machine.system() == 'darwin'
  add_languages('objcpp', required: true)
  capture_src  = 'src/core/capture_screencapturekit.m'
  capture_deps = []
  a11y_src     = 'src/core/a11y_axui.m'
  a11y_deps    = []
  input_src    = 'src/core/input_cgevent.m'
  input_deps   = []
  add_project_link_arguments(
    '-framework', 'ScreenCaptureKit',
    '-framework', 'CoreGraphics',
    '-framework', 'AppKit',
    language: ['c', 'cpp', 'objcpp']
  )

elif host_machine.system() == 'windows'
  capture_src  = 'src/core/capture_dxgi.cpp'
  capture_deps = []
  a11y_src     = 'src/core/a11y_uia.cpp'
  a11y_deps    = []
  input_src    = 'src/core/input_sendinput.cpp'
  input_deps   = []
endif
```

### 5.4 Build Invocation

```bash
# Linux
meson setup build --buildtype=debugoptimized
ninja -C build

# macOS (Homebrew deps)
PKG_CONFIG_PATH="$(brew --prefix)/lib/pkgconfig" \
  meson setup build --buildtype=debugoptimized
ninja -C build

# Produces (all platforms):
#   build/metadesk-host    — host daemon
#   build/metadesk-client  — human video client
#   build/libmetadesk.so   — shared core (.dylib on macOS, .dll on Windows)
```

---

## 6. Directory Structure

```
metadesk/
├── meson.build
├── meson_options.txt
├── src/
│   ├── core/                           # libmetadesk (no UI, no platform headers in .h files)
│   │   ├── capture.c/h                 # capture HAL interface
│   │   ├── capture_pipewire.c          # Linux backend (PipeWire)
│   │   ├── capture_screencapturekit.m  # macOS backend (ScreenCaptureKit)
│   │   ├── capture_dxgi.cpp            # Windows backend (DXGI)
│   │   ├── a11y.c/h                    # accessibility tree HAL + compact/JSON serializers
│   │   ├── a11y_atspi.c               # Linux backend (AT-SPI2)
│   │   ├── a11y_axui.m                # macOS backend (AXUIElement)
│   │   ├── a11y_uia.cpp              # Windows backend (UI Automation)
│   │   ├── input.c/h                   # input injection HAL interface
│   │   ├── input_uinput.c             # Linux backend (uinput)
│   │   ├── input_cgevent.m            # macOS backend (CGEvent)
│   │   ├── input_sendinput.cpp        # Windows backend (SendInput)
│   │   ├── encode.c/h                 # FFmpeg encode pipeline (cross-platform)
│   │   ├── decode.c/h                 # FFmpeg decode (cross-platform)
│   │   ├── bitrate_ctrl.c/h           # AIMD adaptive bitrate controller
│   │   ├── session.c/h               # session state machine + JSON payloads
│   │   ├── session_log.c/h           # signed Nostr session event log (M2.4)
│   │   ├── nostr.c/h                 # NIP-17 DMs, NIP-51 allowlist, relay pool
│   │   ├── signer.c/h                # pluggable signer abstraction (direct-key, NIP-46, NIP-55L, NIP-5F)
│   │   ├── agent.c/h                 # agent action handler + tree serializer
│   │   ├── action.c/h                # action parse/encode (click, type, scroll, key)
│   │   ├── packet.c/h                # wire format encode/decode
│   │   ├── stream.c/h                # TCP stream transport + keepalive
│   │   ├── ipc.h + ipc_unix.c/ipc_win32.c  # Unix/Win32 domain socket IPC
│   │   ├── jsonrpc.c/h               # JSON-RPC 2.0 message layer
│   │   ├── mcp_server.c/h            # MCP server core (tool/resource registry)
│   │   ├── mcp_tools.c/h             # MCP tool implementations
│   │   ├── mcp_resources.c/h         # MCP resource implementations
│   │   ├── mcp_bridge.c/h            # MCP bridge (a11y + input → MCP server)
│   │   ├── mcp_http.c/h              # MCP HTTP+SSE transport
│   │   ├── mcp_stdio.c/h             # MCP stdio transport
│   │   ├── fips_addr.c/h             # FIPS fd00::/8 address derivation
│   │   ├── fips_control.c/h          # FIPS daemon control socket client
│   │   ├── secrets.c/h               # 1Password Connect integration
│   │   └── platform.h                # platform detection macros
│   ├── host/                          # metadesk-host daemon
│   │   └── main.c
│   ├── client/                        # metadesk-client (human video client)
│   │   ├── main.c
│   │   ├── render.c/h                # SDL2 frame display + HiDPI scaling
│   │   └── ui.cpp/h                  # Dear ImGui stats overlay
├── subprojects/
│   └── imgui/                         # Dear ImGui vendored
├── tests/                             # 25+ unit test executables
│   ├── test_packet.c                  # wire format round-trip
│   ├── test_atspi.c                   # a11y tree serialisation + compact format + delta patching
│   ├── test_nostr.c                   # NIP-44 encrypt/decrypt + allowlist
│   ├── test_session.c                 # session JSON + state machine + tree format negotiation
│   ├── test_session_log.c             # signed session log ring buffer
│   ├── test_signer.c                  # signer abstraction (+ NIP-46/55L/5F integration tests)
│   ├── test_agent.c                   # agent action handler
│   ├── test_action.c                  # action parse/encode
│   ├── test_stream.c                  # TCP stream transport
│   ├── test_encode.c                  # encode/decode round-trip
│   ├── test_input.c                   # input injection
│   ├── test_capture.c                 # capture convenience API
│   ├── test_stun.c                    # STUN binding discovery
│   ├── test_punch.c                   # UDP hole punch
│   ├── test_turn.c                    # TURN relay client
│   ├── test_publish.c                 # NAT endpoint publication
│   ├── test_bitrate_ctrl.c            # AIMD bitrate controller
│   ├── test_mcp.c                     # MCP server core
│   ├── test_mcp_stdio.c              # MCP stdio transport
│   ├── test_mcp_http.c               # MCP HTTP+SSE transport
│   ├── test_jsonrpc.c                # JSON-RPC 2.0 messages
│   ├── test_ipc.c                    # Unix domain sockets
│   ├── test_fipsnat_ipc.c            # fips-nat IPC protocol
│   ├── test_fips_addr.c              # FIPS address derivation
│   └── test_secrets.c                # 1Password Connect secrets
├── tools/
│   ├── capture_frame.c               # single-frame capture utility
│   ├── encode_roundtrip.c            # encode/decode benchmark
│   └── atspi_dump.c                  # a11y tree dump utility
└── docs/
    ├── AGENT_API.md                  # agent client integration guide
    └── metadesk-spec.md              # this document
```

---

## 7. Secret Storage & Signer Abstraction

> **Hard rule:** No secrets in config files, environment variables, or on-disk key files. Cryptographic material is managed through a pluggable signer abstraction (`signer.h`) that supports multiple backends without exposing keys to metadesk.

### 7.1 Signer Backends

| Backend | Key Location | Transport | Use Case |
|---|---|---|---|
| `direct-key` | In-process memory | None (local secp256k1) | 1Password Connect retrieval, testing |
| `NIP-46` | Remote bunker | Relay (kind:24133 RPC) | Signing delegation to remote device |
| `NIP-55L` | Local daemon | D-Bus IPC | Linux desktop signer daemon |
| `NIP-5F` | Local daemon | Unix domain socket | Cross-platform local signer |

All signer operations (get_pubkey, sign_event, nip44_encrypt, nip44_decrypt) dispatch through a vtable. Remote backends never expose the key to metadesk. Auto-detection tries NIP-5F → NIP-55L in order.

### 7.2 1Password Connect (Legacy Fallback)

When no signer backend is available, the direct-key backend retrieves the nsec from 1Password Connect at startup and holds it in locked memory.

| Secret | 1Password Item | Used By |
|---|---|---|
| FIPS node nsec | `op://metadesk/fips-node/nsec` | metadesk-host legacy direct-key fallback |
| 1Password Connect token | `op://metadesk/1pc/token` | secrets.c bootstrap only |

---

## 8. Roadmap

### 8.1 Phase Summary

| Phase | Goal | Timeline |
|---|---|---|
| 1 | PoC — T7610 Linux host, macOS laptop client, LAN | 3–6 weeks |
| 2 | Dogfood — OpenClaw agent fleet over external FIPS daemon reachability | 2–3 months |
| 3 | Product — Windows support, external users (contingent) | TBD |

### 8.2 Phase 1 Milestones ✅

All Phase 1 milestones are complete.

- ✅ **1.1** Meson scaffold — builds cleanly on Linux and macOS, all cross-platform deps linked, HAL stub implementations compile on both platforms
- ✅ **1.2** Linux capture — PipeWire portal frame to disk, DMA-BUF path confirmed on P40
- ✅ **1.3** macOS capture — ScreenCaptureKit frame to disk on dev laptop
- ✅ **1.4** Encode/decode round-trip — FFmpeg H.264 encode → SDL2 display, latency measured on both platforms
- ✅ **1.5** Raw socket streaming — UDP packetizer, frame delivery Linux → macOS over LAN
- ✅ **1.6** FIPS integration — replace raw socket with `fd00::npub` IPv6 peer address
- ✅ **1.7** Linux input forwarding — uinput mouse + keyboard keysym injection
- ✅ **1.8** macOS input forwarding — CGEvent mouse + keyboard
- ✅ **1.9** Linux AT-SPI2 tree walker — serialize full tree, send as `MD_PKT_UI_TREE`
- ✅ **1.10** macOS AXUIElement tree walker — same output format as AT-SPI2 backend
- ✅ **1.11** Agent action handler — receive `MD_PKT_ACTION`, dispatch through input HAL
- ✅ **1.12** Dear ImGui overlay — latency display, connection status, disconnect button

### 8.3 Phase 2 Milestones

- ✅ **2.1** Nostr session signaling — NIP-44 request/accept, NIP-51 allowlist, CLI connect tool. Pluggable signer abstraction with NIP-46, NIP-55L, and NIP-5F backends.
- ✅ **2.2** ~~legacy fips-nat daemon~~ — superseded by FIPS-owned discovery/traversal; removed from the tree (2026-09)
- ✅ **2.3** MCP agent interface — JSON-RPC 2.0 tool/resource server, stdio + HTTP+SSE transports
- ✅ **2.4** Agent monitoring mode — headless host, auto-accept allowlisted npubs, local signed session log (kind 1078). Relay copies are off by default.

  `metadesk-host --publish-session-log` opts in to best-effort copies on the configured relays. A relay copy is a host-signed, application-specific [NIP-01 regular event](https://github.com/nostr-protocol/nips/blob/master/01.md) (kind 1079), so entries are stored independently, not replaced or addressed with a `d` tag. Its only tag is `["t","metadesk-encrypted-session-log"]`; it has no `p` or session tags. The entire local signed kind-1078 record is [NIP-44 v2](https://github.com/nostr-protocol/nips/blob/master/44.md) encrypted to the host's own key in `content`. To read, filter on kind, host author, and topic; verify the outer signature before decrypting and the inner signature before using the record.

  Relays still see the host author, topic, publication time and padded payload size. Encryption does not remove earlier plaintext records from relays. A dedicated worker prepares copies and checks relay `OK` independently of session admission. The bounded queue drops new copies on overflow and discards pending copies at shutdown; neither relay delivery nor relay failure changes the local audit ring.
- ✅ **2.5** Adaptive bitrate — AIMD RTT feedback loop to encoder bitrate target
- ✅ **2.6** UI session manager — peer list, allowlist management, approval popup, compact tree format + delta patching, tree format negotiation
- ⏳ **2.7** Dogfood gate — 30 days on OpenClaw fleet, all discovered bugs resolved

### 8.4 Phase 3 Milestones (contingent)

- **3.1** Windows host — DXGI capture + UI Automation + SendInput backends
- **3.2** Windows client — build and package metadesk-client for Windows
- **3.3** Multi-monitor and display selection
- **3.4** File transfer over FIPS session channel
- **3.5** Hardening — packet parser fuzzing, Debian/RPM/Homebrew packaging, release signing

---

## 9. Encoder Configuration

Hardware encoder availability varies by platform. The encoder module selects the best available backend at runtime, falling back to software if hardware is unavailable.

| Platform | Hardware path | Software fallback |
|---|---|---|
| Linux (P40 / 3090) | NVENC via FFmpeg CUDA | libx264 ultrafast |
| macOS | VideoToolbox H.264 | libx264 ultrafast |
| Windows (NVIDIA) | NVENC via FFmpeg CUDA | libx264 ultrafast |
| Windows (AMD) | AMF via FFmpeg | libx264 ultrafast |

### 9.1 NVENC Parameters (Linux / Windows — NVIDIA)

```
codec_id        = AV_CODEC_ID_H264
pix_fmt         = AV_PIX_FMT_CUDA    # stay on GPU, no copy (when CUDA surface available)
                  AV_PIX_FMT_NV12    # CPU copy fallback if no CUDA surface
bit_rate        = 8000000             # 8 Mbps initial, adaptive
gop_size        = 0                   # no keyframes; use intra refresh
max_b_frames    = 0                   # no B-frames (latency)
preset          = p1                  # lowest latency
tune            = ull                 # ultra-low latency
rc              = cbr
intra-refresh   = 1
b_adapt         = 0
zerolatency     = 1
```

### 9.2 VideoToolbox Parameters (macOS)

```
codec_id           = AV_CODEC_ID_H264
pix_fmt            = AV_PIX_FMT_VIDEOTOOLBOX
bit_rate           = 8000000
max_b_frames       = 0
realtime           = true
allow_sw           = false            # fail hard if HW unavailable; fall back to libx264
profile            = high
```

### 9.3 Mid-Stream Size Changes

The captured size can change during a session. Causes include a display mode change or rotation, a watchdog capture restart, DXGI access-loss re-duplication, a display rearrangement or attach/detach, or a new `--capture-output all` layout. Video packets do not carry a frame size: the H.264 bitstream (SPS) is the only source of it. Client input echoes back the size and packet `sequence` of the frame it was mapped onto (§3.1.1):

- **Capture** (macOS): ScreenCaptureKit keeps its stream running when the captured display moves or changes mode. Each SCK frame carries the display's onscreen rect and pixel/point scale, and the backend follows those per-frame attachments:
  - When they change, the backend re-reads `CGDisplayBounds`.
  - If the pixel size changed, it reconfigures the stream (`updateConfiguration`, honouring the size cap). Old-size frames are dropped until the new size arrives, because SCK letterboxes them into the new aspect.
  - The new rectangle and size are published from `get_frame`, on the capture thread, together with the frame they describe.
  - A failed reconfiguration reports the stream broken, and the watchdog restarts it.

  `CGDisplayRegisterReconfigurationCallback` is not used: it only fires on a thread that processes events, and the host runs no run loop.

- **Host** (`src/host/capture_sync.c`): the capture thread reconciles every frame it receives. It compares the frame's size and the capture's published output rectangle (`md_capture_get_output_rect`) with what was last applied. Any difference does two things:
  - The input context is retargeted with `md_input_set_bounds`. This happens under `client_mu`, the lock that packet dispatch and agent actions run under.
  - If the even-rounded size changed (an odd edge is cropped, while input keeps the true size), the encoder is re-opened with `md_encoder_resize`. The encoder keeps the current bitrate. Packets still buffered at the old size are dropped, and the next frame is an IDR whose in-band SPS carries the new size.

  The capture thread is the only thread that touches the encoder. A new client's keyframe and the adaptive bitrate are posted as requests, which the capture thread applies before its next frame, so a resize never races them. If the encoder cannot open at the new size, frames are dropped and a warning is logged. That size is not retried until the geometry changes again.
- **Client**: the decoder takes each frame's size from the SPS. The renderer re-creates its texture (and resizes its window) when the decoded size changes. Pointer input is mapped from window coordinates onto the last presented frame. Each `MD_PKT_INPUT` is tagged with that frame's size and the `sequence` of its video packet (§3.1.1). Before decoding each video packet, the client pumps queued input. That input is then mapped and tagged while its frame, window size and tag are still the ones on screen; uploading the new frame can resize the window. On reconnect the tag is cleared until a frame of the new stream is presented.
- **Input across a change** (md-383x): the client keeps showing the old frame until it decodes the new IDR, at most about one RTT. `host_capture_sync_map_point` attributes a tagged point to the geometry its frame was **captured** under (md-f7uc), not to the time the packet was sent:
  - **Generations**: each applied geometry is a new generation. The capture thread submits every frame with its generation as the frame's tag (`md_encoder_submit_tagged`).
  - **Encoder**: the encoder keeps a small in-flight table of `(pts, tag)` for the frames the codec holds. It returns each packet with its frame's tag (`MdEncodedPacket.tag`), whenever the codec emits it: during the same submit (x264, NVENC) or a later one or the flush (VideoToolbox, AMF). The codec's timestamps are strictly increasing (a pts that restarts is advanced), so each packet matches exactly one frame. A resize discards the held frames with their tags.
  - **Runs**: under `client_mu`, `on_encoded` reports each video packet's tag and sequence (`host_capture_sync_packet_sent`). Consecutive packets of one generation form a run, and the host keeps the newest 8 runs, each with its geometry. A point's `frame_seq` picks the newest run starting at or before it.

  Synchronous and asynchronous encoders are handled the same way. With a synchronous encoder, the first packet after a change already carries the new generation. With an asynchronous one, frames captured before a change and emitted after it are attributed to the old geometry, and the new geometry's run starts at its first packet. Packets emitted out of order simply start more runs. The attributed geometry then decides:
  - **Current geometry**: the point is used as-is.
  - **Earlier geometry**: the point is rescaled onto the current frame only when that frame showed the same published output rectangle (at another size, or the same), a pure rescale such as a HiDPI or downscale change. It then lands within half a current pixel of the desktop point the old frame showed.
  - **Dropped**: an earlier geometry with another rectangle or none (a mode change, rotation, rearrangement, other display or new layout), where the content under the old point may have moved. Also dropped: a packet older than every run held, a sequence not sent yet, a packet whose tag names no geometry still held (8 generations), a tagged size that does not match the attributed geometry's even-rounded size, a point outside the tagged frame, or an untagged event.

  Every geometry change is recorded the same way, whether it came from a restart or a ScreenCaptureKit republish without one (md-f1oo). A size cap needs no special case: a capped frame is just a smaller frame of the same rectangle, so changing the cap is a pure rescale (md-n9p2).

  A point is never interpreted against a frame the client did not show. The sequence, not just the size, picks the geometry. It distinguishes two geometries with the same frame size, such as a rearrangement or another display of the same mode. The host logs the first drop for each geometry.

  On a resize, the capture thread re-opens the encoder before it submits a frame at the new size, and packets still buffered at the old size are dropped. On a rectangle-only change (same size) the encoder is not re-opened, and an asynchronous encoder can still emit frames captured before the change. Their tags attribute them to the old rectangle, so points on them are dropped rather than injected against the new one.

  One residual window remains. Input that arrives while the client decodes and presents a frame, a few milliseconds plus scanout, is tagged with the new frame. A new client restarts the counter, and the run history is cleared with it (`host_capture_sync_reset_sequence`). Frames still held by the encoder keep their generations into the new stream.
- **Agent actions** (MCP and `MD_PKT_ACTION`) are not affected. They carry global accessibility coordinates, which `md_input_execute_action` converts to frame space and back under one set of current bounds.

### 9.4 Latency Budget

| Stage | Target | Notes |
|---|---|---|
| Platform capture → buffer | < 2ms | PipeWire / ScreenCaptureKit / DXGI on idle desktop |
| Colorspace conversion (libyuv) | < 1ms | SIMD path |
| Hardware encode | < 5ms | NVENC / VideoToolbox, 1080p |
| Network (LAN) | < 1ms | Phase 1 target environment |
| FFmpeg decode (client) | < 5ms | Software decode acceptable for Phase 1 |
| SDL2 present | < 2ms | vsync disabled in Phase 1 |
| **Total** | **< 16ms** | **One frame at 60fps — Phase 1 goal** |

---

## 10. Agent Client API

### 10.1 Connection

An agent connects through standard session negotiation with `agent` requested.
The host responds with the negotiated tree format. Video is optional. Tree
access requires `agent`; actions additionally require `input`.

### 10.2 Interaction Loop

```
1. Verify the host key; in daemon mode, check local daemon health
2. Request capabilities=["agent","input"], tree_format="compact"; bind as in §4
   (for read-only tree access, request only "agent")
3. Receive optional MD_PKT_SESSION_INFO (desktop_accessibility) and MD_PKT_UI_TREE (full tree on connect)
4. Agent reasons about tree, emits MD_PKT_ACTION
5. Host injects action via input HAL, waits for a11y change event
6. Host emits MD_PKT_UI_TREE_DELTA
7. Agent receives delta, updates local tree model, repeat
```

Screenshot requests are not supported over `MD_PKT_ACTION`.
`MD_PKT_SCREENSHOT` (`0x05`) is reserved and does not carry screenshot results.

### 10.3 Accessibility Coverage Tiers

The a11y HAL normalises platform accessibility APIs into the same tree
format. Coverage depends on the application, toolkit, platform and desktop
configuration. On Linux, a bound Agent grant (not video-only) enables
`org.a11y.Status.IsEnabled` on `org.a11y.Bus` **on the session bus**. An
authorized MCP HTTP request holds the same lease, which lasts until an
idle grace after the last such request. Apps
publish trees on the separate AT-SPI bus discovered through `GetAddress`.
The [AT-SPI 2.52 launcher](https://github.com/GNOME/at-spi2-core/blob/AT_SPI2_CORE_2_52_0/bus/at-spi-bus-launcher.c)
also updates the GNOME toolkit accessibility key if the schema is installed,
so the host treats that path as persistent and journals the prior setting
before changing it. See [host management](host-management.md#desktop-accessibility)
for cleanup and opt-out.

Typical toolkit behavior (not a guarantee that any individual application
publishes a usable tree):

- [GTK3](https://github.com/GNOME/gtk/blob/3.24.41/gtk/a11y/gtkaccessibility.c)
  uses the ATK bridge, which can be disabled with `NO_AT_BRIDGE=1`.
  [GTK4](https://github.com/GNOME/gtk/blob/4.14.5/gtk/a11y/gtkatspicontext.c)
  has a built-in AT-SPI backend and discovers the bus via `GetAddress`.
  In an isolated Ubuntu GNOME VM X11 fixture with the bus reachable, GTK 3.24
  and GTK 4.14 already exposed their owned controls with `IsEnabled=false`
  and continued to expose them afterward. This does not show that GTK works
  when the bus itself is absent.
- [Qt](https://github.com/qt/qtbase/blob/dev/src/gui/accessible/linux/dbusconnection.cpp)
  with its Linux accessibility bridge checks both status flags and current Qt
  listens for property changes. This suggests existing apps with that bridge
  can respond without restarting; exact versions and app builds may differ.
- [Chromium](https://chromium.googlesource.com/chromium/src/+/refs/tags/135.0.7031.0/ui/accessibility/platform/atk_util_auralinux.cc)
  checks `IsEnabled` or a startup/force option before initializing its ATK
  bridge; restart if an already-open browser or Electron app is missing.
  Embedded Chromium behavior depends on the application's Electron version
  and overrides.
- [Firefox](https://searchfox.org/firefox-main/source/accessible/atk/Platform.cpp)
  has platform/pref checks and a property-change path gated on window
  activation. Firefox 159 appeared when started after enablement in the
  private X11 fixture; the already-running instance did not appear during
  the observed interval. The fixture did not exercise foreground activation.

The optional session-info packet carries a `desktop_accessibility` object
with `state`, `reason`, and `restart_may_be_needed`. It does not change the
grant handshake or tree shapes; older clients may ignore it.

| Tier | Applications | Agent Strategy |
|---|---|---|
| Full tree | GTK4, Qt, Electron, web browsers, most native apps | a11y tree only — no screenshots needed |
| Partial tree | Some Java apps, legacy toolkits, complex custom widgets | Available tree nodes only |
| No tree | Games, custom GPU UIs, fully custom-rendered apps | No agent tree; separately authorized MCP screenshots may still work |

### 10.4 MCP Interface (Model Context Protocol)

In addition to the binary packet protocol (§3.1), metadesk provides an MCP server for AI agent integration via standard JSON-RPC 2.0 tooling.

**Transport options:**
- `metadesk-host --mcp` — stdio transport (newline-delimited JSON on stdin/stdout)
- `metadesk-host --mcp-http [PORT]` — HTTP+SSE on port 7710 (Phase 2)

MCP screenshot operations are separate from input actions and require an armed
source and explicit feature authority. See the [screenshot tool contract](AGENT_API.md#screenshots).
Use tree tools for accessibility text.

**Base tools** (up to 13): eight input action tools (§3.2), plus fresh-snapshot reads:
- `metadesk_find(role?, label_contains?, state?, limit=50, format=compact|json)` — flat matches; case-insensitive exact role/state and substring label filters.
- `metadesk_subtree(id, depth=2, format=compact|json)` — depth-bounded subtree (0 includes only the root).
- `metadesk_node(id)` — JSON node detail with states, bounds and child count.
- `metadesk_focused()` — JSON focused node and nearest frame/window/dialog/alert ancestor.
- `metadesk_windows()` — JSON top-level frames/windows and modal dialogs/alerts, including nested modals but excluding nested ordinary windows.

The authoritative tool table lives in [AGENT_API.md](AGENT_API.md#available-tools).
`find` and `subtree` default to compact; the other reads return JSON.
`limit` is bounded to 1–500 and `depth` to 0–64.
MCP tool results report accessibility status in
`_meta["metadesk/desktop_accessibility"]` without changing `content` or
`isError`. Stdio is a local agent scope while the process serves it. HTTP
leases accessibility during authorized `POST /mcp` dispatch and while an
authorized `GET /mcp` SSE stream is open. These scopes overlap: the last
dispatch or stream to end releases the lease. There is no durable session
ID or idle timer; a POST-only client releases between requests, and an idle
but connected SSE client keeps its lease. Revoked live grants close SSE;
temporarily unknown grants hold the stream open without an accessibility
lease. The listener alone, health probes and rejected requests never enable
accessibility.
The UI tree resource defaults to compact (`text/plain`); the host switch
`--mcp-tree-format=json|compact` selects its format (`application/json` for JSON).
This switch only controls the resource, not read-tool defaults or action results.
MCP action-tool results always use JSON, both delta arrays and fallback full trees.

**Resources exposed:**
- `metadesk://ui-tree` — full accessibility tree (JSON or compact format)
- `metadesk://session-info` — session state, capabilities, action count

**Resource subscriptions:** Agents can subscribe to `metadesk://ui-tree` to receive `notifications/resources/updated` when the UI changes.

See `docs/AGENT_API.md` for the full integration guide with examples.

---

## 11. Open Questions

> These questions are intentionally deferred until Phase 1 empirical results are available. Do not resolve by assumption.

- **OQ-1** A11y change events vs polling — do AT-SPI2 and AXUIElement change event subscriptions give sufficient fidelity across both platforms, or is periodic full-tree polling required for some applications?

- **OQ-2** GPU frame path — can a DMA-BUF handle be passed directly to NVENC without a CPU copy on the T7610/P40 combination? ScreenCaptureKit on macOS delivers frames via `CVPixelBuffer`; is a VideoToolbox-direct encode path feasible to avoid the CPU copy there?

- **OQ-3** resolved by FIPS v0.3.x migration — metadesk does not wire `fips-nat` into the daemon. FIPS owns discovery/traversal, and metadesk uses the daemon control socket for readiness.

- **OQ-4** Nostr relay selection — which relays should be configured as defaults for session signaling? Should metadesk run its own relay at sharegap.net?

- **OQ-5** Tree format negotiation — is it worth supporting both compact and JSON formats simultaneously, or should compact be the only agent format?

- **OQ-6** macOS accessibility permissions — `AXUIElement` requires Accessibility access granted in System Settings. What is the correct UX for a headless daemon to request or detect this permission, and is a privileged helper process required?

- **OQ-7** macOS screen recording permissions — ScreenCaptureKit requires Screen Recording permission for the capturing process. Same question as OQ-6 for the headless daemon context. Determine whether `CGRequestScreenCaptureAccess()` is callable from a daemon and what happens when it is denied.

---

*metadesk project specification v0.2 — Soul Factory / OpenClaw — DRAFT — not for external distribution*
