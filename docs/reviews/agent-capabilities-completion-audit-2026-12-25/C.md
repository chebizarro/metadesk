# Audit group C: md-72z1 screenshot beads (W2.x) + follow-ups

Branch audited: `audit/agent-capabilities` @ 41df953 (audit worktree). Static review plus macOS test runs in `build-audit` (libpng found, so `MD_HAVE_SCREENSHOT` is on and the proxy test ran with `--screenshot`).

| Bead | Verdict | One-line reason |
|---|---|---|
| md-72z1.11 (W2.1a) MCP screenshot adapter | **COMPLETE** | Real contextual tools wired in standalone MCP and co-host; PNG pixel-decoding tests plus a 5.198 MB PNG through the real mcp-proxy over signed HTTP |
| md-72z1.12 (W2.1b) viewer screenshot adapter | **COMPLETE** | Viewer START → host worker → credit-gated DATA → viewer staging is wired into the UI loop; host_binding test decodes the transferred PNG |
| md-72z1.13 (W2.2) native/portal save seam | **COMPLETE** | `file_actions.{h,c}` stages, length-verifies, fsyncs and publishes without replacing; disconnect/fault tests show no final file ever appears incomplete |
| md-72z1.14 (W2.3) screenshot packaging + installed checks | **GAPS** | libpng closures are correct and installed smoke is tracked in open md-72z1.37, but `THIRD_PARTY_NOTICES.md` never lists libpng, which the DMG and MSI redistribute |
| md-72z1.34 oversized-frame bounded crop | **GAPS** | The crop only runs on a *new* native frame. On a static (damage-idle) screen it times out after 1 s and returns `unavailable`. Untested, undocumented, and AGENT_API.md still says to lower the capture size |
| md-72z1.35 async save picker | **COMPLETE** | macOS sheet/`beginWithCompletionHandler`, Linux portal on a worker thread with its own GMainContext waiting on the `Response` signal, Windows IFileSaveDialog on a worker thread; the UI polls. Native dialog qualification is tracked in md-72z1.37 |

## macOS test results (all `--no-rebuild --num-processes 2`)

| Test | Result |
|---|---|
| MCP screenshot adapter | OK |
| checked crop and bounded screenshot PNG | OK |
| capture owner generations and idle cache | OK |
| MCP contextual dispatch | OK |
| mcp-proxy NIP-98 e2e private relay | OK. Verbose run printed `PASS: 5198164-byte PNG crosses the real proxy and signed HTTP path` |
| host_binding | OK (includes `test_screenshot_transfer`) |
| client session refusal | OK (includes `test_screenshot_early_terminal`) |
| client staged save | OK (`test_file_actions`) |
| installed screenshot probe | OK (unit test of `packaging/smoke-screenshot.py` only) |
| managed co-host lifecycle and instance lock | OK |

10/10 pass.

---

## md-72z1.11: W2.1a Screenshot MCP adapter (closes md-kdk8): COMPLETE

Commits: 088d405, merge bbf52fd.

**Goal: `metadesk_screenshot` / `_get` return PNG image blocks from the standalone-MCP or co-host capture owner.**
- Tools: `src/core/mcp_tools.c:547-584` (start/get handlers) and `:631-674` (`md_mcp_register_screenshot_tools`). Schemas are exact (`additionalProperties:false`, `dependentRequired region→geometry`). Geometry is parsed as a decimal string with overflow checks. Region values must be integral and inside bounds.
- They are registered only when a provider exists (`mcp_tools.c:633-634`), so no stub tool is ever registered. They are called from `src/core/mcp_bridge.c:147`.
- Host provider: `src/host/main.c:2628-2697` (`host_mcp_configure_services`). The service slot is created in standalone MCP (`main.c:2909`) and in co-host (`main.c:3995`). `metadesk_capability_cancel` is registered at `main.c:2712-2715`.
- Service: `src/host/screenshot_service.c`.
  - One active job; overlap returns `busy` (`:233-240`).
  - Owned snapshot, then checked crop, then libpng encode capped at 5 MiB (`host_screenshot.c:35-58`), with cancellation checks between rows (`:70-75`).
  - Generation fence before and after encode (`:188-192`) and at delivery (`mcp_context.c:416-424`).
  - `too_large` returns width, height and geometry (`:169-173`, `:220-222`).
