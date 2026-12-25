# Audit group D: md-72z1.15 to .19 (W3.1 to W3.5, file service)

Audited tree: `audit/agent-capabilities` @ 41df953 (read-only). Sources: plan §2.4, §2.7 (including the W3.5 execution decision), §5 phase 3, bead text and close reasons, the commits listed per bead, and macOS test runs on `build-audit`.

| bead | verdict | one-line reason |
|---|---|---|
| md-72z1.15 (W3.1) | **COMPLETE** | Pinned roots, descriptor-relative no-follow traversal, private staging, `renameat2`/`renameatx_np` no-replace publish and lock-guarded crash recovery are all wired into HostServices. The barrier-driven race suite passes on macOS (470 checks). |
| md-72z1.16 (W3.2) | **COMPLETE** | The NtCreateFile backend opens relative to a held directory handle, keeps directory handles without delete sharing, and publishes with FileRenameInformation (replace=FALSE). The same suite (with a Windows fixture) is registered for Windows. Static review only. |
| md-72z1.17 (W3.3) | **GAPS** | The MCP chunked tools, stream CREDIT/receipt handling and viewer drag-and-drop/Receive are implemented and wired. But no test drives the viewer-side transfer code or the file tools over HTTP/mcp-proxy, and the download save picker runs after the transfer instead of before it, which nobody approved. |
| md-72z1.18 (W3.4) | **DEFERRED-TRACKED** | The "no malformed transfer writes outside its destination" criterion is met and tested: 19,528 checks with a sentinel-tree snapshot per case. A real-compositor Flatpak build and drag-and-drop test remains, tracked in md-72z1.37. Related follow-ups: md-72z1.38, .39, md-014n. |
| md-72z1.19 (W3.5) | **DEFERRED-TRACKED** | The approved viewer-initiated watch/offer/commit contract, bounded batches, preflighted commit, 0700 spool, NSPasteboard and CF_HDROP backends are implemented, and a real-stream loopback test passes. What remains is native paste on each platform pair (md-72z1.37), the Linux backend (md-plwt) and batch fuzzing (md-72z1.39). |

## Test runs (macOS, `meson test --no-rebuild --num-processes 2`, load average about 55–67)

All passed:

| Test | Result |
|---|---|
| `host files` | 470 checks |
| `file transfer security` | 19,528 checks |
| `clipboard files real stream loopback` | 119 checks |
| `host_binding` | includes `test_file_adapters` and the MCP stdio file round trip; about 12 s |
| `Flatpak file-transfer sandbox` | OK |
| `NSPasteboard private native text` | 11 checks |
| `clipboard grant + direction + UTF-8 bounds` | 37 checks |
| `feature wire validation` | OK |
| `MCP contextual dispatch` | OK |
| `managed co-host lifecycle and instance lock` | OK |

I could not run the Linux or Windows lanes (VMs are out of scope). The test files for those code paths exist and are registered in `meson.build`: `host files` and `file transfer security` are under `host_os == 'windows'` at meson.build:962-977, and `Windows private-station clipboard text` is at meson.build:1865-1867.

No TODO, stub, placeholder or sleep calls in any file these beads touched. The only test deadlines are 5 s safety bounds on condvar waits; the success condition never depends on them.

---

## md-72z1.15 — W3.1 File roots/staging + POSIX backend: COMPLETE

**Landed:** dea0505 (merge fcca3af). It adds `src/host/host_files.{h,c}`, `file_root.h`, `file_root_posix.c`, `tests/test_host_files.c` and `docs/host-file-roots.md`, and wires HostFiles into `host_services.c`.

**Goal and §2.7 items, checked against the code:**
- **Pinned roots.** `pin_absolute()` walks every component with `O_DIRECTORY|O_NOFOLLOW` (file_root_posix.c:100-118).
  - The root must be on a local apfs/hfs or ext/xfs/btrfs/tmpfs filesystem (`local_fs`, :78-96).
  - It must have owner-only mode, and no extended ACL on macOS (`controlled_dir`, :48-64). Write roots also take an exclusive `flock` (:129).
  - Read/write overlap is checked by walking `..` identities (:170-188) and disables the write root (host_files.c:535-547).
