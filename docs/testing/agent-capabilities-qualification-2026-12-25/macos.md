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
| M11 | TCC prompts, native dialogs, terminal pane, files row, Stop | NEEDS-INTERACTIVE ([checklist](macos-interactive-plan.md)) |
| M12 | Hardware checks | NOT RUN here ([runbook](hardware-runbook.md)) |
| M13 | Integration build `app-int` (`07a8c73`): `verify-app.sh`, `smoke-audio.py`, Mach-O floor, signatures | PASS |
| M14 | MCP feature tools without Accessibility (`app-int`, stdio and co-host HTTP) | PASS (files; screenshot/audio need TCC: checklist step 39) |
| M15 | Non-TCC commands of the checklist on `app-int` (grant CLI, client transfer exit codes, revoke) | PASS |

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

The owner runs these by hand with the numbered checklist
[macos-interactive-plan.md](macos-interactive-plan.md), against the `app-int`
build. It covers:

- the Screen Recording and system-audio prompts, and the shell child's
  attribution (`screencapture` from the terminal pane);
- the viewer's **Send file…** (`NSOpenPanel`) and **Receive file…**
  (`NSSavePanel`), including existing names and Cancel, the typed-path
  fields and drag-and-drop;
- the Manager's open panel, Host Features rows, the files operation row, and
  per-operation and per-feature **Stop**;
- `access grant-features` for the agent;
- MCP without Accessibility, with screenshot and audio;
- `smoke-screenshot.py` on the real display;
- revoking the privacy grants (`tccutil` plus System Settings).

No dialog was answered by the agent.

## Integration build re-check (`app-int`)

The orchestrator rebuilt both apps and the DMG from
`feature/agent-capabilities` at `07a8c73` (md-lyku, md-72z1.38, .40, .41)
with this slice's cached dependency prefix, into
`<cache>/app-int/`. This branch was fast-forwarded to the same commit before
the checks below.

### M13 — `app-int` artifacts: PASS

```sh
(cd <cache>/app-int && shasum -a 256 -c SHA256SUMS)              # 149 OK, 0 failed
MD_MACOS_MIN=13.0 packaging/macos/verify-app.sh <cache>/app-int/Metadesk.app
MD_MACOS_MIN=13.0 packaging/macos/verify-app.sh "<cache>/app-int/Metadesk Manager.app"
python3 packaging/smoke-audio.py <cache>/app-int/Metadesk.app/Contents/MacOS/metadesk-host
python3 packaging/macos/macho.py 13.0 <cache>/app-int/Metadesk.app "<cache>/app-int/Metadesk Manager.app"
codesign --verify --deep --strict <both apps>
```

```
Metadesk.app:  PASS: 26 Mach-O images, all slices <= macOS 13.0
               host-help: exit 0, 672 images, 24 bundled
               client-help: exit 0, 689 images, 21 bundled
               host-bare: exit 1, 672 images, 24 bundled
               PASS: …/app-int/Metadesk.app
Manager:       PASS: 22 Mach-O images, all slices <= macOS 13.0
               manager-client-path: exit 0, 666 images, 18 bundled
               manager-smoke: exit 0, 1177 images, 18 bundled
               client-help: exit 0, 689 images, 21 bundled
               PASS: …/app-int/Metadesk Manager.app
smoke-audio:   PASS: installed host encoded Ogg/Opus and exercised libswresample and SpeexDSP
macho.py:      PASS: 48 Mach-O images, all slices <= macOS 13.0
codesign:      both apps verify (ad hoc)
```

