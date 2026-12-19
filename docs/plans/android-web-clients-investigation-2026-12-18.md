# Android client/host and nsite web client: Investigation Plan

Status: ready to execute. Scope: investigation only. Budget: 86 engineer-hours.

## 1. Goal

Decide, by time-boxed spikes with explicit pass/fail criteria, whether and how metadesk gains:

1. an Android app that is both a viewing client and a controlled host with full desktop-host parity (H.264 video, accessibility tree for agents, input injection), carrying a FIPS mesh node; and
2. a browser client whose UI is published as an nsite (NIP-5A static site on Blossom).

The investigation establishes a desktop control, settles how the session contract runs on Android, compares four Android mesh integrations, proves Android viewing and host parity on physical devices, and compares three browser transports from a real nsite origin. Every candidate must show which existing metadesk contract it preserves, which it would need to change, and what happens when connection setup, authentication or platform consent fails.

It ends with four gate decisions (Android mesh, Android app and distribution, web transport, nsite origin and signer), each one of: **proceed with a named candidate**, **proceed only under stated constraints**, or **do not proceed on current evidence**. No spike code ships. A build plan is a separate later pass.

## 2. Decisions

### 2.1 User decisions (2026-12-18)

| Topic | Decision |
|---|---|
| Android FIPS stack | Not chosen up front. Compare candidates in a spike, decide after. |
| Android host scope | Full parity with the desktop host: video, accessibility tree for agents, input. A viewer-only result is a finding, not a pass. |
| Web transport | Not chosen up front. Evaluate a browser FIPS node (fips-ts), a host-side gateway, and direct WebRTC to `metadesk-host`. |
| Plan shape | Investigation only: spikes, decision criteria, recommendation. No build phases. |

Answers to the open questions (2026-12-19):

| Topic | Decision | Effect on the plan |
|---|---|---|
| Android devices | One physical device, Android 16 (API 36). | All Android cells run on that device. API 34 and older are **not covered**; every Android result is scoped to API 36 and says so. |
| Wait for md-y6s4 | No. | Proceed now. S0 is rerun if the fix lands; cross-network cells without a passing desktop control are `BLOCKED (baseline)`. |
| Attended-only Android host | Acceptable as full parity. | Per-session consent at the phone is a recorded property, not a failure. G2 can pass unconditionally on this point. |
| Companion-app dependency | Acceptable. | Candidates B and C can win G1 outright. The tie-break toward an app-owned node still applies among otherwise equal passes. |
| Google Play | Not required. | The Play policy review in S2 is informational. G2 judges distribution on direct APK and Zapstore. |
| Operator of gateway, TURN or seed | Public infrastructure, not run by the project (see the note below). | S4 uses public STUN/TURN and public FIPS nodes or seeds where a candidate needs them, and records each as a third-party dependency. |
| Web client scope | Human viewer plus input. No agent (MCP) access from the browser. | S4 requests only `video` and `input`; it adds one negative: a browser session never receives tree or action traffic. |

**Note on "public".** A public TURN server or WSS seed only relays ciphertext, so using one costs availability, not confidentiality. A public **web gateway** (W2) is different: it terminates the browser transport and sees the session in plaintext. Under this decision W2 can pass only as "proceed under stated constraints" naming that operator as trusted, and G3's existing preference for fewer plaintext-handling operators ranks it behind W1 and W3 if either passes. W2 run on the host's own machine remains a valid variant and is tested as such.

### 2.2 Plan-level decisions

- **Existing boundaries are probed, not refactored.** This is not a stream or protocol redesign. If a candidate needs a new cross-stack link transport, a different session-binding contract, longer deadlines than the existing ones, or substantial platform glue, that is recorded in its result as a **contract-change dependency** and not built inside the spike as a hidden prerequisite.
- **The desktop C host is the fixed counterpart** for every Android and browser candidate. README.md:75 makes nostrc's `fipsd`/`libfipsnode` the only FIPS implementation metadesk targets; a candidate that only works against a different FIPS fork does not pass.
- **Four Android mesh candidates**, not three: the user's "shared node app" option splits into `fips-android` (Binder packet pipe) and `fips2go` (`VpnService`), which plug into different metadesk seams.
- **The Android session layer is decided by its own spike (SA), C first.** Every Android cell has to run the session contract (NIP-17/NIP-59 seal and unwrap, strict `session_request`/`session_accept` parsing, pinned TLS 1.3, `SESSION_INFO` binding with one-time token consumption, v1 framing). SA first tries a headless NDK build of metadesk's C session/stream slice, because that keeps one implementation of the security contract. If the C slice cannot be built inside SA's screening budget, SA falls back to a minimal Kotlin implementation, which must pass the S0 negative cases against the C host and the C client before any Android result counts. Which one was used is recorded on every Android cell and at gate G1. Rejected alternative: assuming the C core "just runs" on Android, which the dependency stack and nostrc's build do not support (sections 3.2, 3.3).
- **Spike code lives outside the repository** in a sibling directory. Variables used throughout:
  - `$SPIKE` = `../metadesk-client-spikes/` relative to the metadesk checkout, with `control/`, `android/`, `web/` and `evidence/` beneath it. Throwaway builds, fixture apps, browser bundles and cloned external trees go there.
  - `$NOSTRC` = a **scratch clone** of nostrc under `$SPIKE/android/nostrc`, at the commit recorded in S0 (not below the minimum `6f7a8d025`, README.md:73). Never the working checkout at `/Users/bizarro/Documents/Projects/nostrc`.
  - `$ANDROID_NDK_HOME` = the installed NDK root; its version is recorded in S0.
- **Scratch clones may be patched.** Patches to scratch clones of nostrc and of the Rust/TypeScript candidates are allowed where a candidate cannot otherwise run. Each patch is kept as a diff in `$SPIKE/evidence/`, listed in the candidate's result as an upstream dependency, and never pushed. Nothing under metadesk's `src/`, the vendored trees, `packaging/`, the shipped `.nsite/config.json` or CI is modified. At most the plan and a sanitized results note are committed.
- **Versions are frozen for the investigation.** S0 records the metadesk and nostrc commits and every later spike uses them. If the md-y6s4 fix lands meanwhile, S0 is rerun on the new commit and both runs are kept; results from different commits are never mixed in one matrix.
- **Triage: screen everything, run the full matrix for finalists only.** The hours cannot cover every candidate × role × network cell × five attempts. Each candidate first runs a **screening tier**: LAN cell, both roles, the binding negatives. At most two finalists per choice (Android mesh, web transport) run the full network matrix. Cells never run for a screened-out candidate are `NOT RUN (screened out)`.
- **Results record:** `docs/investigations/android-web-clients-<start date>.md`, named for the day S0 starts, following the one existing investigation (`docs/investigations/a11y-xml-ingestion-claim-2026-11-13.md`). Raw evidence stays in `$SPIKE/evidence/`.
- **Tracking:** per `AGENTS.md`, one beads issue per work item in section 10, created before work starts; each session ends with the plan and results committed and pushed.
- **Budget exhaustion is an evidence gap**, never a reason to lower a threshold. Each spike stops at its time box and keeps what it has.
- **Separate named nsite for the client, provisionally.** Signer permission, browser storage and release exposure should not be coupled to the landing page. S3 confirms or overturns this.

## 3. Current state

External repository facts below are the available evidence, gathered from READMEs and repository metadata on 2026-12-18. They are hypotheses until the corresponding spike records a revision and a result.

### 3.1 Session and stream: the shared interoperability boundary

A session passes through four stages. Each stage has its own guarantee, and no later stage substitutes for an earlier one.

1. **Discovery and authorization.** The client sends a NIP-17 gift-wrapped DM (kind 1059, `src/core/nostr.h:139-146, 216-226`) whose content is a `session_request`: `v`, `request_id`, `issued_at`/`expires_at`, `stream_tls` (currently `"tls13-sha256"`), `capabilities` (`video`, `agent`, `input`), `tree_format`, `fips_addr`, optional `fips_node`. The host evaluates it and answers with `session_accept`: `request_id`, `session_id`, `stream_token` (one-use), `tls_cert_sha256`, `granted`, optional host `fips_node` (`src/core/session.h:99-126, 142-172`). Two more messages exist and are the explicit-failure and cancellation channels: `session_reject` and `session_cancel`. Parsers: `md_session_request_from_json` (`src/core/session.c:444`), `md_session_accept_from_json` (`:588`), `md_session_reject_from_json` (`:696`), `md_session_cancel_from_json` (`:727`). Client: `src/client/main.c:364-403, 604-630`. Host: `src/host/main.c:262-325, 673-755`. Two identities are in play and must stay distinct: the **account signer** authorizes the session; the **FIPS node identity** locates the mesh peer. `fips_node` is the account's sealed statement of which node speaks for it; absent means node identity equals account identity (an external daemon) (`src/core/session.h:118-126`).
2. **Route becomes a descriptor.** Daemon mode uses `md_stream_connect_fips()` and TUN routing (`src/core/stream.h:214-225`). Embedded mode uses `md_fips_embed_open`, `_admit`, `_connect`, `_listen`, `_wait_rendezvous`, `_abi` (`src/core/fips_embed.h:49-202`) over `fips_node_config_*`, `fips_node_create/start/stop`, `fips_node_peer_add/remove`, `fips_node_event_fd` (`src/core/fips_embed.c:359-514`). Two seams admit a non-TCP provider: `MdStreamAcceptor` with `md_stream_server_create_acceptor()` (`src/core/stream.h:86-104`) and `md_stream_adopt(MdSocket fd)` (`src/core/stream.h:144-149`). Both are **descriptor** seams: they take a connected stream socket, not an arbitrary byte source. A Binder packet pipe or a browser data channel cannot be handed to either as if it were a connected stream. Provider selection is explicit code, not a vtable: `src/client/main.c:810-850` (daemon dial at `:810`, embedded dial at `:844`), `src/host/main.c:2094-2105`.
3. **Descriptor becomes an authorized session.** TLS 1.3 with the pinned certificate runs over the stream in every mode. The first packet, `MD_PKT_SESSION_INFO`, carries the session-bind proof; `md_stream_accept_binding()` (`src/core/stream.h:185`, called at `src/host/main.c:795-808`) binds that connection to the accepted request (`docs/stream-binding.md`). Routing to the right node does not replace TLS, and a TLS handshake does not replace binding or grants.
4. **Bound session becomes media and control.** `src/core/packet.h:16-45`: protocol version 1, 16-byte little-endian header. Types: `VIDEO_FRAME 0x01`, `ACTION 0x02`, `UI_TREE 0x03`, `UI_TREE_DELTA 0x04`, `SCREENSHOT 0x05`, `INPUT 0x06`, `PING 0x10`, `PONG 0x11`, `SESSION_INFO 0x20`, `SESSION_CONTROL 0x21`, `SESSION_STATE 0x22`, `CLIPBOARD 0x23` (`src/core/packet.h:24-36`). There is no audio channel. `MD_CAP_AGENT` gates tree and action traffic on the host (`src/host/main.c:816, 833-836`). MCP over HTTP is a separate bearer-authorized surface (`src/core/mcp_http.c`, `docs/mcp-auth.md`, `docs/AGENT_API.md`). Android or browser platform APIs must not become paths around those checks.