- **Handle-relative traversal.**
  - On Linux, `beneath()` uses `openat2` with `RESOLVE_BENEATH|NO_SYMLINKS|NO_XDEV` (:66-76).
  - `walk_parent` re-checks device and ownership at each step (:289-310).
  - Final files must be regular and singly linked (`regular`, :321). Reads open with `O_NOFOLLOW|O_NONBLOCK` and compare the opened identity (:355-357).
- **Path validation** (host_files.c:177-224) checks length ≤1024 and depth ≤16. It rejects: `.`/`..`, empty components, controls including C1, `\:"<>|?*`, invalid or overlong UTF-8 and surrogates, Windows device names including superscript COM/LPT, trailing dot or space, and the reserved `.metadesk-stage-` prefix.
- **Staged no-replace publish.**
  - The stage is created `O_CREAT|O_EXCL` with mode 0600 in the destination directory (:209-211, :343-348).
  - `file_root_prepare` runs fsync and then re-checks parent and stage identity (:411-421).
  - `rename_exclusive` uses `RENAME_EXCL` / `RENAME_NOREPLACE` (:201-207, :431-441). The directory is fsynced afterwards. A durability failure after publish reports `io_error` with `published: true` (host_files.c:382-387).
- **Quotas** (host_files.c:19-27, 695-697, 318-329) are 4 open handles per authority and 8 per host, 256 MiB staged, and 512 MiB per day with UTC-day rollover. Idle (60 s) and lifetime (30 min) expiry are in `expire_locked`.
- **Crash recovery** runs only with the instance lock plus a per-user recovery lock and the root lock (host_files.c:478-533).
  - It unlinks only owner-private, singly linked regular files with the stage name (`recover_dir`, :217-253).
  - It qualifies the native exclusive rename before arming the root (`file_root_recover`, :255-282).
- **No worker waits under locks.** A stuck worker gets fenced and then detached, never replaced (host_files.c:584-598).

**Tests.** `tests/test_host_files.c` uses deterministic barrier hooks at `FILE_TEST_PARENT`, `READ_CHECKED`, `STAGED`, `PUBLISHING`, `CLAIMED` and `PUBLISHED` (:50-95). Cases covered:
- directory swapped for a symlink mid-open;
- source changed mid-read;
- final name squatted at PUBLISHING and at CLAIMED;
- parent directory replaced;
- cancel at STAGED/PUBLISHING; publish error after claim;
- quota and daily rollover;
- hard links, FIFOs, symlinks, aliased roots and policy alias rejection;
- crash recovery that removes only valid stale stages;
- a competing nested-root instance refused.

Passes on macOS (470 checks).

**Close reason ("Merged into feature/agent-capabilities")** makes no false claims.

---

## md-72z1.16 — W3.2 Windows file backend: COMPLETE (static review)

**Landed:** eb9535c (merge 7330dd8). It adds `src/host/file_root_win32.c`, `tests/host_files_win_fixture.h`, Windows branches in `test_host_files.c`, and the recovery lock in `instance_lock.c`.

**Checked against §2.7 item 1 (Windows):**
- **Handle-relative opens.** Everything goes through `NtCreateFile` with `OBJECT_ATTRIBUTES.RootDirectory` set to the held parent handle and `FILE_OPEN_REPARSE_POINT` (file_root_win32.c:58-78).
  - Reparse points, directories in the wrong position, and files with more than one link are rejected (`info`, :85-90).
  - The volume serial is checked at every step (`on_root`, :268-270).
- **Retained directory handles without delete sharing.** `DIR_SHARE = READ|WRITE`, with no `FILE_SHARE_DELETE` (:16). The handles are held in `FileRoot.dirs` and `FileTransfer.dirs`.
- **Atomic no-replace.**
  - `NtSetInformationFile(FileRenameInformation)` is called with `ReplaceIfExists=FALSE` on the stage handle, renaming within the same directory (:297-316).
  - The stage is opened `FILE_CREATE` with share `READ` only and a protected, user-only DACL (:150-159, :287-290).
- **Root qualification.**
  - Fixed NTFS drive only, and the drive must be a real volume, so SUBST drives are rejected (:177, :199-205).
  - The DACL interpreter rejects ACE types it does not understand. Drop roots must be user-only (`controlled`, :114-148).