`Metadesk-0.1.0.dmg`: 23,188,707 bytes, SHA-256
`fed6fce264e9da1e2b819d21459c336fb29b3ebd3d31718d9182f2de3acb5599`. The host's
ad-hoc identifier is `metadesk-host-55554944766d19c56b2533c69879ee932908e42d`
(it differs from the `qual-out` build's, as expected for a rebuild).

### M14 — MCP feature tools without Accessibility: PASS (files)

Accessibility is not granted to the `app-int` host, which never prompts for
it (`AXIsProcessTrusted` only). I ran the stdio host directly with a
`files-read`/`files-write` policy, `--no-input --no-capture`, and drove it
with `qual-out/tools/md-mcp-call.py`:

```
host[mcp]: accessibility backend unavailable (macOS Accessibility permission not granted to this executable: System Settings > Privacy & Security > Accessibility); accessibility tools omitted, serving feature tools
host[mcp]: serving on stdio
tools: metadesk_files_cancel_read metadesk_files_finish_read metadesk_files_list_roots metadesk_files_open_read metadesk_files_read metadesk_files_read_status metadesk_files_stat
metadesk_files_read: {"size": 20, "next_offset": 20, "sha256": "e4a985fe…3743", "eof": true, …}   (= shasum of the exported file)
metadesk_click: {"error": {"code": -32602, "message": "Unknown tool"}}
```

The co-host HTTP path (`--with-stream --mcp-http`, launchd job, agent over
`mcp-proxy`) gave the same result in M15. No accessibility tool was listed,
`metadesk_find` returned "Unknown tool", and the files read matched the
SHA-256. Screenshot and audio over MCP need Screen Recording, so they are
checklist step 39.

The first stdio run disabled the write root, because that folder had mode
`0755`. The host requires a write root owned by the user with no group or
other access, and on macOS no ACL entries. The standard Desktop, Documents and
Downloads folders all carry a `group:everyone deny delete` ACL. Nothing
documented this, so `docs/access.md` now states the rule. The checklist
already creates its roots with `mkdir -m 700`.

### M15 — non-TCC commands of the checklist: PASS

The agent extracted the checklist's own shell blocks for steps 1, 4–9, 14
and 36–42 and ran them verbatim in `zsh` (all blocks also pass `zsh -n` and
`bash -n`). Two changes kept it away from privacy prompts: `--no-capture` was
added to both `host_job` calls, and the client's grant used
`access grant-features` in place of the Manager step 13. Results, in order:

- Fixture ready. `access list` showed `video,agent` and `agent`.
- `host_job policy-a` then `host_job policy-b "${MCP[@]}"`: both bootstraps
  returned 0. The first validation run found that `launchctl bootout` returns
  before the job is gone, so the checklist now waits for it (`host_stop`).
- `host.err`: "accessibility tools omitted, serving feature tools", then
  "co-host serving on HTTP".
- Step 9: "The host did not grant files-read to this viewer (exit 4)", `exit=4`.
- Step 14: `features_v1:none` → `features_v1:files-read` →
  `features_v1:screenshot,audio-record,files-read`, each `exit=0`. `shell`
  without the flag gave "access: granting shell requires
  --i-understand-shell-runs-commands. This grant runs arbitrary commands as
  you." and `exit=2`.
- Step 36: "File sent and verified … -> drop/notes.txt" (the local name was
  kept), "-> drop/cli-report.txt", "File saved … <- out/hello.txt", three
  times `exit=0`, then `ALL-SAME`.
- Step 37: the host's "already has "cli-report.txt" … such as "cli-report
  (1).txt"" with `exit=3`; the local "already exists … such as "cli-hello
  (1).txt"" with `exit=3` (before connecting).
- Step 38: `not_found` gave `exit=4`; the missing and the 64 MiB + 1 uploads
  gave `exit=6`.
- Step 39 over `mcp-proxy` (HTTP): only the granted read-side files tools
  were listed; the read SHA-256 matched; `metadesk_find` returned "Unknown
  tool".
- Step 40: after `revoke-features` the row was
  `features_v1:screenshot,audio-record`; the files tools disappeared, and
  `metadesk_files_open_read` returned `denied`.
- Step 42: `HOST-STOPPED`. Fixture counters: relay REQ 29, EOSE 29, OK 18.

## Interactive results

The owner records results in the [checklist's results
table](macos-interactive-plan.md#results) and copies the verdicts here when
done.

## Changes on this branch

- `bfc784a` `MD_BUILD_JOBS` limits `build-app.sh` compile parallelism
  (the app build used Meson's default job count on a shared machine).
- `cdfd01e`/`a6f59da` allowed Git-ignored in-tree outputs; reverted by
  `3a1e0b9`/`4896e54`, which also document why the guards exist.
- Fast-forwarded to `feature/agent-capabilities` (`07a8c73`).
- `docs/access.md`: file-root ownership rules (write roots `0700`, no ACL on
  macOS), so a refused root is no longer a silent mystery.
- `qual-out/tools/md-mcp-call.py` (untracked; copy in the runbook's Appendix
  A): collects `files_stat`/`open_read`/`open_write` through their `_status`
  tools, repeats pending `files_read`/`write`/`commit_write`, and saves file
  `data` as a file printed by size and SHA-256.

## Follow-ups (not filed by this agent)

Resolved by the work merged from `feature/agent-capabilities` (re-checked on
`app-int`):

- MCP needing the accessibility backend for feature tools: md-72z1.40 (M14,
  M15).
- `smoke-screenshot.py` needing a 1310 × 1320 display: md-72z1.41 now
  derives its cases from the display (checklist step 41).
- No feature-grant path without a Manager (Windows): md-lyku
  `access grant-features` (M15).
- The viewer had no open panel: md-72z1.38 **Send file…**, typed paths and
  `--send-file`/`--receive-file` (M15; dialogs are checklist steps 24–31).

Still open:

1. The ad-hoc host executable gets a generated signing identifier and a
   cdhash designated requirement, so privacy grants are lost on every rebuild
   (`qual-out` and `app-int` already differ). A stable signed helper identity
   is md-wdi3.
2. The launchd-run `metadesk-host` is recorded by path, so
   `tccutil reset … dev.metadesk.Metadesk` does not remove its grant
   (`tccutil reset ScreenCapture metadesk-host-…` gives "No such bundle
   identifier"). Removal is manual in System Settings until md-wdi3 gives it
   a stable identity.
3. `host[files]: write root 'ID' disabled` does not say why (ownership, mode,
   ACL, overlap with a read root, or an unqualified filesystem). The docs now
   list the rules; the log line should name the failed check.
4. macOS 27 warns that `hdiutil attach/detach` (used by
   `packaging/release/macos.sh`) are deprecated in favour of
   `diskutil image attach` / `diskutil eject`.
5. The files status row after a root is lost at runtime still needs a
   readiness callback from `host_files` (listed on md-72z1.37; checklist step
   35 records the observed behavior).