**Deadlines and refusals already in the contract** (`docs/stream-binding.md:9-21, 93-98, 138`):

- The host mints the token only after listener, capture and backend startup is complete, then reserves it for **30 s** on the monotonic clock and publishes acceptance.
- A request is valid for at most 180 s (`0 < expires_at - issued_at <= 180`), with the rumor's `created_at` within 30 s of `issued_at`. The client's wait is the request's own deadline, woken by DM events.
- A request must carry `stream_tls: "tls13-sha256"`. Any other value fails the parse (`src/core/session.c:481-485`); a request without it is refused before a token is reserved.
- Ignored requests are logged and **not answered**. A client talking to a host that does not understand it sees a timeout, not a refusal.

**What has been run.** `docs/testing/e2e-matrix.md:80-92` records embedded-to-embedded sessions by static peers and by relay rendezvous (macOS, Linux) and embedded-to-`fipsd` with a static peer, all on one machine with `--no-capture`/`--no-display`; video, input, cross-machine and NAT paths are NOT RUN there. A daemon and an embedded node finding each other by relay rendezvous has not been run (README.md:158). Embedded rendezvous requires relays that advertise NIP-40 in NIP-11 and demand neither payment nor proof of work (README.md:142), and is unavailable on Windows (README.md:144). Bead md-y6s4 (P1, in progress, observed live 2026-12-18 between two machines over `relay.sharegap.net`): the host's traversal offer reaches the client before the client admits the host node, and is refused. **The desktop control may therefore have no passing result for cross-network cells**; section 4.1 says what happens then.

### 3.2 Host and viewer: where platform work belongs

- **Host HAL.** Struct-of-function-pointer backends chosen at compile time by `host_machine.system()` (`meson.build:14, 359-433`): `MdCaptureBackend` (`src/core/capture.h:135-153`; PipeWire, ScreenCaptureKit, DXGI; `MdFrame` at `capture.h:31-65`), `MdA11yBackend` (`src/core/a11y.h:67-91`; AT-SPI, AX, UIA; node model `a11y.h:32-54`, compact tree and delta serialization `a11y.h:192-223`), `MdInputBackend` (`src/core/input.h:74-85`; portal, wayland, uinput, CGEvent, SendInput; runtime selection `input.h:100-106`), `MdClipboardBackend` (`src/core/clipboard.h:18-22`).
- **Encoder.** `MdEncoder` is a separate opaque boundary (`src/core/encode.h:27-108`) over FFmpeg hardware encoders or runtime-fetched OpenH264 (`src/core/encode.c:302-306`), fed NV12. SPS/PPS are in-band on each IDR; `md_encoder_force_keyframe()` exists (`encode.h:105-108`). **The H.264 profile depends on the host**: `profile=high` is set only for `h264_videotoolbox` (`encode.c:226-229`); NVENC, QSV, VAAPI, AMF, MF and the OpenH264 fallback keep their own defaults, and OpenH264 normally emits Constrained Baseline. Decoders must be tested against every profile the reference hosts actually emit.
- **Viewer.** FFmpeg H.264 decode plus libyuv to RGBA (`src/core/decode.h:25-60`, `src/core/decode.c:162`); SDL2 and ImGui for render and input (`src/client/render.c`, `src/client/ui.cpp`, `meson.build:469`). Android `MediaCodec` or browser WebCodecs would replace those platform steps without changing session semantics or v1 framing. The vendored `imgui_vendor/backends/imgui_impl_android.*` is unreferenced and is not evidence of an Android build.
- **Dependency stack.** `meson.build:41-45, 69, 105-118, 350, 525, 824`: libavcodec/libavutil, libcjson, libb2, libyuv, libcurl, jansson, libwebsockets with OpenSSL, nostrc `libnostr` / `libnostr-json` / `libnostrgo` (with nsync) / NIP libraries, optional `libfipsnode`. There is no cross-compile, NDK or Emscripten path. A successful NDK build of `libfipsnode` therefore says nothing about the whole application.
- **Signers.** Local key and NIP-46 bunker (`src/core/signer.c:477-513`, option `signer_nip46`); `signer_nip55l` is a D-Bus client of `org.nostr.Signer` and `signer_nip5f` a Unix-socket signer (`meson_options.txt:17-21`, `src/core/signer_nip55l.c:1-17`). Neither of the last two exists on Android or in a browser. A host uses its signer for more than a client does: unwrapping each gift wrap (NIP-44 on wrap and seal), sealing the accept or reject, and refreshing the allowlist (kind 30000, `src/core/nostr.h:220`). Browser spikes use an extension or remote signer and never port desktop local-key storage into gateway-served JavaScript.

### 3.3 nostrc C FIPS

Working checkout: `/Users/bizarro/Documents/Projects/nostrc` (read-only reference; spikes use `$NOSTRC`).

- `FIPS_NODE_ABI_VERSION` is `6u` (`fipsd/include/fips/node.h:88`). TUN-free streams: `fips_stream_connect()` (`node.h:481`), `fips_stream_listen()` (`node.h:485`), `fips_stream_accept()` (`node.h:499`). They return an ordinary stream descriptor backed by a vendored lwIP userspace TCP stack (`fipsd/lwip`, `fipsd/CMakeLists.txt:103-111`).
- Link transports under `fipsd/src/transport/`: udp, tcp, tor, ble, ethernet, nym. **No WebSocket and no WebRTC link transport.**
- **Build facts that block an Android target as the tree stands:**
  - `fipsd` cannot be configured on its own: `fipsd/CMakeLists.txt:4` calls `declare_component_version` and links nostr targets defined by the root build, and the root adds it only `if(TARGET go_fiber)` (`CMakeLists.txt:301-304`).
  - `fipsd_lib` always compiles the TUN sources, and the platform chain ends in `message(FATAL_ERROR "fipsd TUN requires Linux, macOS, FreeBSD or Windows")` (`fipsd/CMakeLists.txt:209-222`). `CMAKE_SYSTEM_NAME=Android` hits it.
  - libgo's fiber runtime selects assembly context backends only for Darwin and Linux; any other system falls back to `context_portable.c` (`libgo/CMakeLists.txt:548-570`), which relies on `makecontext`/`swapcontext`. Whether bionic provides those is to be confirmed in SA. This affects `libnostrgo` too, so it bears on the session slice, not only on the node.
- Other platform notes: branches for Linux, macOS, FreeBSD and Windows (`fipsd/CMakeLists.txt:59-65`); no `__ANDROID__`, NDK, Emscripten or WASM mention in `fipsd/` or `libfips-core/`. Dependencies found through pkg-config: libsodium (`fipsd/CMakeLists.txt:6`), libsecp256k1, OpenSSL 3 (`libfips-core/CMakeLists.txt:7-10`); BLE needs BlueZ/GLib on Linux. Relevant options: `FIPSD_BUILD_GATEWAY` (`fipsd/CMakeLists.txt:457`), `FIPSD_ENABLE_BLE` (`:692`), `FIPSD_ENABLE_NYM` (`:288`), `FIPSD_BUILD_FIPSTOP` (`:594`).
- Compatibility baseline: `libfips-core/UPSTREAM.md:3` pins Rust `jmcorgan/fips` commit `6e44e88b7f89cceea36f8c02e9b4d1baa1882801` (package version 0.6.0-dev). Interop tests against a pinned Rust binary exist: `fipsd/tests/PinnedRustInterop.cmake`, `test_pinned_rust_interop.py`, `udp_interop.py`, `tcp_interop.py`, `advert_interop.py`.

### 3.4 Rust FIPS and the btcforplebs repositories