- Recovery and qualification mirror POSIX (:321-382). `file_root_sync_dir` honestly makes no directory-flush claim (:509-513), and that is documented.

**Tests.** `test_host_files.c` Windows fixture covers:
- junctions in place of symlinks;
- `CreateHardLinkA`;
- an aliased root through a junction;
- the recovery lock excluding a competing service (:493-533, :585-626).

The test is registered for `host_os == 'windows'` (meson.build:962-973). I could not run it. The close reason claims 561 checks on Windows ARM64.

**Close-reason accuracy.** "Full Windows product build blocked on nostr pkg-config (pre-existing)" is a true disclosure. No bead names that blocker. However, the Windows MSI build and installed checks in md-72z1.37 will compile and link this code in the product, and this bead's acceptance criterion (the suite passes) does not require a product build. Not a gap for this bead. I note it under cross-cutting below.

---

## md-72z1.17 — W3.3 File MCP/viewer/stream/picker adapters: GAPS

**Landed:** 1af4b8e (merge 8db2b5d, after integration merge d3675bf). It adds `src/host/file_mcp.c`, the host stream adapter in `src/host/main.c`, and the viewer UI and state machine in `src/client/main.c` and `ui.cpp`.

### Implemented and wired

- **MCP tools** (file_mcp.c:225-246) cover every §2.4 file tool: `open_read`, `open_write`, `read`, `write`, `finish_read`, `commit_write`, `read_status`, `write_status`, `cancel_read`, `cancel_write`. Two extras: `list_roots` (root IDs only, no file enumeration) and `stat`.
  - Arguments are exact keys (`md_mcp_args_exact`), the handle is 32 hex characters, and integers are bounded.
  - `data` must be canonical base64, with the size checked before decode (:172-182). Chunks are capped at 256 KiB, files at 16 MiB.
  - Read replies use the `large_reply` result path (:256).
  - Authorization is re-checked under `ctx->mu` right before commit (`md_mcp_caller_commit`, mcp_context.c:356-367). An ordered provider revoke reaches the slots through `host_files_mcp_revoke` (main.c:2672).
  - Registered in `main.c:2714`, only for the features that are actually ready.
- **Stream adapter** (main.c:1960-2030 and the pump at :2032-2120):
  - `START {root,path[,size]}` with exact keys.
  - Upload: host CREDIT, then viewer DATA at exact offsets, then auto-commit at the declared length.
  - Download: viewer CREDIT, then host DATA, then a terminal STATE carrying `sha256`.
  - Shared bandwidth bucket; revocation through `host_file_revoke_binding`; local Stop through `host_stop_stream_feature` (:2124-2170).
- **Viewer:**
  - `SDL_DROPFILE` goes to `client_file_drop`, which takes ownership and calls `SDL_free` (main.c:1884-1902, :2185).
  - The F1 "Files" panel has Root ID and Relative path inputs, the dropped file name and size, an explicit **Send file**, **Receive file…**, a progress bar and **Cancel file transfer** (ui.cpp:403-421).
  - The receive side stages into a private spool and verifies the length and the SHA-256 receipt (main.c:1940-1995).
- **Concurrent video and clipboard (unit level).** `test_file_adapters` interleaves an `MD_PKT_CLIPBOARD` control packet and an `MD_PKT_VIDEO_FRAME` with a file transfer, and asserts that all 3 lanes delivered and the bytes are identical (test_host_binding.c:3519-3533). Upload byte equality on disk is checked at :3560-3565. Stop-cancel and cleanup at :3566-3580.
- **MCP stdio round trip** in test_host_binding.c:3195-3290 covers: list_roots, stat, read status, read with pending and replay, upload with write/replay/commit, `published` plus `sha256`, on-disk bytes, and the malformed-argument cases from W3.4.

### Gaps

