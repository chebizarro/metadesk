# Audit group B — md-72z1 (W1.3a, W1.3b, W1.4, W1.5, .32, .33, .36)

Audited tree: audit worktree `audit/agent-capabilities` @ 41df953 (read-only). Static review plus macOS test runs from `build-audit` (`--no-rebuild`).

| Bead | Verdict | One-line reason |
|---|---|---|
| md-72z1.7 (W1.3a) | COMPLETE | Separate `features` field, strict `features_v1` serializer and parser, `--capability-policy`, subset-checked IPC, table-driven length-checked `caps_text`, unchecked Manager rows and the old-Manager refusal are all implemented, wired in, and tested. |
| md-72z1.8 (W1.3b) | GAPS (minor) | Status/Stop by generation and op ID works on stream, HTTP and stdio, with no payload in IPC. But the snapshot gives only an owner *class*, not the owner the bead and §2.9 ask for, and the `access features`/`access stop` CLI has no test. |
| md-72z1.9 (W1.4) | COMPLETE | `MD_PKT_FEATURE=0x24`, 24-byte LE envelope, size-before-allocation, credit, cancellation and a third `HostSendQueue` on host and viewer. The flood test (control lane full) keeps the stream up and checks control/video priority. |
| md-72z1.10 (W1.5) | GAPS | Cross-version and revocation tests exist and pass. But the acceptance criterion "fuzz targets exist" is not met: there is no fuzz harness anywhere in the tree. Management-IPC subset-check and formatter-bounds regression tests (§5 phase 1) are also missing. |
| md-72z1.32 | COMPLETE | A detached stdio writer failure (EPIPE or deadline) now runs `stop_io()`, which ends `run_input` through the same path as EOF, so the supervised bridge stops. A forked test covers both failure modes. |
| md-72z1.33 | COMPLETE | Each admitted op gets a preallocated terminal buffer plus a reserved slot and byte headroom. A START that can't reserve is refused BUSY. Flood tests on host and queue prove every admitted op gets exactly one terminal. |
| md-72z1.36 | COMPLETE | New writers add the public `["metadesk-acl","features-v1"]` marker. Feature records in unmarked winners are dropped on read and never carried forward. The mixed-version test follows the bead's exact sequence and passes. |

## Test runs (macOS, `meson test -C build-audit --no-rebuild --num-processes 2`)

All 25 selected tests passed, 0 failed:
`session JSON + state machine`, `host_binding`, `packet round-trip`, `feature wire validation`, `TCP stream transport`, `management IPC peer credentials`, `host attended access state machine`, `private local capability policy`, `nostr NIP-44`, `nostr ACL and AUTH private relays` (runs `test_acl_private` and `test_acl_writer_downgrade`; the log shows the expected "feature grants suspended" warnings), `ordered ACL projection private relay`, `per-client local deny private relay`, `client session refusal`, `MCP server core` (includes the .32 tests), `MCP stdio transport`, `MCP contextual dispatch`, `MCP screenshot adapter` (W1.3b `test_local_stop`), `capability grants private relay` (W1.5 legacy-Manager refusal fixture), `access_cli arguments`, `access_cli private relay`, `host saturated TLS send`, `managed co-host lifecycle and instance lock`, `live grants real host/client loopback`, `private allowlist real host/client loopback`, `mcp-proxy NIP-98 e2e private relay`.

Not run: the macOS Manager tests (`src/macos_manager/test_local_manager.m` via `src/macos_manager/meson.build:91-106`, suite `macos_manager`). They are registered but not configured in `build-audit`, so they don't appear in `--list`. I reviewed them statically.

---

## md-72z1.7 — W1.3a: Grant vocabulary, policy file, IPC masks — COMPLETE

Landed in merge f9a1b82 (3abde7f, 115bf4d).

**Goal items**
- **`MdFeature` enum and separate field.** `src/core/session.h:39-48` has bits 0-5 in plan order and `MD_FEATURE_ALL`. A `uint32_t features` field sits on request, accept, the in-memory grant (`MdSessionGrants`, with a `features_negotiated` flag) and `MdHostAccess` entries (`host_access.h`). The live ACL projection has `feature_grant` / `md_nostr_acl_features`, and `MdMcpCaller` features are read by `md_mcp_server_caller_features` (`mcp_resources.c:97`). `MdCapability` and `MD_HOST_ACCESS_CAPS` are unchanged.
- **`features_v1` serializer and parser.** `session.c:100-160`. The parser requires canonical order and a nonempty set, and rejects duplicates and wrong types. Writers omit the field when the set is empty. Field-count rules:
  - `session_grants` takes a 6th field only when the bind was feature-negotiated (`session.c:823-827`).
  - The bind ACK must echo exactly the reserved set (`session.c:226-230`).
  - A request or accept with features requires `live_grants` and a base capability (`session.c:471,581,630,756`).
