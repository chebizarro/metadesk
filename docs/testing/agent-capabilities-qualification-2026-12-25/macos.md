# macOS release-artifact qualification (md-72z1.37, macOS slice)

Date: 2026-12-25. Machine: Apple silicon (arm64, 14 cores), macOS 27.0.1
(26A434), Xcode 27.0 (27A266a), Apple clang 21.0.0, Python 3.15.2.
Branch `qual/macos-release`; the artifacts were built from `4896e540f261`
(clean tree) with nostrc and nostrc-fips pinned at `e61df5198abe`.

Paths: `<wt>` is the qualification worktree; `<cache>` is
`~/Library/Caches/metadesk-md-72z1.37-macos`, where the dependency prefix and
the app build live (see M1 for why it is outside the worktree). The finished
artifacts are copied to `<wt>/qual-out/` (untracked):

| Artifact | SHA-256 |
|---|---|
| `Metadesk-0.1.0.dmg` (23,205,024 bytes) | `0e1cccda280609e702aee9efc581415011d6c91f4940f49d0ad0e567bf304a52` |
| `Metadesk-0.1.0-macos-arm64-adhoc.dmg.cdx.json` (= `macos-dmg.cdx.json` here) | `2cc3cdba223bdd7238b72a7d0c2d5550f03eb42c530fb7dc1fadacb2fd67608b` |
| `Metadesk.app`, `Metadesk Manager.app` | every file in `qual-out/SHA256SUMS` (149 entries; `shasum -a 256 -c SHA256SUMS`: 149 OK) |

Signing: **ad-hoc**. `security find-identity -v -p codesigning` reports
`0 valid identities found`, so `MD_CODESIGN_IDENTITY` stayed `-`
(no hardened runtime, unsigned DMG, no notarization).

## Verdicts

| ID | Check | Verdict |
|---|---|---|
| M1 | Pinned dependency build (`build-deps.py`, 13.0 floor) | PASS |
| M2 | `build-app.sh` app + Manager + DMG (`MD_DMG=1`) | PASS (ad-hoc) |
| M3 | `verify-app.sh` on both apps (stable copies and read-only DMG) | PASS |
| M4 | Minimum OS of every bundled Mach-O (`macho.py`, `vtool`) | PASS |
| M5 | `packaging/smoke-audio.py` against the bundled host | PASS |
| M6 | `packaging/smoke-screenshot.py` against the bundled host | NEEDS-INTERACTIVE |
| M7 | DMG release gates: codecs, FIPS node, inventory, source offers | PASS |
| M8 | DMG SBOM (CycloneDX 1.6) | PASS |
| M9 | Full Meson suite of the release build | PASS (156 OK, 0 fail, 3 skip) |
| M10 | Non-TCC launch path for the interactive plan | PASS |
| M11 | TCC prompts, native dialogs, terminal pane, files row, Stop | NEEDS-INTERACTIVE ([plan](macos-interactive-plan.md)) |
| M12 | Hardware checks | NOT RUN here ([runbook](hardware-runbook.md)) |

### M1 — dependency build: PASS

```sh
MD_DEPS_JOBS=4 python3 packaging/macos/build-deps.py <cache>/deps \
  --downloads <cache>/downloads --nostrc-repo <nostrc git repository>
```

Exit 0 with all 23 pins (`<cache>/deps/deps.lock.json` is byte-identical to
`packaging/macos/deps.lock.json` as written by the builder). Every Git pin
printed `verified Git commit … tree …`; archive pins were rechecked by
SHA-256. Final gates from the logs:

```
minimum-os: PASS: 45 Mach-O images, all slices <= macOS 13.0
codec-inventory: encoder: h264_videotoolbox / decoder: h264 / parser: h264
codec-inventory: PASS: exact minimal codec/parser inventory; LGPL-2.1-or-later
```