1. **No test runs the viewer-side file transfer code.**
   - Required: the goal is "viewer drop, send and receive with progress and Cancel", and §5 asks for byte equality on upload and download.
   - Actual: `client_file_drop`, `client_file_start`, `client_file_receive` and `client_file_pump` (src/client/main.c:1884-2060) have no test. Only the host side is tested, against a hand-built peer in test_host_binding.c. `tests/test_client_session.c:12` already `#include`s `src/client/main.c` but never touches the file path.
   - Untested viewer logic: credit and DATA sequencing, receipt verification (`client_file_receipt`, :1930-1938), size cross-checks, the stall deadline, cancel and cleanup, and the hand-off to the save picker. The installed GUI-to-GUI run in md-72z1.37 will eventually cover the happy path, but none of this is environment-blocked.
   - Fix size: **M**. Add a loopback like `clipboard_files_loopback.inc` that drives the real `client_file_*` functions against `host_file_receive`/`host_file_pump`, with upload and download byte equality, a bad-receipt case and cancel.

2. **File tools are not tested over HTTP/NIP-98 or through `mcp-proxy`.**
   - Required: §5 cross-cutting says each feature tests denied, allowed and mid-operation-revoked paths on stdio, on HTTP via `mcp-proxy`, and on the bound stream. §2.4 says to test serialized bounds through the real proxy.
   - Actual: no `tests/*.py` or C test calls `metadesk_files_*` over HTTP. `grep` finds file tool calls only in the stdio test in `test_host_binding.c`.
   - Never exercised: the `large_reply` path for a full 256 KiB read (about 350 KB of base64), `HOST_OWNER_HTTP` ownership keyed by peer, and the live-ACL revoke `match_mcp` branch for HTTP (host_files.c:871-882).
   - A real remote FIPS run is environment-dependent and is not tracked for files.
   - Fix size: **S–M**. Extend `test_cohost.py` or `test_mcp_proxy.py` with a files policy: a 256 KiB read and write round trip over signed HTTP, a denied caller, and a mid-operation revoke.

3. **The download save picker runs after the transfer, not before it.**
   - Required: §2.7 item 5 says "Receive file… … ask for export-root ID and relative path, then open a local Save As picker **before initiating**."
   - Actual: the transfer starts immediately (`client_file_start`, main.c:1904-1928), spools and verifies, and only then calls `md_file_pick_save_async(... "Save received file" ...)` (main.c:1976-1980).
   - Consequences:
     - The user can download up to 64 MiB before choosing a location or cancelling.
     - If the link drops while the picker is open, the already-verified file is discarded (`client_file_pump`, :2001-2004).
   - This ordering is not recorded anywhere: not in the plan, the bead notes or `packaging/flatpak/FILES.md`. FILES.md describes the spool but not the ordering.
   - Fix size: **S**. Either open the picker before START, or record the deviation and its rationale in the plan or docs. Spool-then-pick is defensible because it never leaves a partial final file.

### Deferred and tracked (not counted as gaps)
- Byte-equal upload/download between installed GUIs: md-72z1.37 ("Installed GUI-to-GUI file transfer").
- Upload through a file chooser (plan: "SDL_DROPFILE **or** an explicit file chooser"): md-72z1.38.

**Close-reason accuracy.** "Installed GUI-to-GUI transfer not run (carry to W3.5)" is true, and W3.5 passed it on to md-72z1.37. "Access stop files-*" is true: the generic W1.3b stop maps to `host_stop_stream_feature`, which is tested. No false claims, but the close reason does not mention gaps 1–3.

---

## md-72z1.18 — W3.4 File package + security regression: DEFERRED-TRACKED

**Landed:** bf3b28d (merge 41df953). It adds `tests/test_file_security.c`, the adapter robustness cases in `test_host_binding.c`, `packaging/flatpak/FILES.md`, `tests/test_flatpak_files.py`, and a `finish-args.md` note. No production code changed.

**Acceptance criterion: "No malformed transfer writes outside its destination." Met.**
- Every case snapshots the whole sentinel tree (names, types, identities, link counts, sizes, content hashes) and requires it to be unchanged, or to gain exactly the accepted upload (`same_tree`/`tree_added`, test_file_security.c:107-310).
- Malformed path table: 107 entries, each tried in both directions (:464-496). It covers parent and dot forms, absolute/UNC/drive/stream forms, embedded NUL with an explicit length, C0/C1 controls, invalid and overlong UTF-8 and surrogates, device names including superscript digits, trailing dot or space, wildcards, and the stage namespace in any case. Bounds tests cover length, depth, a component of 300 characters and root-ID aliasing (:497-547).
- Seeded generator with `GENERATED_CASES 1500u` (:34, :665-730).
- Chunk sequencing (:731-879), publish collisions, swaps at backend checkpoints, commit racing cancel and revoke, directory and stage swaps (POSIX only, :1236-1238). The registered `main` runs all of them.
- Adapter robustness through MCP stdio (bad base64, NUL, traversal, offsets, size mismatch at commit; test_host_binding.c:3104-3180) and through the stream (`test_file_stream_malformed`).
- Registered on POSIX and Windows (meson.build:974-977). On macOS: **19,528 checks pass**.