- **`--capability-policy`.**
  - Parsing (`src/core/capability_policy.c`): absolute path only; `O_NOFOLLOW`; private single-link `0600` file; `JSON_REJECT_DUPLICATES`; `v` must be 1; unknown keys rejected; `stdio` must be a subset of `enabled` (defaults to `enabled`); `audio_source` required for audio; root overlap and config-dir overlap rejected.
  - Wiring: loaded in `src/host/main.c:3455-3527`, before `host_instance_lock` and `host_services_init`, so before any transport opens.
  - Shell also requires a ready PTY backend (`main.c:2658,3858-3872`).
- **Subset-checked IPC masks.** `management_ipc.c:374` and `:484` use `bits & ~MD_HOST_ACCESS_CAPS`. The base used `bits > MD_HOST_ACCESS_CAPS`; confirmed via `git show f9a1b82^1`. The feature mask uses `bits & ~MD_FEATURE_ALL` (`:316-317`).
- **Length-checked, table-driven formatter.** `caps_text` (`management_ipc.c:290-305`) now goes through `md_caps_to_strings` and bounded `snprintf`, replacing the old unchecked `strcat`. `mcp_resources.c` builds its token list from the table, and `features` was added to session-info.
- **Unchecked Manager rows.**
  - GTK: `src/manager/access-page.c:213-227`. Request reviews start with `actual = 0`, so every feature box is unchecked and only offered∩requested features are shown. Policy edits show the real bits. Shell carries a warning tooltip.
  - macOS: `access_page.m:801` passes `featureInitial:0` for requests and `:898` the actual bits for policy edits.
- **Read-only view for older Managers.**
  - The host advertises its vocabulary in the snapshot (`management_ipc.c:207`).
  - Edits that don't echo the full vocabulary are refused for feature-bearing principals with `feature_vocabulary_required`, in both the IPC layer (`:375-377`, `:497-501`) and the Nostr layer (`nostr.c:3727-3729`, which returns -3).
  - Both Managers render "Read-only feature grant" / locked state (`access-page.c:131-135,427-428`; `access_model.m:111-117`).
- **CLI.** `access_cli.c` prints `features_v1:` and `unknown-feature-vocabulary`.
- **Private record.** A separate `metadesk-features` tag (`docs/access.md:94-119`). The plan's open question was whether old `v1:` readers ignore it. I checked the pre-feature decoder (`git show f9a1b82^1:src/core/nostr.c`): it treats any tag other than `p`/`metadesk-caps` as an inert retained unknown, so the docs claim "old readers ignore well-formed `metadesk-features` tags" holds. The resulting resurrection hazard is md-72z1.36, which is fixed.

**Acceptance tests**
- Round trip of a feature-bearing grant, a base-only grant byte-identical to a literal old string, old five-field grants still parsing, and reduction/regrant: `tests/test_session.c:888-910`.
- Policy parser: `tests/test_capability_policy.c` (relative path, `0644`, symlink, hard link, 17 malformed/duplicate/unknown/overlap cases).
- Snapshot vocabulary and approval with/without the echoed vocabulary: `test_management_ipc.c:168-170,230-253`.
- Host access feature decisions: `test_host_access.c:459-461`.

**Stubs / TODOs:** none in the touched files.

**Notes (not counted against this bead):**
- No regression test sends a non-contiguous or gap caps mask, or checks a `caps_text` overflow. Both are §5 phase-1 IPC proof items and are listed under W1.5.
- The macOS Manager tests are registered but couldn't be run in `build-audit`.

---

## md-72z1.8 — W1.3b: Local feature status and stop — GAPS (minor)

Landed in merge 69847fa (d05b6ed). Later beads extended Stop to viewer screenshot (33d0948), audio-record (61d6d6c) and shell (1bf9e7b).