The task asked for the dependency directory inside the worktree. The
builder refuses outputs inside the source tree, and that guard is correct:
a first attempt that allowed Git-ignored in-tree outputs got through the
dependency build but `build-app.sh` then failed in Meson with
`meson.build:163: ERROR: Tried to form an absolute path to a dir in the
source tree` (the dependency tree's nostrc sources are passed as
`nostrc_root`). That change was reverted (`3a1e0b9`, `4896e54`) and the reason
is now written at both guards and in `packaging/macos/README.md`. Dependencies
and the app were built under `<cache>`; only the finished artifacts were
copied into `<wt>/qual-out`.

### M2 — app, Manager and DMG: PASS (ad-hoc)

```sh
MD_DEPS_PREFIX=<cache>/deps/prefix MD_MACOS_MIN=13.0 MD_DMG=1 MD_BUILD_JOBS=4 \
  packaging/macos/build-app.sh <cache>/deps/sources/nostrc <cache>/deps/build/nostrc \
  <cache>/app -Dmacos_manager=true
```

Exit 0. Meson summary: `screenshot`, `shell`, `audio` enabled, NIP-46/NIP-5F,
embedded FIPS node `libfipsnode-static 0.2.0` (static). Gates printed:

```
PASS: installed metadesk-host --help (exit 0, no dyld overrides)
PASS: installed metadesk-client --help (exit 0, no dyld overrides)
PASS: installed metadesk-macos-manager --print-client-path (exit 0, no dyld overrides)
PASS: installed metadesk-host carries the embedded FIPS node
Metadesk.app: 24 private libraries, minimum macOS 13.0, arm64
Metadesk Manager.app: 20 private libraries, minimum macOS 13.0, arm64
Built …/Metadesk.app (4896e540f261, nostrc e61df5198abef58f079a22ff1e1b5b9971879eee, signed with '-')
```

### M3 — `verify-app.sh`: PASS

`MD_MACOS_MIN=13.0 packaging/macos/verify-app.sh` on `qual-out/Metadesk.app`,
`qual-out/Metadesk Manager.app` and both apps on the read-only mounted DMG:

```
Metadesk.app:  PASS: 26 Mach-O images, all slices <= macOS 13.0
               host-help: exit 0, 672 images, 24 bundled
               client-help: exit 0, 689 images, 21 bundled
               host-bare: exit 1, 672 images, 24 bundled
               PASS: …/Metadesk.app
Manager:       PASS: 22 Mach-O images, all slices <= macOS 13.0
               manager-client-path: exit 0, 666 images, 18 bundled
               manager-smoke: exit 0, 1177 images, 18 bundled
               client-help: exit 0, 689 images, 21 bundled
               PASS: …/Metadesk Manager.app
```

(`manager-smoke` briefly opens and quits the real Manager window, by design.)

### M4 — minimum OS of every Mach-O: PASS

```sh
python3 packaging/macos/macho.py 13.0 qual-out/Metadesk.app "qual-out/Metadesk Manager.app"
# PASS: 48 Mach-O images, all slices <= macOS 13.0
```

Independent cross-check: `xcrun vtool -show-build` on every Mach-O file in
both bundles (found with `file`) reports `minos 13.0` for all 48.

### M5 — audio smoke: PASS

```sh
python3 packaging/smoke-audio.py qual-out/Metadesk.app/Contents/MacOS/metadesk-host
# PASS: installed host encoded Ogg/Opus and exercised libswresample and SpeexDSP
```

(`build-app.sh` also ran it on the build copy with the same result.)

### M6 — screenshot smoke: NEEDS-INTERACTIVE

Not run; TCC was not bypassed. Three preconditions need a person:
1. **Screen Recording** for the bundled host. This ad-hoc build signs
   `metadesk-host` with the generated identifier
   `metadesk-host-5555494413523de8687d3fa58e725f38b6537247`; its designated
   requirement is its cdhash (`c16d8311ad00b8863c7285b7cefc7db6b4cd844f`), a
   code identity TCC has never seen, so it is not granted.