- **The `fips` root loaded in this workspace is not FIPS source.** It is `swarmstr/testing/fips`, a Go integration harness. The upstream Rust checkout is `/Users/bizarro/Documents/Dev/fips` (`jmcorgan/fips`, `v0.5.4-703-gd4555487`).
- **`btcforplebs/fips`** forks `jmcorgan/fips`. Its `master` is 0 ahead / 844 behind upstream; work is on branches (`combined`, `embedded-add-peer`, `master-embedded-control-pr`, `master-ios-app-owned-tun-pr`, `leaf-only`, `next`, `maint`, `nostr-vault*`). Which branch is the working line is unverified.
- **Upstream Android position** (`/Users/bizarro/Documents/Dev/fips/README.md:224-229, 287-303, 525-528`): an embedded crate, not a daemon; the host app owns the TUN (a `VpnService`, for example) and reaches the resolver through `Node::dns_local_addr()`; no host-app guide; the Android column records only what cross-compiles for `aarch64-linux-android` and `armv7-linux-androideabi`; the native datagram API is not available on Android; BLE takes an embedder-supplied radio (`crates/fips/src/transport/ble/io_radio.rs`, `io_android.rs`). Transports in `crates/fips/src/transport/`: udp, tcp, tor, nym, ble, ethernet, socks5. **No WebSocket or WebRTC.**
- **`btcforplebs/fips-android`** (fork of `Origami74/fips-android`; Rust plus Kotlin/Compose; pushed 2026-12-18; no releases). One node per phone, shared with other apps. App-owned TUN that does not take the VPN slot. JNI surface (`rust/src/jni_abi.rs`, `FipsNative.kt`) built with `cargo-ndk`. Shares the node over Binder (`org.fips.NODE`, `IFipsNode.aidl`, client library `android/client`, runtime permission `org.fips.permission.USE_NODE`): each app gets a `ParcelFileDescriptor` carrying one IPv6 packet per message and runs its own userspace TCP/IP stack through `fips-host`'s `share::Client`; `session.request(json)` resolves npubs and asks to listen on a port. An opt-in VPN serves FIPS-unaware apps. Reaches Rust FIPS through a Cargo git dependency on `jmcorgan/fips` branch `feat/usb-transport`, pinned by `Cargo.lock`. Stated gaps: the permission name clashes with Myco, the node does not start on bind, every app shares the node's npub.
- **`btcforplebs/fips2go`** (fork of `fr34aky/fips2go`; upstream ships GitHub and Zapstore releases with reproducible builds; Android 8+). A `VpnService` per-app split tunnel routing `fd00::/8`, `.fips` DNS, Keystore-sealed identity, inbound firewall closed by default, a Rust `shim` over a Cargo git dependency on `fr34aky/fips@android-hooks`. A FIPS-unaware app chosen in its app picker reaches the mesh with ordinary sockets.
- **`btcforplebs/fips-vnc-apple`** (Swift plus Rust; pushed 2026-12-15): prior art for remote desktop over FIPS on mobile. An in-process Rust node plus a smoltcp userspace TCP stack turns `<npub>:5900` into a loopback port that takes one connection within 10 seconds and then closes. Proven on simulators only; input reaching the far side is not proven. It is not Android evidence.
- **`btcforplebs/fips-ts`** (fork of `mmalmi/fips-ts`; TypeScript; MIT; pushed 2026-10-22; no releases). A browser FIPS node: FMP/FSP codecs, Noise IK/XK over secp256k1, `transport-websocket` (an explicit WSS seed supplies the first adjacency), `transport-webrtc` (RTCDataChannel; link offers and answers travel on FSP port 257 after the seed adjacency; optional kind 37195 Nostr peer adverts; relays never carry FIPS packets or WebRTC signaling), IndexedDB identity. Its live Rust interop target is mmalmi's Nostr VPN FIPS fork, not `jmcorgan/fips`; its interop tests cover the Noise handshake over stdio and a WebRTC echo fixture built from that fork. Since neither `jmcorgan/fips` nor nostrc `fipsd` has a WebSocket or WebRTC link transport, a fips-ts browser node has no adjacency to a stock metadesk host today.

### 3.5 nsite: distribution, not connectivity

- **Existing site.** Commit `83fd796` (md-3v6s) added `site/index.html` plus assets (the landing page) and `.nsite/config.json`: relay `wss://relay.sharegap.net`, Blossom `https://blossom.sharegap.net`, `id: metadesk` (a named site), gateway `nsite.lol`, a `bunkerPubkey`. No deploy script or CI step publishes it.
- **NIP-5A (draft).** Kind `15128` root site manifest (no `d` tag); kind `35128` named site manifest (`d` tag matching `^[a-z0-9-]{1,13}$`, not ending in `-`); kind `5128` snapshot. `["path", "/abs/path", "<sha256>"]` tags. Hostnames: root `<npub>.<host>`; named `<pubkeyB36><dTag>.<host>` (50-character base36 pubkey then the identifier, one DNS label). Each named site is therefore its own browser origin. Directory paths fall back to `index.html`; missing paths fall back to `/404.html`. Blobs come from `server` tags or the publisher's kind `10063` list. Hosts forward only `Content-Type` and `Content-Length`: there is no provision for COOP/COEP or CSP response headers, so `SharedArrayBuffer` and WASM threads cannot be assumed.
- **nsyte** reads `.nsite/config.json`. `nsyte deploy <dir>`, `--fallback <file>`, `--sec` accepting nsec, nbunksec or bunker URL; `nsyte ci` mints an nbunksec for CI.
- **Browser limits.** A gateway origin is HTTPS and so a secure context. A browser cannot open raw TCP or UDP, cannot run a TUN, and cannot run metadesk's pinned-TLS-over-TCP as it stands. WebTransport offers `serverCertificateHashes` for pinning a self-signed certificate; WebSocket has no equivalent and needs a publicly trusted certificate. Safari's WebTransport support is recent (reported from 26.4). H.264 in WebCodecs must be probed with `VideoDecoder.isConfigSupported`.

nsite gives the app an origin and nothing else. Loading from nsite, relay signaling, authenticated transport and video decoding are four independently measured stages.

### 3.6 Prior art

`bd search` returns no issue for android, mobile, browser, web client, nsite, wasm, webrtc or websocket. Nothing in `docs/plans/` or `docs/reviews/` plans a mobile or browser client. metadesk already has an unrelated component named `fips-gateway` (README.md:160-164), a Linux LAN bridge shipped with nostrc; the "host-side gateway" in this plan is a different thing and is called the **web gateway** throughout.

## 4. Investigation design

### 4.1 Rules and common fixtures

**Workspace and hygiene.** Work in `$SPIKE` (section 2.2). Use disposable accounts, test devices, hosts, relays and a harmless fixture app. Never retain private keys, signer URIs, stream tokens, TURN credentials, raw private UI trees or unredacted SDP in evidence.

**Reference environments.** One desktop `metadesk-host` and one existing desktop viewer, exercised in daemon and embedded modes where supported. To cover both H.264 profiles the reference hosts emit, the control includes a macOS host (VideoToolbox, High) and a Linux host on the OpenH264 fallback, or the fixtures record why one is missing. Pin metadesk, nostrc and every Rust and TypeScript candidate by commit. One physical arm64 Android device at API 36 (Android 16); confirm with `adb shell getprop ro.build.version.sdk` and record its Advanced Protection status. No other API level is covered. Current stable desktop Chromium, Firefox and Safari, with a fresh browser profile per signer/origin test. Record exact versions. Missing hardware, missing policy evidence or an unsupported browser is not a pass.

**Networks.** Three cells: (a) one LAN with static mesh peers; (b) separate networks without port forwarding, using Nostr rendezvous; (c) at least one endpoint on confirmed carrier-grade NAT (CGNAT: the carrier shares one public address among many subscribers, so no inbound port can be opened; typical of mobile data). The phone on mobile data is the intended endpoint. Confirm it by comparing the address the phone's mobile interface holds (`adb shell ip -4 addr`) with the public address a what-is-my-IP service reports: CGNAT is confirmed when they differ and the interface address is in `100.64.0.0/10` or a private range. Record the route selected, relay reachability and any TURN, seed or relay dependency. A carrier hotspot without evidence of upstream NAT, or a local NAT emulator, is supplemental only. Each cell also exercises: an offline relay, a rejected publish, a subscription closure, a duplicate or delayed event, and deliberately early arrival of the traversal offer. No test substitutes a manually added peer for rendezvous after a failure.

**Baseline rule.** A candidate cell whose desktop control cell is not `PASS` is `BLOCKED (baseline)`. If the desktop control cannot pass cells (b) and (c), which md-y6s4 makes likely, gates G1 and G3 can only return recommendations scoped to the LAN, and those are "proceed only under stated constraints" at best. This is stated now so it is not discovered at the gate.

**Relay discipline** (`AGENTS.md`, Nostr Protocol Guidelines). Before any relay-facing probe, read the applicable `AGENTS.md` in metadesk and in each candidate checkout and record additional requirements. Then:

- Probe each relay's NIP-11 document first; for rendezvous relays confirm NIP-40 support and no payment or proof-of-work requirement (README.md:142).
- Establish tightly scoped subscriptions (kinds, authors, tags) before the publishes that depend on them. React to `EVENT` and `EOSE`; handle `CLOSED` and `AUTH` (NIP-42).
- Check every publish for `OK` or rejection, and record acceptance separately from delivery.
- Deduplicate by `event.id`; correlate by request and session ID; handlers are idempotent on replay.
- On reconnect, back off, re-issue the subscription and backfill with `since`/`limit`. No polling. Timers set deadlines, not delivery or synchronization.

Spike code is disposable and not merged, so the `nostr-protocol-smells` review is not a gate here; if any relay-facing code is ever committed from a spike, it is.

**Measurement contract.** For each cell that is run, **five fresh attempts**, each with a new session ID and token, after permissions and signer approval are already in place (Android per-session consent is measured separately, section 4.5).

| Measure | Threshold |
|---|---|
| Establishment | 5/5 reach the first valid application packet within **30 s of the request's `issued_at`**. An attempt includes discovery, admission and binding, not only connection establishment. |
| Accept to bind | Recorded separately for every attempt and compared with the host's **30 s token reservation**. This one is the existing contract, not a probe threshold: an attempt that binds later is refused by the host. |
| Media session | **Five minutes** at 1280×720 driven at 30 fps on LAN. For an Android source: long edge scaled to 1280 in the device's orientation, with the fixture app animating continuously at 30 fps or more; the source frame rate is reported beside the displayed one. |
| Frame rate | At least **24 displayed fps** on average. |
| First picture | Within **3 s** of binding. |
| Keyframe recovery | A decodable picture within **3 s** of a keyframe request. |