**What works**
- **Status.** `host_services.c:180-213` publishes `feature_status` rows for all six features. Each row has `state` (disabled / needs_interaction / ready / failed, or `active` when ops exist), `armed`, and `operations[]` with `operation_id` (a decimal string), `owner_class`, `transport` (stream/http/stdio) and `direction`. Hooked into `management_snapshot` (`management_ipc.c:256`).
- **Stop.**
  - `feature.stop` takes an optional generation, operation ID and revision (`management_ipc.c:417-433`); a stale generation returns `conflict`.
  - `host_services.c:215-264` routes MCP IDs (≤ `INT64_MAX`) to `md_mcp_context_invalidate_operation`. Stream IDs (high bit set) and whole-feature stops go to `host_stop_stream_feature` (`main.c:2106-2155`). That function purges queued frames, cancels file service handles, sends a terminal `{"error":"cancelled"}` STATE, and retires the op.
  - Armed capture is disarmed and the source fenced.
  - Wired into production at `main.c:3856`.
- **No payload in IPC.** `test_management_ipc.c:113-115` asserts the snapshot contains no pubkey, handle or result bytes.
- **Tests.**
  - `test_management_ipc.c:57-139`: stdio- and HTTP-provenance ops through the real `MdMcpContext` (fixture provider). Covers stale-generation conflict, targeted Stop leaving the other op, whole-feature Stop, and disarm persisting.
  - `test_mcp_screenshot.c:test_local_stop`: real screenshot job parked mid-flight, then Stop, then `denied`.
  - `test_host_binding.c:test_local_stream_stop`: real `host_stop_stream_feature`; the ID retires and re-admitting it closes the stream.
  - All pass.
- **CLI and docs.** `metadesk-host access features|stop` (`access_cli.c:67`, `management_ipc.c:1126-1156`); `docs/access.md:507-536`.

**Gaps**
1. **The owner is reduced to a class (unapproved deviation).**
   - Required: bead goal "snapshot carries feature status/**owner**/operation ID"; plan §2.9 "with **owner**, direction and operation ID while active".
   - Actual: `host_services.h:36` stores `owner_class` ("static, authenticated class; never an identity"), and `host_services.c:162` maps it to `loopback|bearer|static_npub|live_nip98|local|viewer`. `docs/access.md:528-529` documents "only ID, owner class, transport and direction".
   - Effect: with several live NIP-98 principals, a local owner can't tell which principal runs an operation (shell included) before pressing Stop. A pubkey is not payload, so §2.9's no-payload rule doesn't require this restriction.
   - Fix: S. Add the owner pubkey (HTTP/viewer) or the stdio connection instance to `HostFeatureActivity` and the snapshot, and render it in both Managers. Or get explicit owner approval of the class-only design.
2. **The CLI Stop/status path is untested.** No test calls `md_management_features_cli` (`access features`, `access stop FEATURE [ID]`), which `docs/access.md:509-516` names as the headless/Windows Stop path. Fix: S (one Python or C case against the existing management fixture).

Minor observation (not a gap): "each transport" is exercised at the `MdMcpContext`/HostCtx layer rather than through a real HTTP POST or stdio pipe. Cancellation there is transport-independent, so I accept it.

---

## md-72z1.9 — W1.4: Binary feature extension + writer lanes — COMPLETE

Landed in merge 778f9dd (fa68122, 47427c4).

- **Packet type.** `MD_PKT_FEATURE = 0x24` (`packet.h:32`); `MD_PKT_SCREENSHOT` stays reserved.
- **Envelope.** `src/core/feature_wire.{h,c}`: 24-byte LE envelope; per-kind limits (JSON 4 KiB, DATA 16 KiB, Opus 1275 bytes plus an 8-byte timestamp, CREDIT window ≤ 64 KiB / 8 packets, empty CANCEL); direction table; strict JSON with unique keys; contiguous offsets and monotonic credit; no ID reuse via the `issued` runs; 10 s / 30 s stall deadlines; a 512 KiB/s shared file bucket.
- **Size before allocation.** `stream.c:1147` (send) and `:1333` (receive header) check `MD_FEATURE_PAYLOAD_MAX` before any body allocation. Feature packets never count as keepalive (`stream.c:1309-1311`).
- **Third queue.**
  - `HostWriter` has a `feature` `MdSendQueue` (`src/core/send_queue.{h,c}`: 80 slots, 256 KiB, ≤ 8 audio packets, one unsent reliable DATA per op, coalesced STATE/CREDIT, terminal capacity reserved).
  - The writer order is control first, then grant state, then `md_feature_queue_take` with a one-audio/one-reliable budget while video is pending, then video (`main.c:356-397`). The budget resets after video (`:452`).
  - `host_enqueue_feature` never touches the control queue and returns false on pressure rather than closing (`main.c:1611-1631`).
  - The viewer outbound path uses the same queue API (`client/main.c:1371,1508-1528`).