2. **Accessibility** for the same executable: both MCP modes exit without the
   accessibility backend (verified, see M10), and the smoke uses MCP HTTP.
3. A capture source of about **1310 × 1320 pixels** with a full-screen
   high-entropy image (the smoke requires a 5,100,000-byte to 5 MiB PNG). A
   physical Mac display cannot be set to that size; use a virtual or dummy
   display (`--capture-output id:N`).

Steps: [plan](macos-interactive-plan.md) §3 (I3.1–I3.4) and §7 (I7.1).

### M7 — DMG release gates: PASS

The `packaging/release/macos.sh` post-build steps, run by hand on the
read-only mounted DMG (`hdiutil attach -readonly -nobrowse`), without
signing/notarization:

- `verify-app.sh` for both apps: PASS (M3).
- `reject_codecs` expression: no OpenH264/x264/x265 file in either bundle.
- `embedded FIPS node running as` present in both `libmetadesk.0.dylib`.
- `verify-codecs h264_videotoolbox` built against each app's own FFmpeg
  copies: `PASS: exact minimal codec/parser inventory; LGPL-2.1-or-later`
  for Metadesk.app and Metadesk Manager.app.
- `measure_dmg.py` inventory, then `source_offers.verify` with the GLib
  closure built as the adapter does (GLib 2.90.2 archive, SHA-256 matches the
  pin `edf473b4…32fd`; proxy-libintl `git archive` of the pinned commit;
  recipe files): `Metadesk.app 24 libraries with a reviewed source route`,
  `Metadesk Manager.app 20 libraries with a reviewed source route`.

### M8 — DMG SBOM: PASS

Generated with `packaging/release/assemble.py`'s own `component`,
`bundle_libraries`, `hashes` and `prop` helpers from the measured inventory
(the full `assemble()` needs the whole release matrix). Committed here as
[`macos-dmg.cdx.json`](macos-dmg.cdx.json): CycloneDX 1.6; metadata component
`metadesk` 0.1.0 with `git-revision` `4896e540f261`; the DMG application
component (SHA-256 above, `signing` "Unsigned DMG; ad-hoc apps",
`codec-policy` "FFmpeg 8.1.2 LGPL, `h264` decode/parser, `h264_videotoolbox`")
containing both app components with their measured libraries and SHA-256
(24 and 20) plus the FFmpeg component; nostrc `e61df519…` and Dear ImGui
1.90.4. It contains no producer paths.

### M9 — full Meson suite of the release build

```sh
NOSTRC_TEST_ISOLATION=1 DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent \
  meson test -C <cache>/app/build --num-processes 4 --print-errorlogs
```

**PASS**: exit 0, `Ok: 156  Fail: 0  Skipped: 3` (159 tests, run on the
shared machine with 4 processes). None of the md-mnc2 load-flaky tests
failed (`encrypted management store private relays`, `NIP-5F host session
quoted seal` and the rest passed first time), so no rerun was needed. The
three skips are the tests' own exit 77 conditions, not failures:

- `host PTY POSIX escape-fallback`: built without `HAVE_PTY_SYSTEMD`
  (Linux-only; no systemd scope to fall back from).
- `FIPS native LAN snapshot and exact-peer dial`: "set
  `MD_TEST_NATIVE_LAN=1` for native multicast".
- `live - AX owned clicks and native video`: needs `MD_A11Y_LIVE_TESTS=1`
  and an Accessibility grant (interactive).

### M10 — non-TCC launch path: PASS

Run by the agent with the installed copy staged outside `~/Documents`, to
check the interactive plan's commands without touching capture (`--no-capture`):

- §1: `nip5f-crypto` compiled against the bundled `libmetadesk.0.dylib` and
  `libcjson.1.dylib`; throwaway keys and identities generated; the private
  relay and two NIP-5F signers printed `fixture ready`.