**Flatpak portal behavior.** `FILES.md` documents that the sandbox has no host and no roots, that SaveFile goes through the document portal and publishes no-replace, and that drag-and-drop uses the SDL FileTransfer portal. `test_flatpak_files.py` (registered at meson.build:1467-1468, passes) fails if a manifest gains `--filesystem`, a bus socket, host spawn or `--device=all`. Per §2.9, a real full Flatpak build and portal drag-and-drop on a real compositor are still unqualified. FILES.md says so honestly ("Blocked: GNOME 51 runtime"), and **md-72z1.37** tracks it in its 2026-12-25 comment.

**Related open follow-ups:** md-72z1.38 (upload picker, clearer "exists" message), md-72z1.39 (extend the suite to W3.5 batches), md-014n (bidi and zero-width names).

**Close-reason accuracy.** The "~110 malformed paths, 1500-case generator, swap races, sentinel snapshots" claims are true; the table actually has 107 entries. "Mutation checks confirmed detection" is a process claim I could not check from the tree. "No production bugs found; no production code changed" matches the diff.

---

## md-72z1.19 — W3.5 Clipboard file copies: DEFERRED-TRACKED

**Landed:** d339deb (native primitives), fe6f4d6 (host watch and batches), 21e414d (host and viewer wiring plus loopback test), 3dac42b (revision recheck); merge 6868466. The plan's "W3.5 execution decision" (§2.7, added in d339deb) is the orchestrator-approved contract, so the lack of host-initiated STARTs is not a gap.

**Checked against the execution decision and §2.7 item 6:**
- **Viewer-initiated watch.**
  - The viewer sends a files-read START `{"op":"clipboard_watch"}` (clipboard_files.c:404-412).
  - The host pins the local sources before announcing `{"offer":32hex,"count","bytes"}` (clipboard_files_stream.inc:341-360; worker BATCH_PIN through `file_root_pin_clipboard` plus `file_root_open`, clipboard_files_worker.inc:50-66).
  - Refusals are `{"refused":"too_large"|"not_granted"}` (:249-252, :363-364, :125).
  - The open STATE carries the validated basename and size (:271-278).
  - The host allows one outstanding entry (:173-176), inside the plan's limit of 2.
  - The spool is exposed only after every entry verifies (`entry_receive`, clipboard_files.c:520-536).
  - A new offer invalidates old IDs and terminates in-flight reads (`host_clipboard_sample`, stream.inc:235-245, which calls `host_clipboard_abort_batch`).
- **Viewer to host.**
  - START `{"op":"clipboard_offer","count","bytes"}` (:136-151), then a write START per entry with `clipboard_offer`, `index`, `name`, `size` (:155-167), then COMMAND `{"op":"commit"}` (:184-195).
  - Commit preflights every entry for no-replace and publishes; on partial failure it reports the published count and first failing index (worker.inc:150-185, stream.inc:392-396).
  - Only after commit, and only if the host clipboard revision is unchanged, does the host clipboard get file references (:397-409).
  - Files land in the `clipboard_drop` root, or the first write root (worker.inc:2-4).
- **Limits.** Two batches per host and one per direction per owner (worker.inc:236-241). Each batch is capped at 64 files and 64 MiB. Staged and daily quota accounting apply (:243, :169-178). There is one status-registry operation per batch (`host_clipboard_activity`).
- **Teardown.** Stop, revoke, the generation fence, supersession and disconnect all release pins and staging (`revoke_matching` batches, host_files.c:846-850; `host_clipboard_detach`).
- **Gating.** The host checks the clipboard grant plus direction. The files feature is checked by feature admission and the batch lease (`host_clipboard_lease_*`, stream.inc:9-21).
  - The viewer skips the watch when files-read is missing, and refuses its own upload with a visible notice when files-write is missing (clipboard_files.c:331-334, :417-419).
  - An older host that rejects with `invalid_args` disables clipboard files quietly (`old_host`, :276-283).
  - Flatpak is disabled (`FLATPAK_ID`, :394-396).