- **Tests (all pass).**
  - Fixed LE vectors: `test_packet.c:test_feature_le`, `test_feature_wire.c:envelope_table`.
  - Size before allocation, header only: `test_stream.c:608-629`.
  - Unknown type / no liveness credit: `:631`.
  - Blocked receiver: `:661`.
  - Admission, credit and cancellation: `:687-722`.
  - Queue bounds: `:724+`.
  - **Flood:** `test_host_binding.c:2446-2530` fills the control and video lanes, sends 1000 feature STATEs (some dropped), asserts the stream stays connected, then checks wire order: control first, then feature and video interleaved one-for-one.
  - Viewer side: `test_client_session.c`.
- No stubs or TODOs. Close reason makes no false claim.

---

## md-72z1.10 — W1.5: Compatibility + policy regression tests — GAPS

Landed in merge 1da78c7 (caf365f).

**What exists and passes**
- **Old peer tolerates `features_v1`.** `tests/session_c7e38e2_request.inc` is a frozen copy of the c7e38e2 request parser. `test_session.c` asserts it ignores `features_v1` and still rejects a feature token placed in the legacy `capabilities` array. `test_legacy_wire` pins the exact base-only request, accept, bind and ACK strings.
- **Old host to new viewer.** `test_client_session.c:test_feature_dispatch(false)`: a base-only bind receiving `MD_PKT_FEATURE` closes.
- **New host to old viewer.** `test_host_binding.c:test_legacy_feature_stream`: no feature frames queued; an unknown type is tolerated; an un-negotiated `MD_PKT_FEATURE` closes.
- **Old Managers can't strip feature bits.** `test_host_binding.c:1102-1121`, driven by `test_capability_grants.py` over a real private relay: `access.set`/`access.remove` without the vocabulary get `feature_vocabulary_required`, and the feature record survives.
- **Revocation.** Staged local deny then reallow ends the feature session (`test_host_binding.c` `test_relay_grant` manager branch). `test_feature_projection` checks that successive projected winners record the reduction before a regrant hides it.
- Feature-envelope mutation table (`test_packet.c`) and command/offset edge cases (`test_feature_wire.c`).

**Gaps**
1. **"Fuzz targets exist" is not met.**
   - Required: bead acceptance criterion; plan §5 phase 1 "Fuzz feature envelope + command parsing and stateful offset/credit transitions independently."
   - Actual: no fuzz harness anywhere. `git grep -i fuzz` finds only unrelated hits (`test_file_security.c` owner strings, the FFmpeg `--fuzz=0` patch flag, imgui). There is no `LLVMFuzzerTestOneInput`, no fuzz option in `meson_options.txt`, and no fuzz executable in `meson.build`.
   - What W1.5 added instead: fixed tables, 12 single-byte mutations of one envelope (`test_packet.c:120-137`) and 2 extra command cases (`test_feature_wire.c`). Those are not fuzz targets.
   - Not environment-blocked, and not tracked in any open bead (`bd search fuzz` returns nothing).
   - Fix: M. Add about three harnesses: (a) `md_feature_decode` + `md_feature_parse_json`/`md_feature_json_fields`; (b) a stateful `md_feature_admit`/`md_feature_credit`/`md_feature_data` sequence driver; (c) optionally the `session_grants`/`features_v1` parsers. Add a meson `fuzz` option (libFuzzer) plus a corpus-replay test target so normal suites run the seeds.
2. **No management-IPC subset-check or formatter-bounds regression tests.**
   - Required: §5 phase 1 "Management IPC: subset check, formatter bounds, older-Manager edit refusal". W1.5 lists "management IPC tests" as a key file.
   - Actual: only the older-Manager refusal is tested. No test sends a gap or out-of-mask `caps` (e.g. `1<<5`, `1<<31`) or a mask with bits outside `MD_FEATURE_ALL` to `access.set`/`requests.decide`. No test drives `caps_text` to its buffer limit.
   - The code is correct today (`management_ipc.c:290-305,316,374,484`), but the guard the plan asked for is missing.
   - Fix: S.