- Lifetimes: 2 s work deadline (`mcp_context.c:533`, `2000 + duration_ms`). Results are retained 30 s (`MEDIA_RETAIN_MS`), at most two per feature (`retain_result`, `:393-409`).

**Acceptance: `test_mcp.c` real-PNG tests; `test_mcp_proxy.py` near-cap image.**
- The real-PNG tests live in `tests/test_mcp_screenshot.c` rather than `test_mcp.c`. This is a file-placement difference only, not a gap.
  - `pixel_check` (`:180-218`) base64-decodes, libpng-decodes and checks every RGB value.
  - Also covered: denied legacy provenances, invalid args, stale geometry, foreign handle → `not_found` for both get and cancel, 30 s retention boundary (29 999 vs 30 000 ms), retention cap of two, generation fence on an already-collected reply, in-flight cancel/revoke/timeout (`test_inflight`), local Stop (`test_local_stop`), and over-cap/oversized `too_large`.
- The capture backend is a deterministic CPU fixture (`tests/screenshot_capture_fixture.c`) behind the real capture HAL, owner, service, crop and encoder. Only the OS source is faked, which is legitimate.
- `tests/test_mcp_proxy.py:366-382`: a near-cap 5 100 000 B < PNG ≤ 5 MiB goes through the real `mcp-proxy` over signed NIP-98 HTTP. Confirmed by a verbose run (5 198 164 bytes).
- Registration: meson.build:1516-1522 and :1144-1158 (proxy fixture adds `--screenshot` when libpng is found).

No stubs or TODOs found. Docs were updated (`docs/AGENT_API.md:195-231`, `mcp-auth.md`, `metadesk-spec.md`). The close reason ("Merged") is accurate.

## md-72z1.12: W2.1b Screenshot viewer adapter: COMPLETE

Commits: b825073, 33d0948 (Stop wiring), merge b2d8ad3.

**Host side** (`src/host/main.c`):
- `host_screenshot_feature` (`:1810-1837`) validates the START body (exact `{}`), busy and availability.
- `host_screenshot_pump` (`:1839-1913`) starts and joins the worker. It sends the `ready` STATE with metadata and `length`, then DATA chunks of at most 16 KiB, gated by viewer credit.
- Stall timeout uses `md_feature_stall_deadline`. The 2 s work deadline is at `:1828`.
- Grant loss purges unsent data (`:1867-1868`). A generation change gives `source_lost` (`:1877-1878`).
- It is dispatched from the feature table at `:1600`.
- The full source is requested via `host_screenshot_service_capture(..., NULL, 0, ...)` (`:1757`), the same service entry point MCP uses, so MCP and the viewer contend correctly for one reservation.

**Viewer side:**
- `src/client/viewer_screenshot.c` checks STATE fields exactly, caps length at 5 MiB, requires contiguous DATA and the PNG signature at `closed`, and returns credit only for bytes already copied.
- `src/client/main.c:1670-1718`: request, receive and abort. It is wired into the UI at `main.c:2325-2327` (overlay stats), `:2423` (stall deadline), `:2451-2452` (actions) and `:2057` (dispatch table). Reconnect reset is at `:1443-1448`.
- `ui.cpp:424-431` shows **Capture screenshot** and **Save screenshot…**.