A candidate that needs more time than the existing deadlines (the 30 s token reservation, the request validity window of at most 180 s) reports a contract-change dependency; the threshold is not tuned to fit it. Record network timings separately. Apart from the token reservation these are probe thresholds, not a product SLA.

**Negative cases.** Zero unauthorized video, tree, action or input delivery. Verify: wrong peer or endpoint, wrong pin, wrong token, expired token, reused token, duplicate accept, concurrent attempts to consume one token, missing grants, and close during establishment. Exactly one correctly bound connection may consume a fresh token. Late callbacks from a revoked or closed session are ignored, including after a new session starts. If the desktop control itself fails a negative, record the blocker; do not redefine the case for a new client.

**Dispositions.** Each matrix cell is `PASS`, `FAIL` (executed and missed a criterion or contradicted a prerequisite), `BLOCKED` (a required resource or upstream prerequisite is unavailable; `BLOCKED (baseline)` when the control cell did not pass) or `NOT RUN` (budget expired, or `NOT RUN (screened out)`). Only `PASS` counts toward selection. Keep baseline failures distinct from candidate-specific failures.

**Evidence kept.** Commands, commits, build output, patches applied to scratch clones, sanitized logs with monotonic stage times, environment and run matrices, API and policy references consulted, and a reproducible minimal fixture description.

### 4.2 S0: Desktop control, wire fixtures and probe setup (6 h)

**Objective.** Establish the working desktop reference and freeze test inputs before comparing candidates. Use a disposable launcher configuration and test signer identities. Run daemon and embedded modes as documented, not alternate routes invented for the spike. Priority within the time box: LAN cell (a) in full first, then one attempt each at cells (b) and (c) to establish whether a baseline exists there.

**Steps.**

1. In the metadesk checkout record `git rev-parse HEAD` and `git status --short`; record the nostrc commit and the NDK version. Then:
   ```
   meson setup "$SPIKE/control/build" .
   meson compile -C "$SPIKE/control/build"
   meson test -C "$SPIKE/control/build" --print-errorlogs
   meson test -C "$SPIKE/control/build" --list
   ```
   Take launch flags from each binary's `--help`, `README.md:130-158` and `docs/testing/e2e-matrix.md:80-135`, including `--fips-mode daemon` and `--fips-mode embedded`. Keep exact invocations. `tools/e2e/fips-mixed-daemon.sh` is the existing mixed-mode harness.
2. Exercise a bound desktop session, an authorized and an unauthorized agent exchange, and close/reconnect. Annotate each stage time: `issued_at`, request publish acknowledged, request receipt, admission, traversal offer, accept receipt, route establishment, TLS, token binding, first packet. Force the md-y6s4 ordering with a controlled admission delay in the fixture, not relay polling. Daemon-to-embedded rendezvous stays "unverified" until it actually runs.
3. Produce sanitized binary fixtures from the C implementation for valid v1 video, tree, tree delta, input, ping/pong and session-control packets. Add split header, split payload, coalesced packets, oversize length, truncated EOF and unsupported version. Read existing length limits (for example clipboard ≤64 KiB, session control ≤8 KiB, `src/core/packet.h:31-36`) and unknown-type behavior from the C parser and protocol docs; do not guess or weaken them. Add an H.264 sample containing SPS/PPS and an IDR, plus a reconnect/keyframe sample, **for each reference host**; for each, record the encoder the host selected (from its log) and the profile and level read from the SPS.
4. Record how the four JSON parsers treat missing and unknown fields (`src/core/session.c:444, 588, 696, 727`), in particular the `stream_tls` check at `:481-485` and that ignored requests are not answered (`docs/stream-binding.md:95-97`). Section 5 depends on it.

**Pass.** At least one supported desktop route passes the common positive and binding controls on the LAN, and the fixture manifest names the C source and expected byte-level result for every fixture. Cells (b) and (c) each have a recorded disposition. Missing daemon, embedded or network cells are marked explicitly; claims that depend on them stay blocked while independent platform tests continue.

**Artifacts.** `control-matrix.md`, fixture files with checksums, per-host encoder and profile record, C parser observations, the frozen commit list.

**Unblocks.** SA, every transport comparison and the Kotlin/TypeScript parity claims.

### 4.3 SA: Android session slice (8 h)

**Objective.** Give every Android cell a session layer with a known owner (section 2.2), and decide whether that layer is metadesk's C code or a Kotlin implementation.

**Steps.**

1. **C slice screening (4 h).** In `$NOSTRC`, attempt an arm64 Android build of what the session/stream slice needs: `libnostr`, `libnostr-json`, `libnostrgo` (and nsync), the NIP-17/44/59 libraries, plus libwebsockets, OpenSSL 3, jansson, cJSON and curl from NDK builds or prebuilt packages with recorded provenance. Confirm whether bionic at the target API level provides `makecontext`/`swapcontext`; if not, record the patch needed (for example selecting the Linux arm64 assembly context for Android in `libgo/CMakeLists.txt:548-570`). Then build a headless slice of metadesk's `src/core` session, stream, packet, nostr and signer sources against it. Keep every patch as a diff.
2. **Decision point at 4 h.** If the slice builds and links, continue with it. If not, stop, record the blocking dependency list, and switch to the Kotlin fallback: a minimal implementation of request/accept/reject/cancel handling, NIP-17/59 seal and unwrap, pinned TLS 1.3 client and server, `SESSION_INFO` binding and v1 framing.
3. **Qualification (remaining time).** On a device, over plain LAN TCP with no mesh involved, run the chosen slice as client against the desktop C host and as host against the desktop C client. Run the S0 positive control and every common negative case in both roles.

**Pass.** The chosen slice completes a bound session in both roles and produces the same outcome as the desktop control on every negative case. If neither slice qualifies in the time box, all Android session cells in S1 and S2 are `BLOCKED` and G1/G2 can at most report node-level and platform-level findings.

**Artifacts.** Dependency closure list with versions and provenance, patches, the negative-case table for both roles, the session-layer choice and its reason.

**Unblocks.** S1 session cells; S2 probes 2 and 5; candidate D2.

### 4.4 S1: Android mesh and native transport (20 h)

**Setup.** Same desktop C host, signer and session fixtures, devices and network matrix for every candidate. Confirm the pin in `libfips-core/UPSTREAM.md:3` at the frozen nostrc commit, and treat that upstream commit (`6e44e88b` today) as the Rust reference for comparison, not as proof that any fork still interoperates. Test the Android node as both dialer and listener: a host must accept inbound streams. Provenance checks, cross-builds and node-only bring-up do not need SA and can start right after S0; session cells wait for SA.

Two questions apply to every candidate and are answered in its result:

- **Stream provider.** The Rust node on Android has no native datagram or stream API (section 3.4), so any Rust candidate needs a userspace TCP stack (as `fips-host` and `fips-vnc-apple` do) or a real TUN to produce the connected descriptor `md_stream_adopt` wants.
- **Per-session admission.** metadesk's embedded mode admits exactly the node named in the session (`md_fips_embed_admit`, README.md:141) and publishes a NIP-40 advert under the node's own key. A candidate must show the equivalent: how the phone's node admits the host's `fips_node` in time, and how its own node npub gets into the `fips_node` field. The `embedded-add-peer` branch of `btcforplebs/fips` suggests relevant work; verify.

| Candidate | Budget | Probe and metadesk seam | Pass condition and tradeoff |
|---|---:|---|---|
| **A. Embedded Rust node from `btcforplebs/fips`, app-owned TUN** | 5 h | Identify the maintained branch from checkout evidence; record divergence from the pin. Cross-build the node; exercise app-owned TUN, resolver and lifecycle. Determine whether the chosen path really takes Android's VPN slot (`fips-android` shows an app-owned TUN that does not). To reuse `MdStream`, demonstrate an ordinary stream descriptor or a bounded local byte bridge like the Apple VNC prior art; document which side owns and closes each descriptor. | A maintained pinned revision works in both roles against the desktop C host; route, identity, peer admission, TUN ownership and close behavior are demonstrated. Gives the app control of its node at the cost of Rust/JNI/TUN and possibly VPN ownership, and a second FIPS implementation in metadesk's support surface. |
| **B. `btcforplebs/fips-android` shared Binder node** | 5 h | Verify the installed service, `org.fips.permission.USE_NODE`, binder identity, startup, and `ParcelFileDescriptor` packet semantics. Drive `fips-host`'s userspace TCP stack for dial **and** listen. Adopt only the resulting connected stream, never the parcelled IPv6 packet pipe. Kill and rebind the remote service. B-specific negatives: another app holds or races metadesk's listen port (must give an explicit error, not a hang); a connection from a co-resident app through the same node is rejected at the TLS or binding stage. | Both roles work. The node identity placed in `fips_node` is the actual shared node, not the metadesk signer. Missing permission, node switched off, permission conflict (Myco) or service death produces a visible state and no leaked session. Record whether peer admission can happen in time. Record that mesh-level admission gives **no isolation between apps** sharing the node: "wrong peer" is not a meaningful check at the mesh layer here, only the pin and token hold. Saves operating a node in-app; adds a companion install and a shared identity. |
| **C. `fips2go` shared `VpnService`** | 4 h | Verify upstream versus fork provenance, per-app selection, `.fips` resolution and ordinary socket routing. Use the daemon-style connect path (`md_stream_connect_fips`) only if stock DNS and address handling fit. Verify inbound listener reachability independently (its inbound firewall is closed by default). Start another VPN, switch app selection, then stop and restart the companion. | Outbound **and** inbound pass with no unintended clear-network fallback, and recovery is user-visible when the slot is occupied or revoked. The easiest socket reuse if it works; requires another app and competes for the single VPN slot. |
| **D1. nostrc `libfipsnode` built with the NDK, node only** | 6 h | In `$NOSTRC`, configure **from the nostrc root** with unrelated targets off, and patch the scratch clone where the tree refuses Android (section 3.3: the TUN platform gate, fiber context selection). Reuse SA's dependency builds. Bring up a standalone node on a device and exercise `fips_stream_connect/listen/accept`, the event fd and shutdown. | A node that starts, peers with the desktop C host and opens a stream in both directions, from a reproducible build with a recorded patch list and dependency closure. Keeps one FIPS implementation and avoids a TUN; the cost is every patch upstream would have to accept. |
| **D2. D1 under the C session slice** | within SA and D1 | Only if SA chose the C slice and D1 passed: run `md_fips_embed_*` with `md_stream_adopt` and the acceptor over the D1 node. | Session cells pass like any other candidate. If SA fell back to Kotlin, D2 is `NOT RUN` and D is judged on D1 with the Kotlin slice over `fips_stream_*` descriptors through JNI. |