Close reason ("Merged into feature/agent-capabilities") implies the acceptance criteria were met, which gap 1 contradicts.

---

## md-72z1.32 — stdio detached writer failures propagate — COMPLETE

Landed in merge 08f1668 (ad6c612).
- **Production change.**
  - `write_frame(..., detached=true)` runs `stop_io()` on failure (`mcp_stdio.c`). It sets `shutdown`, then closes the POSIX wake pipe or signals the Win32 event.
  - `run_input` now blocks in `md_fd_read_until_stop` (`io_util.c`), so a writer failure returns the reader exactly as EOF does (`mcp_stdio.c:308-320`). The supervised bridge then follows its normal stdio-EOF teardown in `md_mcp_bridge_run_supervised`.
  - SIGPIPE is blocked only on the writer thread.
  - This also replaced the old 100 ms polling read with an event-driven stop.
- **Test.** `test_mcp.c:test_supervised_stdio_write_failure(false|true)` forks a supervised bridge with contextual tools. The EPIPE case closes the reader; the deadline case pre-fills the pipe. Stdin stays open, and the test asserts the supervisor returns 0. Windows I/O gained a stop event (`test_io_util_win.c` +7). Passes on macOS.

## md-72z1.33 — Feature queue saturation can drop terminal STATE — COMPLETE

Landed in merge bdcdd89 (8944483).
- **Mechanism.**
  - `md_feature_queue_reserve` preallocates a `TERMINAL_BYTES` buffer per admitted op ID (≤ 16).
  - Regular traffic is capped at `capacity - 17` slots and `256 KiB - 17×TERMINAL_BYTES` bytes (`send_queue.c:109-115`), so a `MD_SEND_TERMINAL` push always has a slot, bytes and memory.
  - `cancel_for_replacement` recycles a queued terminal's buffer.
  - The host reserves at START admission and refuses with BUSY otherwise (`main.c:2174-2179`). The viewer does the same (`client/main.c:1508,1526`).
  - Refusals for *non-admitted* STARTs share one independent slot, and excess refusals are dropped. That is consistent with the bead's scope ("per admitted operation").
- **Tests.**
  - `test_host_binding.c:2478-2525`: 16 reserved ops plus 1000 refusals, with control and video full. Exactly one refusal is accepted, all 16 terminals are delivered exactly once, and the stream stays up.
  - `test_stream.c`: START+CANCEL for every admitted ID without overtaking.
  - Both pass.

## md-72z1.36 — Feature grants resurrect after older-host remove/re-add — COMPLETE

Landed in merge 16e77e0 (470b26e).
- **Writer.** `build_allowlist_event` appends the public `["metadesk-acl","features-v1"]` tag (`nostr.c` after `md_private_document_build`) and fails closed if the append fails.
- **Reader.** `allowlist_from_event` sets `marked` only on an exact 2-field marker (`nostr.c:1247-1249`). `private_acl_item` drops `metadesk-features` from unmarked events without adding them to `unknown`, so they are never projected or carried forward (`:1177-1178`). A warning is logged only when an unmarked winner actually carried a record (from the merge refinement).
- **Premise check.** The pre-feature writer emits only `d` (`git show f9a1b82^1:src/core/nostr.c:3529-3548`), so old writes are reliably unmarked.
- **Test.** `test_nostr.c:test_acl_writer_downgrade` runs exactly the sequence the bead requires: marked grant, then unmarked removal, then unmarked re-add (no features projected), then an unmarked malformed record, then a new-host re-grant that restores. Existing tests were updated for 2 public tags, and the Python fixtures were adjusted. It passes under `nostr ACL and AUTH private relays`.
- Docs are updated (`docs/access.md:105-119,164-168`).

---

## Gap list

1. **md-72z1.10 / W1.5:** no fuzz targets for the feature envelope + command parsing or the stateful offset/credit transitions (acceptance criterion and §5). Size M. Not env-blocked, untracked.
2. **md-72z1.10 / W1.5:** no management-IPC regression tests for the subset check (gap/out-of-mask bits) or `caps_text` formatter bounds (§5 phase 1). Size S.
3. **md-72z1.8 / W1.3b:** the feature-status snapshot carries `owner_class`, not the owner the bead and §2.9 require. This is an unapproved deviation, documented only in `docs/access.md`. Size S (or obtain owner approval).
4. **md-72z1.8 / W1.3b:** `metadesk-host access features|stop` (`md_management_features_cli`) has no test. Size S.