**Acceptance: viewer receives and stages a full-source PNG over `MD_PKT_FEATURE`.**
- `tests/test_host_binding.c` `test_screenshot_transfer` drives the real `handle_client_packet` and `host_screenshot_pump` over a real `MdStream` pair. It covers MCP/viewer reservation contention (`busy`), a 7-byte initial credit window with replenishment, and viewer staging via `md_viewer_screenshot_receive`. It then libpng-decodes the result and checks dimensions and pixels.
- `tests/test_client_session.c` `test_screenshot_early_terminal` exercises the real `client_request_screenshot` and `client_handle_feature`, including an early `closed` that triggers CANCEL.
- Both pass.

Note: the viewer only requests the full source (per §2.5). On an oversized source it shows "Host could not provide a screenshot". That matches the plan's "full-source" scope.

## md-72z1.13: W2.2 Native/portal save seam: COMPLETE

Commits: 21d02da, merge f69962a. Later reworked by md-72z1.35 (017a72a).

**Implementation:**
- `src/client/file_actions.c`:
  - Private `mkstemp` (0600, CLOEXEC) or Windows CREATE_NEW with an owner-only DACL.
  - Exact-offset append; any short write discards the stage.
  - `verify()` checks byte count, fsync/FlushFileBuffers and on-disk size.
  - No-replace publish: `renamex_np(RENAME_EXCL)` on macOS, `renameat2(RENAME_NOREPLACE)` on Linux, `MoveFileExW` without REPLACE on Windows (`:245-268`).
  - On EXDEV, a verified sibling-stage copy is used (`:282-320`).
  - A cancellation check runs immediately before publish (`:275`, `:329`).
- Viewer **Save screenshot…** (`main.c:1625-1668`) stages the in-memory PNG privately, opens the picker, then commits only while the stream is still connected (`client_save_cancelled`). On disconnect while the dialog is open, the stage is destroyed (`:1647-1651`).

**Acceptance: no incomplete final file on disconnect.**
- `tests/test_file_actions.c` covers:
  - disconnect while staging (`:164-171`) and disconnect while the dialog is open (`:123-132`)
  - out-of-order append, short commit, cancel at publish
  - injected short write, fsync failure and truncation
  - a competing destination (`EXISTS`, original untouched)
  - the EXDEV path, both conflicting and clean
  - zero-length files and 0600 permissions on temp entries
- After every failure the test asserts the directory has 0 entries. Registered as `client staged save` (meson.build:1243-1249); passes.

**Ordering deviation:** §2.5 says "the viewer chooses the destination before requesting". The code captures first and picks afterwards. md-72z1.35 (filed by the orchestrator) explicitly specifies "stage into a private temp before the destination is chosen", so I treat this as approved, not a gap.

Flatpak document-portal behavior (EXDEV → sibling → RENAME_NOREPLACE) is documented as VM-checked in `packaging/flatpak/FILES.md:20,31-37` (W3.4).

## md-72z1.14: W2.3 Screenshot packaging + installed checks: GAPS

Commits: 96aacca, merge 9ac1027. Close reason: "Merged; installed-artifact smoke carried into md-72z1.25".

**Landed:**
- **deb:** `libpng-dev` in `build-packages.txt`. `build-deb.sh:76-81` fails the build unless dpkg-shlibdeps produced `libpng16-16(t64)`.
- **RPM:** `BuildRequires: pkgconfig(libpng)`.
- **AUR:** `depends += libpng`.
- **Native Linux builds:** `-Dscreenshot=enabled`. **OCI:** `-Dscreenshot=disabled` (§2.9 OCI rule).
- **macOS:** pinned libpng 1.6.59 in `deps.lock.json` and `reviewed-source-pins.json`, built shared in `build-deps.py` (license text auto-staged at `:101-107`), `source_offers.py` DMG mapping, `-Dscreenshot=enabled` in `build-app.sh`.
- **Windows:** `runtime-licenses.json` libpng 1.6.59-2, `-Dscreenshot=enabled`, CI pacboy `libpng:p`.
- **Probe:** `packaging/smoke-screenshot.py` is a real installed-proxy probe (near-cap size, PNG header/IEND, IHDR dimensions == region). Its unit test is registered (meson.build:1998).
- Flatpak and AppImage correctly stay client-only (no host PNG), per §2.9.