- **Native backends.**
  - NSPasteboard file URLs, read and write, rejecting non-file or remote-host URLs (clipboard_macos.m `read_files`/`write_files`), tested on a private pasteboard including the 64-file cap (test_clipboard_macos.m; 11 checks pass).
  - CF_HDROP in clipboard_windows.c, with test_clipboard_windows registered on Windows (meson.build:1865-1867).
  - Linux returns NULL, which is the agreed position, tracked in md-plwt.
- **Private viewer spool.** `mkdtemp` (0700), or a protected owner-only DACL on Windows. The loopback test asserts mode 0700 and cleans up after destroy (clipboard_files_loopback.inc:212-227).
- **Documentation.** docs/access.md:466-490 explicitly records that clipboard plus files-read exposes any file the user can read.

**Tests.** `clipboard files real stream loopback` uses real TCP framing with the real host and viewer adapters and a fake native clipboard (clipboard_files_loopback.inc:149-289). It covers:
- host-to-viewer, including a superseding second offer;
- viewer-to-host publish and setting the host clipboard;
- an over-cap host offer producing a viewer notice;
- missing files-write producing a viewer notice;
- revoke mid-upload with nothing published;
- old-host fallback.

`test_host_files.c:440-490` covers commit preflight conflicts, a partial-publish report and batch revoke. All pass (119 checks plus the host-files run).

**Remaining items, all environment-blocked and tracked:**
- Copy, then paste in a native app, on each platform pair: **md-72z1.37** ("native clipboard file paste on each platform pair (W3.3/W3.5)").
- Linux X11/Wayland backend: **md-plwt**.
- Fuzzing of over-count and over-size batches, malformed upload names and commit racing revoke for batches: **md-72z1.39**.

**Observations (not gaps):**
- When the viewer lacks files-read, a host-to-viewer offer produces only a host stderr line ("clipboard files not sent …", stream.inc:255-258). The viewer gets no notice. That follows from the approved contract, where the watch itself needs files-read.
- `file_root_pin_clipboard` refuses sources whose ancestors include a symlink (for example `/tmp` or `/var` on macOS), and sources on filesystems other than APFS/HFS. Such copies get the "unavailable" refusal. That is conservative but may surprise users, and is worth stating in the docs.

**Close-reason accuracy.** Every listed item matches the code. No false claims.

---

## Cross-cutting note

The Windows product build (`metadesk-host` linking `file_root_win32.c`, `file_mcp.c`, and the clipboard_files .inc code in `main.c`) has not been confirmed in this epic's file beads. md-72z1.16's close reason says the build was blocked on nostr pkg-config. md-72z1.37's Windows MSI qualification would cover it, but no bead names the pkg-config blocker itself. Also, on Windows `test_host_binding` excludes `clipboard_files.c` and `file_actions.c` (meson.build:1744-1746), and the clipboard loopback and `test_file_adapters` are POSIX-only. So on Windows the stream adapters for files and clipboard files have no automated coverage; only the backend suites and CF_HDROP are tested.

## List of gaps

| # | Bead | Gap | Evidence | Fix size |
|---|---|---|---|---|
| 1 | md-72z1.17 | No test runs the viewer-side file send/receive/receipt/cancel code | src/client/main.c:1884-2060 has no test; test_client_session.c includes main.c but does not touch files | M |
| 2 | md-72z1.17 | File MCP tools untested over HTTP/NIP-98 and `mcp-proxy` (large 256 KiB reply, HTTP owner, live-ACL revoke) | only the stdio test at test_host_binding.c:3195-3290; no `metadesk_files_*` in tests/*.py | S–M |
| 3 | md-72z1.17 | Download Save As picker opened after the transfer, against plan §2.7 item 5 ("before initiating"); undocumented and unapproved | src/client/main.c:1904-1928 starts the transfer; picker at :1976 after verification | S |