**Screening and finalists.** Every candidate runs the screening tier (LAN, both roles, binding negatives). At most two finalists then run cells (b) and (c) with five attempts per role. A candidate that fails screening is not carried further.

**Verification commands.**

- Provenance, in each scratch checkout: `git rev-parse HEAD`, `git branch -a`. For the divergence check, first `git fetch https://github.com/jmcorgan/fips 6e44e88b7f89cceea36f8c02e9b4d1baa1882801`, then `git merge-base <sha> 6e44e88b7f89cceea36f8c02e9b4d1baa1882801`. For candidates B and C the `<sha>` is the Rust FIPS revision resolved in their `Cargo.lock` (run the merge-base in a clone of that FIPS fork), not the app repository's own history.
- Rust: `cargo metadata --locked --format-version 1`, then the candidate's documented Android build; for a cargo-ndk project, `cargo ndk -t arm64-v8a build --locked` from its verified manifest directory.
- C (D1), from the nostrc root, after confirming option names in the pinned tree:
  ```
  cmake -S "$NOSTRC" -B "$SPIKE/android/c-node" \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 \
    -DFIPSD_BUILD_GATEWAY=OFF -DFIPSD_ENABLE_BLE=OFF -DFIPSD_BUILD_FIPSTOP=OFF
  cmake --build "$SPIKE/android/c-node" --target fipsnode
  ```
  `fipsnode` is the shared-library target (`fipsd/cmake/FipsNode.cmake:73`). Any further switches needed to skip unrelated nostrc components are taken from the tree; configure failures are kept as evidence.
- Interop control: run the pinned Rust interop harness (`fipsd/tests/test_pinned_rust_interop.py`) first, then repeat **actual session rendezvous** with the selected Android build. The existing UDP, TCP and advert tests are not substitutes.
- Device: `adb devices -l`, `adb shell getprop ro.build.version.sdk`, `adb install -r <fixture-apk>`, `adb logcat -d`, on dedicated devices. Record the exact launch, relay and fixture commands discovered.

**Pass.** A candidate passes a cell when it meets the common network and binding criteria in both roles, advertises the correct node identity, and recovers deterministically or stops with an explicit error on service death, route loss, Android backgrounding and (where applicable) VPN contention. Record relay requirements and whether md-y6s4 appears in each of four cases: desktop control, Android dialer, Android listener, reconnect. A static-peer-only result, or "installs and compiles", is not mesh feasibility.

**Artifacts.** Candidate matrix, ABI and dependency lists, patch lists, route and lifecycle traces, a stack decision sheet.

**Unblocks.** The Android mesh gate and S2's cross-device confirmation.

### 4.5 S2: Android viewer and controlled-host parity (18 h)

**Objective and setup.** A harmless fixture app with labeled controls, text input, scrolling, gesture targets and screen content animating at 30 fps or more. Start on the SA slice over LAN so platform work is not held up by S1, then repeat the complete exchange on the S1 finalist before recommending an app. No root, shell input or privileged capture as evidence of a shippable path.

**Probes.**

1. **View desktop on Android.** Feed the S0 fixtures and a live pinned desktop stream to a Kotlin/native viewer probe. Test `MediaCodec` H.264 decode to a display surface for **each profile the reference hosts emit** (at least Constrained Baseline from OpenH264 and High from VideoToolbox), with in-band SPS/PPS, rotation, keyframe recovery, and an input round trip. Configure the decoder from the fixture's SPS, not from an assumed profile. Check that the desktop C parser and the Kotlin probe agree on framing and on every invalid fixture. Report whether platform decode removes the FFmpeg/libyuv/SDL/ImGui stack from this path.
2. **View Android on desktop.** Obtain `MediaProjection` consent visibly and start the required foreground service in the platform-prescribed order. Measure projection → platform encoder → v1 stream → existing desktop decoder, with the source defined as in section 4.1. Prefer a projection surface fed directly into the encoder; compare with a capture-backend frame handoff only if needed to learn whether `MdCaptureBackend` and `MdEncoder` can stay separate. On the desktop verify parameter sets and keyframe behavior; on the phone exercise rotation and size change, app-only versus whole-screen selection where offered, stop from system UI, and re-consent for a fresh projection.
   **Consent inside the session window.** The host mints its token only after capture startup (`docs/stream-binding.md:11-14`), and recent Android versions require fresh projection consent per capture session (verify on both devices). So each incoming session may need a person at the phone, inside the request's validity window. Measure four cells: consent given in time; consent declined, which must produce an explicit `session_reject`, not silence; consent timeout; and a request arriving while the app is backgrounded.