**Gap 1: libpng is missing from `THIRD_PARTY_NOTICES.md`.**
- Required: §2.9 ("regenerate notices… upstream licence and copyright texts") and §3 (`THIRD_PARTY_NOTICES.md` in the W2.3 file set).
- Actual: `grep -i png THIRD_PARTY_NOTICES.md` finds nothing.
  - The redistribution matrix (`THIRD_PARTY_NOTICES.md:68-80`) lists Opus, Ogg, swresample and others, but has no libpng row, even though the DMG ships a source-built `libpng16` dylib and the MSI ships `libpng16-16.dll`.
  - The macOS manifest-image table (`:105-125`) and the Windows inventory also omit it.
- Fix: S. Add libpng rows (libpng-2.0 license; B for DMG/MSI host, S for deb/RPM/AUR) and the DMG/MSI image entries.

**Installed deb/RPM/AUR/macOS/Windows checks (DEFERRED-TRACKED):** these need real installed artifacts and an armed test desktop. They are explicitly listed in **open md-72z1.37** ("Installed screenshot smoke (packaging/smoke-screenshot.py) … deb, RPM, AUR, macOS app and Windows MSI"). The close reason points at md-72z1.25, which is now closed. Its NOTES carry the W2.3 remainder, and its own close reason forwards it to the follow-up (md-72z1.37). The pointer is stale but the item is tracked.

**Nit:** `smoke-screenshot.py:54-59` re-issues `metadesk_screenshot_get` in a tight loop for up to 5 s and ignores `retry_after_ms: 100`. Each iteration is a signed NIP-98 POST. Fix: XS (sleep `retry_after_ms` between gets).

## md-72z1.34: bounded crop from oversized native frames: GAPS

Commits: a6d2fba, merge c792b56.

**Landed:**
- `md_capture_crop_bounds` (`src/core/capture.c`) is a pure bounds and limit check.
- `host_capture_owner_screenshot` (`src/host/capture_owner.c:390-410`): for an oversized source with a valid in-bounds region, it registers a `NativeCrop` waiter (`wait_for_crop`, `:366-388`).
- The capture worker (`acquire_frame`, `:276-311`, via `cache_frame` → `prepare_crop`, `:211-225`) crops from the still-borrowed native mapping under `mu`, with a generation check. The waiter is signalled after `release_frame`.
- Fence, invalidate and swap broadcast to the waiter.
- `test_mcp_screenshot.c:392-425` (`test_native_oversized_crop`) uses the real 5 fps `host_mcp_capture` pump on a 4097×4096 fixture. It covers a successful corner crop with pixel check, stale geometry, out-of-bounds → `invalid_args`, full region → `too_large`, and a fence before encode → `source_lost`. Passes.

**Gap 1: region crops fail on a damage-idle (static) source.**
- The bead's goal is "so region requests succeed on very large/high-DPI displays".
- `wait_for_crop` only completes when the worker receives a **new** native frame (comment at `capture_owner.c:363-365`: "Damage-idle does not make the previous native mapping safe to use"). It gives up after 1 s (`:371`) and returns `HOST_CAPTURE_SNAPSHOT_UNAVAILABLE` (`:380`), which the agent sees as `unavailable`.
- All three real backends return `MD_CAPTURE_IDLE` without a frame when nothing changes: `capture_screencapturekit.m:884`, `capture_pipewire.c:1314`, `capture_dxgi.cpp:1430`. In that case `acquire_frame` returns at `:286-288` before `cache_frame`/`prepare_crop`.
- So on a static 5K/6K/XDR desktop (the normal state when an agent asks for a screenshot), oversized-region requests fail unless pixels happen to change within 1 s.
- In co-host the stream owner is unbounded and already caches the full native pixels (`cache_frame` `:232-264` memcpy of `data_size`), yet oversized frames still go to `wait_for_crop` instead of cropping from that cache.
- Untested: the fixture (`tests/screenshot_capture_fixture.c`) produces a fresh frame on every call and never returns `MD_CAPTURE_IDLE`.
- Fix: S–M. For unbounded owners, crop from the cached full frame under `mu`. For the bounded MCP owner, either keep the last oversized native frame up to a memory cap, or document the limitation and return a distinct code. Add an idle-source test.