- §2 exactly as written: `account add`/`bind-role` for host and client roles
  (exit 0), `access add` for client (`video,agent`) and agent (`agent`), and
  `access list` printed both principals with those grants.
- §3: the host as a private launchd job from the bundle. Findings fixed in
  the plan before handing it over:
  - with `--socket-signer` plus `--with-stream --mcp-allow-host-list` the
    host exits with `ERROR: --mcp-allow-host-list needs a saved host role`;
    the plan now uses the saved role and `NOSTR_SIGNER_SOCK`;
  - both MCP modes exit when the accessibility backend is unavailable
    (`host[mcp]: accessibility backend unavailable`, exit 1); the plan now
    grants Accessibility first (I3.2) and starts MCP only afterwards.
  Without MCP the job runs (`state = running`) and
  `metadesk-host access --socket … features` returned
  `files-read`, `files-write`, `shell` = `ready`/`armed: true` (screenshot and
  audio `disabled` under `--no-capture`).
- §5: `metadesk-client --no-display` connected: session request DM
  acknowledged by the relay, `session accepted`, `TLS connected (TLSv1.3)`,
  `client: connected`; it reported `requested feature not granted: files-read`
  and `shell` because feature grants need the Manager (I4.4).
- Fixture counters at the end: relay REQ 9 / EOSE 9 / OK 4; host signer
  `sign_event` 7, client signer `sign_event` 1.
- `md-mcp-call.py` (the runbook's driver) failed cleanly against the
  ungranted stdio host and passed a fake-server run covering `@geometry`,
  `@region` with negative offsets, pending→ready collection and saved blocks.

### M11 — interactive checks: NEEDS-INTERACTIVE

TCC prompts for Screen Recording and system audio, the PTY child's TCC
attribution, the terminal pane, native save dialogs (viewer) and open dialog
(Manager **File → Import Hosts…**; the viewer has no open panel, uploads start
by drag-and-drop), the files status row including root loss at runtime, and
per-operation and per-feature **Stop** in the Manager. Exact steps:
[macos-interactive-plan.md](macos-interactive-plan.md). No dialog was
answered by the agent.

## Interactive results

(To be filled in by the operator, one row per plan step ID.)

| Step | Verdict | Evidence |
|---|---|---|

## Changes on this branch

- `bfc784a` `MD_BUILD_JOBS` limits `build-app.sh` compile parallelism
  (the app build used Meson's default job count on a shared machine).
- `cdfd01e`/`a6f59da` allowed Git-ignored in-tree outputs; reverted by
  `3a1e0b9`/`4896e54`, which also document why the guards exist.

## Follow-ups (not filed by this agent)

1. MCP needs an accessibility backend even for screenshot, audio, files and
   shell tools (`src/host/main.c` `host_run_mcp` and the co-host path exit
   when `md_a11y_is_connected` is false). On macOS that adds an Accessibility
   grant to every MCP use of the new features; decide whether feature tools
   should be served without the tree.
2. The ad-hoc host executable gets a generated signing identifier and a
   cdhash designated requirement, so TCC grants are lost on every rebuild
   (stable signed helper identity is md-wdi3).
3. `smoke-screenshot.py`'s near-cap full-frame requirement cannot be met on a
   physical Mac display; consider a region-based near-cap variant.
4. macOS 27 warns that `hdiutil attach/detach` (used by
   `packaging/release/macos.sh`) are deprecated in favour of
   `diskutil image attach` / `diskutil eject`.
5. The files status row after a root is lost at runtime still needs a
   readiness callback from `host_files` (listed on md-72z1.37; plan I6.7
   records the observed behavior).
6. A Windows host has no Manager, so remote principals cannot be given
   feature grants there (`access add` only edits base capabilities); the
   hardware runbook marks Windows-host feature checks BLOCKED until a CLI or
   Manager path exists.
7. The viewer has no native open panel; uploads start only by drag-and-drop
   (plan I6.6). Add a "Choose file…" button if keyboard-only upload matters.