3. **Agent and input parity.** Enable an `AccessibilityService` through user settings. Map the fixture UI onto `MdA11yBackend`: initial tree, change/delta, resynchronization, stable target identity for the life of a valid node, explicit failure for a stale target. Verify authorized click, swipe/scroll, text entry, and back (or the equivalent supported navigation action) reach the intended target. Map node actions versus coordinate gestures against `MdInputBackend`. Cover explicitly: physical keyboards, non-editable surfaces, coordinate transforms, system and protected surfaces, and the service being disabled mid-session. Go through the documented desktop input actions and mark each equivalent, gap, or platform-protected. One successful tap is not input parity; a material gap for ordinary supported apps fails parity. On the API 36 device, record the fixture service's `isAccessibilityTool` declaration and run at least one cell with Advanced Protection enabled; whether that mode restricts the service is to be verified and, if it does, recorded as a constraint.
4. **Lifecycle and distribution.** Record which code runs on UI/service callbacks, codec callbacks and native network workers. Show that callback work can be serialized through a session owner without blocking on socket I/O, that queues stay bounded, and that revocation closes the affected flow and drops queued stale work. Press Home, lock/unlock, rotate, revoke projection, disable accessibility, kill and relaunch the app, and force idle on a test device. **Idle host:** with no session active, the app backgrounded and the device in Doze, send a request and record whether the host's kind 1059 subscription is still live and the request is received within the establishment threshold; record which foreground-service type, if any, makes that work. Outside Android-permitted active operation an explicit stop or pause is acceptable; silent sending or autonomous resumption after revocation is not. Review current platform and Play documentation on projection foreground-service types, `AccessibilityService` disclosure and consent, distribution declarations, and restrictions on autonomous agent use. Record **platform feasibility separately from Play eligibility**. Check clipboard grant and availability against `MdClipboardBackend` and the existing MCP capability and auth expectations separately: no unauthenticated replacement, and no claim of complete desktop parity if a documented required capability is missing.
5. **Account signer on Android, both roles** (2 h). Determine which signer paths work from an Android app: NIP-46 remote signer (the existing `signer_nip46` C path if SA chose the C slice, otherwise Kotlin), an Android NIP-55 signer app such as Amber (Kotlin-side intents/content resolver; metadesk's `signer_nip55l` is D-Bus-only and does not apply; with the C slice this crosses JNI), and a Keystore-sealed local key. As **client**: seal a request, unwrap the accept. As **host**: unwrap each incoming gift wrap, seal the accept or reject, refresh the allowlist. For each path and operation record latency, whether a prompt appears, and whether the host-role operations work with no activity in the foreground. Exercise approve, deny, signer absent and relay outage. Confirm the account key and the node key remain distinct.

**Verification commands.** `adb shell dumpsys media_projection`, `adb shell dumpsys accessibility`, `adb shell dumpsys deviceidle`; `adb shell dumpsys deviceidle force-idle` and `adb shell dumpsys deviceidle unforce` on fixture devices only. Observe both endpoints and the device UI when permissions end.

**Pass.** The common media thresholds in both directions; five successful runs of each required test action on the device; correct full-tree and delta behavior through the existing grant; **zero** frames, trees or actions after observed revocation; the receiving peer sees an explicit stop or disconnect within **5 s** of observed revocation on the reference LAN; declined consent yields `session_reject`; at least one signer path works end to end in both roles. Technical success implies nothing about store approval: unresolved distribution eligibility is recorded as a constraint. An attended-only host is acceptable as parity (section 2.1); S2 records whether the host is attended-only.

**Artifacts.** Capability-by-capability matrix, consent and idle-host timing table, signer latency table, sanitized screen recording, policy citations.

**Unblocks.** The Android app and distribution gate.

### 4.6 S3: nsite origin, signer and browser wire/media control (8 h)

**Objective and setup.** Establish what works when client assets load from NIP-5A, independent of live transport. Use a disposable named site `md-web-spike` under a test publisher with a scratch `.nsite/config.json` in `$SPIKE/web/`. Leave the existing `metadesk` named site untouched. Bundle all probe assets locally; assume no custom response headers and no shared memory.

**Steps.**

1. Record `nsyte --help` and `nsyte deploy --help`. From the scratch project run `nsyte deploy "$SPIKE/web/dist"` using the documented test-signer mechanism, never a raw secret on the command line. Check publish results and observe, in a bounded subscription, the kind `35128` event with the right publisher, `d` tag and `/index.html` path. Compare `shasum -a 256 "$SPIKE/web/dist/index.html"` with the manifest and with the gateway-served bytes. Capture the origin response with `curl -fsS -D <headers-file> <named-origin-url> -o <body-file>`; check asset content types, refresh/deep-link fallback and a missing route. Test a second gateway only if it independently supports the same manifest; a different gateway hostname is a different browser origin.
2. In each browser record secure-context status, `crossOriginIsolated`, the transport APIs actually present, and `VideoDecoder.isConfigSupported` for a codec string **derived from each fixture's SPS** (at least the Constrained Baseline and High fixtures). Play each H.264 fixture from the nsite origin; test SPS/PPS/IDR recovery; run the TypeScript v1 parser against the S0 fixtures. A missing capability is recorded as unsupported, not papered over with an untested fallback.
3. Test NIP-07 and NIP-46 independently: an authorized test request and decryption, a denied signer prompt, a missing extension or remote signer, a relay outage, and a clean profile. Pick at least one demonstrated signer mechanism per supported browser. Never ask for an `nsec`; never put a reusable remote-signer secret or session token in browser persistence. Inventory IndexedDB and other storage after the run. For fips-ts, classify separately its mesh identity, its explicit persistence and its reset behavior.

**Trust statement the result must make.** An extension or remote signer protects key custody. It does **not** protect session data or stop malicious JavaScript served from the trusted origin from making requests. The gateway, the site publisher and the shipped assets are trust dependencies and are recorded as such.

**Pass.** From the named HTTPS origin: manifest and assets verify, one signer path is usable, v1 parsing is correct and H.264 plays, in each browser marked supported. A broadly supported web recommendation requires Chromium, Firefox and Safari; a narrower verified set is labeled conditional. The separate-named-site default stands unless isolation is explicitly waived after reviewing same-origin access and release blast radius.

**Artifacts.** Browser matrix, origin and security inventory, origin decision.

**Unblocks.** S4's real-origin qualification and the nsite gate.

### 4.7 S4: Browser transports and session binding (22 h)

**Common setup.** S3's nsite origin, S0's desktop control and v1 fixtures. A local page is diagnostic only. Every path uses authenticated Nostr session signaling, request correlation, an expiry deadline, an authenticated host endpoint or peer, and exactly one one-use binding before any data or control. No v1 application bytes reach the host authorization path before binding. Each path is tested with malformed framing, backpressure, connection loss, stream close during binding, a safe reconnect with a **new** request and token, and a substituted endpoint or remote identity in addition to the common negatives. The screening and finalist rule of section 2.2 applies: all variants are screened on the LAN, at most two go to cells (b) and (c).

Every session in S4 requests only `video` and `input` (section 2.1), with one added negative: a browser session never receives tree or action traffic, even if it asks for `agent`. Each variant's result includes a **signaling note**: what transport metadata the session exchange would have to carry, and how a client learns that a host does not support it (section 5).

| Candidate | Budget | Probe, authentication boundary and decisive blocker |
|---|---:|---|
| **W1. fips-ts browser FIPS node** | 6 h | Pin the repository and reproduce its echo/interop fixture as a diagnostic. Identify a WSS or WebRTC neighbor that can reach the **stock C desktop host** over compatible FIPS links; record which process operates that neighbor, its trust and availability dependencies, exact commits and what the fixture proves. Then require a reliable byte stream from the nsite origin carrying the **existing host TLS pin and token binding end to end**; if needed, investigate a single-threaded **established** TLS implementation over that byte provider (for example a WASM build of a maintained library, not a hand-written TLS client), never accepting a seed's certificate in place of the metadesk host pin. Not a pass: a fork-only echo, seed adjacency without C reachability, or a seed that must terminate the metadesk session. Any new bridge or link feature it needs is listed as a dependency, not built in the spike. |
| **W2. Web gateway on the host side: WSS and WebTransport** | 8 h (4 h each) | A fixed-target gateway; no caller-specified upstream hosts. Tested in two placements: on the host's own machine, and as a public third-party gateway (section 2.1 note). The authenticated accept names the exact browser endpoint and transport. WSS relies on publicly trusted certificate validation, since page JavaScript cannot pin a WSS certificate. WebTransport is tested first with public PKI; `serverCertificateHashes` is an optional, separately tested variant that requires the expected hash to be authenticated in the accept and the certificate type, lifetime and browser behavior to be supported. The browser authenticates the gateway; the gateway terminates the browser transport and opens the **existing pinned TLS** leg to the designated host, forwarding the original one-use token so the host stays authoritative. Reject unexpected or missing browser `Origin`; do not route on a token alone; bound pre-bind connections; allow no application traffic before host bind success. The gateway sees plaintext and is inside the host trust boundary. If under CGNAT only a public remote gateway is reachable, that is a new trusted operator and dependency, not a host-side pass. Record whether a publicly reachable endpoint, a tunnel or a specific deployment constraint is required. WSS and WebTransport are tested independently, with no silent certificate or transport downgrade. |
| **W3. Direct WebRTC to `metadesk-host`, Nostr signaling** | 8 h | **First hour: pick the host-side WebRTC stack and record why** (libdatachannel is the obvious candidate for data channels with DTLS fingerprint enforcement from C/C++); the choice decides whether the remaining budget is realistic. Then: authenticated, bounded Nostr request/accept signaling with a non-trickle offer/answer for the probe. Bind the exact offer/answer, endpoint roles, request and session IDs, expiry and DTLS fingerprints to the authorized signers; reject mismatched, stale or cross-session answers. Confirm the WebRTC stack enforces the remote fingerprint from the authenticated description. One reliable ordered data channel. DTLS peer authentication replaces the host certificate pin **on this path only**; the host still atomically consumes the accepted one-use token on that authenticated channel before enabling grants. `md_stream_accept_binding` runs on a TLS `MdStream` today, so record how binding is reached without that TLS layer: whether the library can expose a connected descriptor or needs a bounded byte adapter at the `MdStream` boundary. Compare direct ICE with explicitly configured TURN; TURN is a deployment and availability dependency even though it does not terminate DTLS. A sidecar echo, or "data channel open" without binding to the existing host's authorization and packet handling, is diagnostic only. |

**Verification.** For each pinned prototype keep its actual configure, build and run commands, checked relay publish acknowledgments, connection state transitions, and an endpoint-to-endpoint trace through the existing host authorization path. Use browser DevTools Network and WebRTC diagnostics/`getStats()` to record the negotiated transport, direct versus relayed ICE candidate type, close behavior and buffered bytes; keep addresses and SDP out of shared results. On WSS and WebTransport test real trust failures from the browser, not only a `curl` TLS success. Replay the S0 frame fixtures and malformed cases in both directions on the chosen byte channel; verify no parser confusion at message boundaries or on split reads.

**Pass.** A candidate passes when, from the real origin, it meets the common network and media thresholds, delivers v1 reliably within bounded buffers, records **zero** negative-case authorization failures, and the host enforces the original one-use binding semantics. Its result states the exact passing browsers, reachability prerequisites, operator trust, credential lifecycle and recurring operational costs. A failed direct ICE is reported separately from a TURN-assisted pass; a LAN-only gateway separately from a reachable CGNAT result.

**Artifacts.** One route/security trace, one signaling note and one compatibility-and-deployment row per variant.

**Unblocks.** The web transport gate and the session-security decision.

### 4.8 Decision gates (4 h)

| Gate | Hard criteria | Required recommendation |
|---|---|---|
| **G1. Android mesh** | S1 passes both roles against a stock C peer in the required network cells, preserves the session guarantees and has reproducible dependencies. States whether the node is app-owned, shared, or takes the VPN slot, and which session slice (C or Kotlin) the result was obtained with. | Name the winner and runner-up with revisions, ABI, patch list, device results, support owner, install and VPN burden, and route limits. Prefer an app-owned passing candidate over a companion-dependent one; among otherwise equivalent choices prefer reuse of `md_fips_embed_*` and fewer independently supported dependencies. If only shared candidates pass, recommend them **conditionally on accepting the companion dependency**, not as an app-owned-node result. A result that passed only on the LAN is "proceed only under stated constraints". |
| **G2. Android app and distribution** | S2 passes viewing and every required controlled-host capability, the permission, consent and lifecycle negatives, a signer path in both roles, and the cross-device exchange on the G1 winner. | Say whether the requested full parity is feasible, state plainly whether the host is attended-only, list protected surfaces and practical limits, and separate Play eligibility from other distribution (Zapstore, direct APK). Missing host parity or mesh evidence means no unconditional Android recommendation. |
| **G3. Web transport** | S3 and S4 pass for the claimed browser and network scope with no security regression and no unstated trusted intermediary. | Name the transport, the exact certificate or peer authentication and token path, supported browsers, stock-host requirements, and TURN, gateway or seed needs. Among passing candidates prefer fewer session-contract changes, then fewer plaintext-handling operators, then fewer reachability and lifecycle dependencies. State why the alternatives lost. A LAN-only result is "proceed only under stated constraints". |
| **G4. nsite origin and signer** | A real named-origin deploy succeeds; supported browser signer flows work with no persistent session credentials; gateway and publisher trust is accepted. | Name the origin strategy, supported signers, publisher and gateway trust assumptions, and any persistence allowed for mesh identity. Default to a separate named client site. If origin or signer evidence is insufficient, hold publication even if transport works locally. |

Each gate is written up on the same one-page form: **decision and scope → evidence IDs and passing matrix → rejected candidates and reasons → security and operational dependencies → unresolved blockers → smallest follow-up evidence needed to reconsider**. A conditional recommendation names the decision owner and the exact condition to accept or verify. Follow-ups are not turned into delivery phases.

## 5. Wire and version compatibility

- **Packet framing is frozen.** The 16-byte v1 header and packet numbers do not change. Kotlin and TypeScript parsers must match the C behavior on the S0 fixtures: little-endian lengths, partial reads, malformed input, version rejection.
- **C-to-C is the control.** A C-to-Rust success must name exact commits, modes, relay or rendezvous method, and direction.
- **`fips_node` stays a mesh node identifier.** It never carries a browser URL, a fingerprint or a signer identity.
- **New signaling is described, not specified.** If a web path needs transport metadata in the session exchange (a gateway endpoint, a WebTransport certificate hash, DTLS fingerprints), its signaling note documents the minimum additive capability and authenticated metadata required, who emits it, and what happens when it is absent. **No final schema is shipped or specified in this investigation.**
- **Legacy hosts fail closed but silently.** A current host rejects any `stream_tls` value other than `"tls13-sha256"` at parse (`src/core/session.c:481-485`) and does not answer ignored requests (`docs/stream-binding.md:95-97`). So a browser client that declares a new binding mode there gets a timeout from a legacy host, not a refusal. An explicit failure toward legacy hosts therefore needs one of: the client learning the host's capabilities before it sends (for example from a host advert), or a specific client-side message when the request deadline passes. Each web candidate's signaling note says which it relies on.
- **Legacy desktop pairs stay unchanged.** A legacy peer that cannot do the selected browser transport takes its existing mutually supported desktop route or fails as above; it never silently downgrades security.
- **FIPS interop baseline.** nostrc pins upstream `6e44e88b` (0.6.0-dev). Android candidates A, B and C each track a different Rust line (`btcforplebs/fips` branch, `jmcorgan/fips@feat/usb-transport`, `fr34aky/fips@android-hooks`); each result records the merge-base of the revision it actually resolves with the pin.

## 6. File-by-file impact

### 6.1 Investigation artifacts (authorized)

| Path | Change |
|---|---|
| `docs/plans/android-web-clients-investigation-2026-12-18.md` | This plan. |
| `docs/investigations/android-web-clients-<start date>.md` | Results: environment, frozen commits, sanitized evidence index, candidate matrices, the four gate write-ups. Started in S0, completed in G. |
| `$SPIKE` (`../metadesk-client-spikes/`) | Disposable fixture code, builds, scratch nsite config, scratch clones with their patches, raw evidence. No packaging or CI dependency. |

### 6.2 Later build impact: estimates only, no change authorized here

| Path | Likely impact if a gate recommends proceeding |
|---|---|
| `meson.build`, `meson_options.txt` | An Android target, options and a dependency partition **if** the C session slice or candidate D is selected. Driven by SA's actual dependency report, not a blanket desktop cross-build. |
| nostrc `fipsd/CMakeLists.txt`, `libgo/CMakeLists.txt` | Upstream changes for an Android target (TUN platform gate, fiber context selection) if D or the C slice is selected; the patch lists from SA and D1 are the starting point. |
| `src/client/main.c`, `src/host/main.c` | Provider selection (client `main.c:810-850`, host `main.c:2094-2105`) and session lifecycle if the chosen route needs integration; grants and desktop defaults retained. |
| `src/core/fips_embed.{h,c}` | ABI and lifecycle reuse for candidate D. A Rust or companion integration would not by default justify changing this wrapper. |
| `src/core/stream.h`, `docs/stream-binding.md` | Descriptor adoption or acceptor reuse first. Stream changes only if the winning transport cannot be adapted without weakening ownership, backpressure or binding. Any deadline change is a contract change and is called out as such. |
| `src/core/session.{h,c}`, `docs/metadesk-spec.md`, `docs/host-resolution.md` | An additive transport capability only if the selected web path requires it. `fips_node` is not repurposed and packet v1 is not bumped. |
| `src/core/{capture,a11y,input,clipboard,encode,decode}.h`, `src/client/render.c`, `src/client/ui.cpp` | Contracts and reference behavior for Android platform modules and the browser viewer: reuse and validation points, not assumed edits. `src/core/mcp_http.c` and `docs/mcp-auth.md` only if the parity result identifies separate MCP work. |
| `src/core/signer.c` and a new Android signer backend | Desktop signers preserved. An Android NIP-55 path would be a new backend beside `signer_nip55l.c`, not a change to it. |
| `.nsite/config.json`, `site/index.html` | The landing site is preserved. A separately published client gets its own assets and deploy configuration. |
| `docs/testing/e2e-matrix.md` | A later rollout adds verified compatibility cells. |

## 7. Verification

How each result is proven. Commands are listed in full in the spike sections; this is the index.

| Spike | Automated | Manual | Result is valid when |
|---|---|---|---|
| S0 | `meson setup/compile/test` in `$SPIKE/control/build`; `tools/e2e/fips-mixed-daemon.sh`; fixture checksums | Stage-time annotation of one session; forced md-y6s4 ordering; one attempt each at cells (b) and (c) | One desktop route passes positives and all binding negatives on the LAN; every fixture has a C-derived expected result; encoder and profile recorded per host; commits frozen |
| SA | NDK builds of the dependency closure and the C slice, or the Kotlin slice's unit run against S0 fixtures | Both roles over LAN TCP against the desktop C peer; every common negative | Same outcome as the desktop control on every negative, in both roles |
| S1 | `git fetch` + `git merge-base` against the pin; `cargo metadata --locked`; `cargo ndk -t arm64-v8a build --locked`; NDK `cmake` from the nostrc root; `test_pinned_rust_interop.py` | Screening tier for all candidates; full cells for at most two finalists; service kill, backgrounding, VPN contention; B's port-race and co-resident-app negatives | 5/5 within 30 s of `issued_at` per cell and role; accept-to-bind inside the token reservation; correct `fips_node`; explicit state on every failure injected |
| S2 | Kotlin parser against S0 fixtures; `dumpsys media_projection`, `accessibility`, `deviceidle` | Both view directions for five minutes; each action five times per device; consent given/declined/timeout; idle-host request; revocation observed on both ends; signer in both roles | Media thresholds met both ways; zero post-revocation delivery; stop within 5 s; `session_reject` on declined consent; one signer path end to end in both roles |
| S3 | `nsyte deploy`; bounded subscription for kind 35128; `shasum -a 256`; `curl -fsS -D` | Per-browser capability record, playback of each profile's fixture, NIP-07 and NIP-46 flows in a clean profile; storage inventory | Served bytes equal manifest hashes; parser and playback pass in each browser marked supported |
| S4 | TypeScript parser on fixtures in both directions; build/run commands per prototype | DevTools and `getStats()` traces; browser-side trust failures; substituted endpoint; reconnect with a new token | Thresholds met from the real origin; zero authorization failures; host consumed the original token exactly once; signaling note written |
| Gates | n/a | Four one-page write-ups using the fixed form | Every claim cites a `PASS` cell by evidence ID |

Closing check for the investigation as a whole: test signer credentials revoked, public test endpoints torn down, test VPN and accessibility grants removed, devices reset, no patch pushed from any scratch clone, `git status` in metadesk shows only the plan and results note.

## 8. Open questions

The owner questions on devices, waiting for md-y6s4, companion apps, Google Play, operators, attended-only hosting and web client scope were answered on 2026-12-19 and are recorded in section 2.1. What remains:

1. **Is the phone's mobile data connection actually behind CGNAT?** Check as described in section 4.1 before S1. If it is not, cell (c) is `BLOCKED` unless another CGNAT link is found. (Owner, before S1.)
2. **Which public operators?** Name the public TURN server, WSS seed or gateway each web candidate would rely on, since section 2.1 makes them dependencies of the recommendation. (S4; confirmed by the owner at G3.)
3. **Which `btcforplebs/fips` branch is the intended base**, and is it still wire-compatible with `6e44e88b`? (S1, candidate A.)
4. **Does any Rust node complete relay rendezvous and traversal with a nostrc `libfipsnode` host**, not only static peering? metadesk has not run daemon-to-embedded rendezvous even C-to-C. (S0, S1.)

## 9. Risks and rollback

There is no production schema migration or protocol change. The only external mutations are a disposable nsite and test relay events. Treat publication as durable: removing a manifest or blob does not guarantee removal from relays, mirrors or caches, so publish only synthetic material.

| Risk | Guard |
|---|---|
| Static FIPS connectivity mistaken for working rendezvous | Finalists must run cells (b) and (c); no manual peer substitution after a failure; LAN-only results are conditional at the gate. |
| No working desktop control across networks (md-y6s4) | Baseline rule in 4.1; S0 establishes it first; the owner chose to proceed without waiting (section 2.1). |
| Transport encryption mistaken for session authorization | Common negatives run on every path; host must consume the original token exactly once. |
| A second, weaker implementation of the session contract on Android | SA tries the C slice first; a Kotlin fallback must reproduce every desktop negative in both roles before it counts. |
| The matrix outruns the hours and G1 can select nothing | Screening tier, at most two finalists, S0 priorities stated. |
| Android consent in a fixture mistaken for store eligibility or for unattended operation | Platform feasibility, Play eligibility and attended-only status are recorded separately at G2. |
| fips-ts fork echo mistaken for reaching a metadesk host | W1 requires a stock C host and the end-to-end pin. |
| md-y6s4 masks or mimics candidate failures, or its fix lands mid-way | S0 forces the ordering on the desktop control first; S1 records it per case; commits frozen, S0 rerun on a new commit. |
| Decoder tested against the wrong H.264 profile | Fixtures per reference host; codec configuration derived from the SPS. |
| A second FIPS implementation enters metadesk's support surface unnoticed | G1 names the support owner and prefers reuse of `md_fips_embed_*` among equals. |
| Spike code or patches drift into shipped trees | All spike code and patched clones in `$SPIKE`; closing check on `git status` and on pushes. |
| Secrets in evidence | Hygiene rule in 4.1; sanitized logs only. |

Rollback is the closing check in section 7. The existing `metadesk` named site and `.nsite/config.json` are never touched, so there is nothing to revert in the repository.

## 10. Execution index

Sizes: S ≤ 6 h, M ≤ 12 h, L > 12 h. Total 86 h.

| ID | Goal | Done when | Key files | Dependencies | Size |
|---|---|---|---|---|---|
| **S0** | Desktop control, v1 and H.264 fixtures, frozen commits, relay rules recorded | `control-matrix.md` and checksummed fixtures exist; one desktop route passes positives and binding negatives on the LAN; cells (b) and (c) have dispositions; parser behavior at `session.c:444, 588, 696, 727` recorded | `src/core/packet.h`, `src/core/session.{h,c}`, `src/core/encode.c`, `docs/stream-binding.md`, `docs/testing/e2e-matrix.md`, `tools/e2e/fips-mixed-daemon.sh` | Test identities and relays | S (6 h) |
| **SA** | A qualified Android session slice, C or Kotlin | Chosen slice passes the positive control and every common negative in both roles over LAN TCP; dependency closure and patches recorded | `src/core/{session,stream,packet,nostr,signer}.{h,c}`, `meson.build:41-118`, nostrc `libgo/CMakeLists.txt:548-570` | S0; NDK; one device | M (8 h) |
| **S1** | Compare four Android mesh integrations against the C host | Every candidate has a screening disposition; at most two finalists have full network cells; stack decision sheet written | `src/core/fips_embed.h`, `src/core/stream.h:86-104, 144-149, 214-225`, nostrc `fipsd/include/fips/node.h`, `fipsd/CMakeLists.txt:209-222`, `libfips-core/UPSTREAM.md` | S0 for builds and node bring-up; SA for session cells; devices; CGNAT link | L (20 h) |
| **S2** | Android viewing, controlled-host parity, consent, lifecycle, signer | Capability matrix complete on the API 36 device; consent and idle-host cells measured; cross-device run on the S1 finalist done or marked blocked | `src/core/{capture,a11y,input,clipboard,encode,decode}.h`, `src/core/signer.c`, `docs/stream-binding.md:11-14` | S0 fixtures; SA for probes 2 and 5; S1 finalist to finish | L (18 h) |
| **S3** | Qualify the nsite origin, browser signers, wire and media | Browser matrix and origin/security inventory complete; `md-web-spike` deployed and verified | `.nsite/config.json` (read-only reference), `src/core/packet.h` | S0 fixtures | M (8 h) |
| **S4** | Compare three browser transports with full binding negatives | One trace, one signaling note and one deployment row per variant (W1, W2-WSS, W2-WebTransport, W3) | `src/core/stream.h`, `src/core/session.{h,c}`, `docs/stream-binding.md`, `src/host/main.c:673-808` | S0 for diagnostics; S3 for qualifying runs | L (22 h) |
| **G** | Apply gates G1 to G4, write results, close out | Four one-page write-ups in `docs/investigations/`; closing check passes; results committed and pushed | `docs/investigations/android-web-clients-<start date>.md` | S1 to S4 | S (4 h) |

Order: S0 first. Then SA, S3, and S1's provenance, cross-build and node-only work in parallel. S1's session cells and S2's probes 2 and 5 start when SA qualifies a slice; S2's decode, accessibility and lifecycle probes can start on fixtures alone. S2 finishes on the S1 finalist; if no S1 candidate passes, S2 completes the platform result and marks full Android feasibility blocked. S4 diagnostics may start after S0, but only runs from the S3 origin qualify, and binding and negative checks are applied before any media result counts. G last. The investigation ends with recommendations and the evidence that could change them; no build phase starts from it.

## 11. References

- metadesk: `README.md`, `docs/stream-binding.md`, `docs/host-resolution.md`, `docs/metadesk-spec.md`, `docs/AGENT_API.md`, `docs/mcp-auth.md`, `docs/testing/e2e-matrix.md`, `docs/plans/hardening-2026-12-17.md`, `AGENTS.md`
- Plan critique: `docs/reviews/android-web-clients-investigation-plan-critique-2026-12-18.md`
- nostrc: `CMakeLists.txt`, `fipsd/CMakeLists.txt`, `fipsd/include/fips/node.h`, `fipsd/README.md`, `libgo/CMakeLists.txt`, `libfips-core/UPSTREAM.md`, `fipsd/tests/test_pinned_rust_interop.py`
- Rust FIPS: <https://github.com/jmcorgan/fips>, <https://github.com/btcforplebs/fips>
- Android nodes: <https://github.com/btcforplebs/fips-android>, <https://github.com/btcforplebs/fips2go>, <https://github.com/fr34aky/fips2go>
- Mobile remote-desktop prior art: <https://github.com/btcforplebs/fips-vnc-apple>
- Browser FIPS: <https://github.com/btcforplebs/fips-ts>, <https://github.com/mmalmi/fips-ts>
- nsite: <https://github.com/nostr-protocol/nips/blob/master/5A.md>, <https://github.com/sandwichfarm/nsyte>, <https://nsite.lol/>
- Browser APIs: <https://www.w3.org/TR/webtransport/>, <https://www.w3.org/TR/webcodecs/>, <https://developer.mozilla.org/en-US/docs/Web/API/VideoDecoder>

## Appendix A. Changes from the planning baseline

Corrections and additions made to the generated planning baseline, so a corrected item does not read as a dropped one. "Critique" marks changes that came from the design review and were verified against the code.

| Item | Baseline | This plan | Why |
|---|---|---|---|
| Scratch workspace | `${TMPDIR:-/tmp}/metadesk-client-spikes/` | Sibling directory `../metadesk-client-spikes/`; `$NOSTRC` and `$ANDROID_NDK_HOME` defined | Evidence and cloned trees must survive reboots across a multi-day investigation; checkouts do not belong in temporary directories. |
| Relay discipline | Written without the text of `AGENTS.md` | Uses the actual guidelines, adding the NIP-11 capability probe and the NIP-40 / no-payment relay requirement | `AGENTS.md` and README.md:142 were available and are more specific. |
| Android session layer | Assumed; candidates "reuse `MdStream`" | New spike SA (8 h), C slice first with a Kotlin fallback; total rises to 86 h | Critique: only candidate D's stretch goal ever built the C core for Android, yet every Android cell needs the session contract. |
| Candidate D | One 6 h row; `cmake -S "$NOSTRC/fipsd"` | D1 node-only (6 h) from the nostrc root with scratch patches; D2 under SA | Critique, verified: `fipsd` configures only from the root (`CMakeLists.txt:301-304`), hits a TUN `FATAL_ERROR` on Android (`fipsd/CMakeLists.txt:209-222`), and libgo has no Android context backend. |
| Patching scratch clones | Not addressed | Allowed, recorded as upstream dependencies, never pushed | Critique: D cannot run otherwise. |
| Triage | Full matrix for every candidate | Screening tier for all, full matrix for at most two finalists | Critique: about 30 sessions per candidate cannot fit 4 to 6 h. |
| Establishment clock | 30 s from the acknowledged request publish | 30 s from `issued_at`; accept-to-bind recorded against the 30 s token reservation | Critique, corrected against `docs/stream-binding.md`: the token reservation is the binding contract; the client's own deadline is the request's validity window (≤180 s), not 30 s. |
| H.264 profile | "Desktop High profile" | Per-host fixtures; profile read from the SPS | Critique, verified: High is set only for VideoToolbox (`encode.c:226-229`). The critique's `md_encoder_name` does not exist; the host log is used instead. |
| Android media source | 1280×720 at 30 fps | Long edge 1280 in device orientation; fixture animates at ≥30 fps; source rate reported | Critique: projection is portrait and only produces frames on change. |
| Baseline failure | Not addressed | `BLOCKED (baseline)`; LAN-scoped results are conditional; commits frozen | Critique: md-y6s4 is open and cross-machine rendezvous has been seen to fail. |
| Legacy behavior | Legacy peers "fail explicitly" | Legacy hosts fail closed but silently; explicit failure needs a capability advert or a client-side message | Critique, verified: `session.c:481-485`, `docs/stream-binding.md:95-97`. |
| Session messages and references | Request and accept only; `session.c:156-270` | Adds `session_reject`/`session_cancel`; parsers at `session.c:444, 588, 696, 727` | Critique, verified. |
| Android consent and idle host | Consent treated as a setup step | Consent-in-window cells, `session_reject` on decline, idle/Doze request cell; attended-only hosting accepted by the owner (section 2.1) | Critique: the token is minted after capture startup, so consent falls inside the session window. |
| Android signer | Not covered | S2 probe 5 (2 h), both roles, with latency and background behavior | A session cannot start without an account signer; `signer_nip55l` is D-Bus-only. Critique added the host role. |
| Candidate B isolation | Not addressed | Port-race and co-resident-app negatives; no app isolation at the mesh layer | Critique: all apps share the node's npub. |
| Provenance commands | `git merge-base` in the candidate checkout | Fetch the pin first; for B and C use the FIPS revision from `Cargo.lock` | Critique. |
| W1 TLS | "established TLS implementation" | Wording kept, with an example | Critique: dropping "established" would have admitted a hand-written TLS client. |
| W3 host stack | Not named | First hour picks the library (libdatachannel as the obvious candidate) | Critique: the choice decides the budget and the descriptor-versus-adapter answer. |
| Advanced Protection | Not addressed | Status recorded on the API 36 device; one cell with it enabled | Critique; the restriction itself is to be verified. |
| Stream provider and per-session admission | Implicit in candidate rows | Stated as two questions every S1 candidate answers | The Rust node has no stream API on Android, and embedded mode's admit-one-node rule (README.md:141) is easy to miss. |
| S0 | Three steps | Adds step 4 (parser behavior) and S0 priorities | The baseline's compatibility section required it but no spike owned it. |
| Results file name | `android-web-clients-2026-12-18.md` | `android-web-clients-<start date>.md` | Named for the day S0 starts, which is known when the file is created. |
| Tracking | Not covered | Beads issue per work item; push at session end | Required by `AGENTS.md`. |
| Device coverage | API 34 and API 36 | API 36 only | Owner decision 2026-12-19: one Android 16 device is available. |
| Open questions | None listed | Section 8 | Devices, waiting for md-y6s4, companion acceptability, Play, operators, attended-only hosting and web agent access are owner decisions the spikes cannot make. |