**Gap 2: docs not updated.**
- `docs/AGENT_API.md:229-230` still says "Frames exceeding 8192 pixels on either axis or 16,777,216 pixels total are not cached as pixels; lower the startup capture size for those sources".
- It does not say that a region of an oversized source is now supported, and does not state the idle limitation. `:217` ("An idle source may return its last healthy frame") is false for this path.
- Fix: XS–S.

**Minor:** `wait_for_crop` does not consult the caller's cancel callback during its 1 s wait. It is bounded by the 2 s deadline, so this is not a gap.

## md-72z1.35: async save picker: COMPLETE

Commits: 017a72a, merge b4201f5.

**Implementation:**
- `src/client/file_picker.c` gives a refcounted `MdFilePick` (UI-thread poll; destroying it never waits for the dialog).
- **macOS** (`file_picker_macos.m`): `beginSheetModalForWindow:completionHandler:` or `beginWithCompletionHandler:`. No `runModal`.
- **Linux** (`file_picker_linux.c`, on an SDL worker thread): own `GMainContext`. It subscribes to `Request.Response` before calling `SaveFile` with a `handle_token` and iterates until the Response signal or a name-owner change. This is event-driven, with no polling. On failure it calls `Close`.
- **Windows** (`file_picker_windows.c`, on the worker thread): STA COM, `IFileSaveDialog` with `FOS_OVERWRITEPROMPT` removed.
- The viewer polls each frame (`main.c:2485`), staging before the destination is known (`md_file_stage_open_private`, `commit_to`). W3.3 downloads use the same path (`main.c:2001-2007`).

**Tests:** `test_file_actions.c:85-139` uses a fake backend to cover late destination while bytes keep staging, disconnect while the dialog is open (late path discarded, 0 entries), destroy-before-complete (quit does not wait), and the EXDEV branch. Passes.

Native dialog behavior (macOS sheet, portal, IFileSaveDialog with a cross-thread HWND owner) cannot be automated here. It is covered by open md-72z1.37 ("macOS TCC prompts and native file dialogs", "Installed GUI-to-GUI file transfer"). Unverified risk worth a manual check under md-72z1.37: the Windows dialog is owned by an SDL HWND that lives on another thread.

---

## All GAPs

1. **md-72z1.14:** libpng is absent from `THIRD_PARTY_NOTICES.md` (redistribution matrix `:68-80`, DMG manifest table `:105-125`, Windows inventory), although the DMG and MSI redistribute it. Fix: S.
2. **md-72z1.34:** oversized-source region crops need a fresh native frame and time out after 1 s with `unavailable` on damage-idle sources. All three real backends return `MD_CAPTURE_IDLE` on static screens (`capture_owner.c:286-288`, `:366-388`). The co-host owner ignores its cached full frame, and there is no idle-source test. Fix: S–M.
3. **md-72z1.34:** `docs/AGENT_API.md:217,229-230` is stale. It still tells users to lower the capture size, does not document region support for oversized sources, and does not mention the idle limitation. Fix: XS–S.

Deferred-tracked (not failures): installed screenshot smoke on deb/RPM/AUR/macOS/MSI (md-72z1.37); native save-dialog qualification for W2.2/.35 (md-72z1.37). Nit: `packaging/smoke-screenshot.py` hot-loops `_get` without honoring `retry_after_ms`.
