# Windows ARM64 qualification — md-72z1.37 (2026-12-25)

Slice: **windows** of md-72z1.37. Shared Windows 11 ARM64 VM (QEMU, 10 vCPU),
MSYS2 CLANGARM64, clang 23.1.5, Meson 1.12.1, nostrc `e61df5198`. Work ran in
an isolated lane directory under the admin profile (`<lane>` below) and was
driven over SSH; interactive checks ran in **console session 1** through
one-shot scheduled tasks (`InteractiveToken`). The VM has **UAC disabled**
(`EnableLUA=0`), so every token of the admin account is elevated whatever
the task's run level; the only non-elevated subject is the temporary
standard user `md-qual` (member of `Users` only, Medium integrity), started
from the console session with `CreateProcessWithLogonW`. No reboot, UAC,
display, audio-endpoint or other system setting was changed.

Branch commits (all `md-72z1.37:`):

| Commit | Change |
|---|---|
| `ea222d5` | build libvterm privately (locked archive, static) for the shell-enabled product |
| `685a585` | link `instance_lock.c` into the Windows host-files test targets |
| `e2210a7` | accept owner-only `mcp-proxy --key-file` files on Windows |
| `136672d` | run the clipboard and viewer file loopbacks on Windows |
| `98ced9d` | CF_HDROP layout, foreign-list and Explorer-copy assertions |
| `3f7a95f` | own the Windows OpenH264 cache as the user under elevated tokens |
| `8dfff28` | Windows MSI SBOM generator (`packaging/windows/sbom.py`) |
| `65df6d4` | Windows screenshot-smoke prerequisites in `packaging/README.md`; this record |
| `72099d7` | SBOM: read the `-Sign` path's BOM-prefixed manifest |

## Verdicts

| # | Check | Verdict |
|---|---|---|
| 1a | Shell-enabled product build with libvterm (`build-arm64.sh`, clean, end to end) | **PASS** (after fixes) |
| 1b | File service and clipboard file adapters link and run | **PASS** |
| 1c | Windows Meson suite | **PASS** with documented runtime (see below); 2 SKIP remain |
| 2a | MSI build (`build-msi.ps1`, WiX 5.0.2 in the profile, ICE validation) | **PASS** |
| 2b | Per-user install/uninstall lifecycle (`test-install.ps1`) | **PASS** (as `md-qual`) |
| 2c | `smoke-audio.py` against the installed host | **PASS** |
| 2d | `smoke-screenshot.py` against the installed host | **BLOCKED** (near-cap size only; everything else ran) |
| 2e | Windows SBOM | **PASS** (new generator; the release assembler had no Windows cell) |
| 3a | Non-elevated `test_pty_conpty` (ConPTY registration, policy shell/cwd, Job cleanup, host loss with detached grandchild) | **PASS** (`md-qual`, session 1) |
| 3b | Elevated interactive session denied | **PASS** (session 1, elevated) |
| 3c | `md-qual` and its profile deleted | **PASS** (both instances) |
| 4a | Clipboard files and viewer files real-stream loopbacks on Windows | **PASS** (ported) |
| 4b | CF_HDROP runtime assertions in a console session | **PASS** |
| 5a | WASAPI live loopback (real render endpoint, demand close/reopen) | **PASS** ×3, 0 discontinuities |
| 5b | WASAPI default-device change, session lock | **BLOCKED** → runbook |
| 5c | WASAPI endpoint removal (source lost, re-arm) | **BLOCKED** → runbook |
| — | Extra: management pipe rejects a second local user | **PASS** (`md-qual`) |
| — | Extra: native output enumeration in the console session | **PASS** |

## 1. Shell-enabled product build

Earlier rounds reported "blocked on deps / nostr pkg-config". The exact
causes were:

1. The VM's MSYS2 has no `make`, `patch` or `cmp`. They were extracted into
   the lane from MSYS2 packages whose SHA-256 matched the signed sync
   database entries; nothing was installed into MSYS2.
2. `mingw-w64-clang-aarch64-libvterm` is not installed on the VM, so
   `shell=enabled` could not configure. Fixed on the branch (`ea222d5`):
   `build-arm64.sh` builds libvterm 0.3.3 privately from the same locked
   archive as the macOS and Flatpak producers (`sources.lock.json`, SHA-256
   `09156f43…`) and links it statically. `stage.py` requires `vterm_new`
   to be defined in both executables, no `libvterm*` DLL in the closure,
   ships `licenses/libvterm-LICENSE` and records a static receipt;
   `build-msi.ps1` checks the receipt against the lock;
   `THIRD_PARTY_NOTICES.md` was regenerated (`notices.py --write`).
3. A Meson link bug left `host_instance_lock_files` unresolved in
   `test_host_audio.exe` and `test_mcp_screenshot.exe` (`685a585`).

nostr pkg-config was **not** a blocker: Meson found the nostrc build-tree
libraries.

Clean run from the pinned inputs (`fetch-sources.py` had verified every
lock hash, including `libvterm: SHA256 verified`), at `3f7a95f`:

```
bash metadesk/packaging/windows/build-arm64.sh inputs <lane>/build
Run-time dependency vterm found: YES 0.3.3
    shell             : enabled
Staged 47 ARM64 PE files; 36 MSYS2 runtime packages
PASS: installed host encoded Ogg/Opus and exercised libswresample and SpeexDSP
PASS: ARM64 product, private runtime closure and exact LGPL FFmpeg inventory
```

The host-files service (`host_files.c`, `file_root_win32.c`) and the
clipboard/viewer file adapters link into `metadesk-host.exe`,
`metadesk-client.exe` and `test_host_binding.exe`; they run in the
loopbacks below and in `host files` (792 checks).

### Windows Meson suite

`meson test -C <lane>/build/product --num-processes 2 --no-rebuild`
(90 tests): **82 OK, 2 FAIL, 1 TIMEOUT, 5 SKIP**.

* `encode/decode round-trip`, `capture geometry sync` (FAIL) and
  `host_binding` (TIMEOUT) are the documented stock-FFmpeg dependency
  (`docs/testing/windows-build.md`, Media Foundation prerequisite): Meson
  prepends `C:/msys64/clangarm64/bin` to the test PATH, so the tests load
  MSYS2's stock `avcodec-63.dll` (SHA-256 `76419b6f…`), whose `mfenc.c`
  buffers the first MF frame. A loaded-module probe showed the stock DLL in
  Meson's order and the private DLL with the private directory first. With
  the documented method (the corrected private `avcodec-63.dll` `1f79b119…`,
  `avutil-61.dll` `285d685c…`, `swresample-7.dll` `353ab7b2…` copied beside
  the test executables, then removed), all three passed twice:
  `capture geometry sync` OK 0.65 s / 0.69 s, `encode/decode round-trip`
  OK 0.99 s / 1.06 s, `host_binding` OK 11.86 s / 11.82 s. The MSI ships the
  corrected DLLs (its SBOM lists `avcodec-63.dll` `1f79b119…`).
* SKIP, then run where they need to run:
  * `WASAPI live loopback (opt-in)`: see 5a (PASS ×3 in the console).
  * `Windows private-station clipboard text`: SSH cannot create a window
    station; the same executable passed in console session 1 (4b).
  * `Windows management pipe rejects second local user`: run with
    `md-qual` credentials: `PASS: different TokenUser SID: local CreateFileA
    returned 5 (ERROR_ACCESS_DENIED) before SID handshake`.
  * `session outputs native enumeration`: in console session 1,
    `native outputs: 2, switch support: 1 … PASSED: 3 checks`.
  * `FIPS native LAN snapshot and exact-peer dial`: opt-in multicast test
    (`MD_TEST_NATIVE_LAN=1`, may need a firewall prompt); not run here.

Fixed during the suite runs:

* **Product bug, `3f7a95f`.** The OpenH264 cache created its private
  `metadesk\openh264` directories with an owner-less SDDL. Under an
  elevated token (UAC disabled, or Run as administrator) new objects are
  owned by Administrators, the private-directory check requires the user,
  and every fetch failed (`unsafe cache ancestor ownership, ACL or reparse
  point`). The SDDL now sets `O:<user>` like the other private-object
  creators. `test_openh264_fetch` asserts user ownership of the cache and
  binary and prints the token's default owner (`not the user (elevated)` on
  this VM). Its scratch moved from `%TEMP%` to the LocalAppData known folder:
  MSYS2's `C:\msys64\tmp` grants Authenticated Users Modify, which the cache
  correctly refuses as an ancestor. Passes over SSH (MSYS TEMP) and in the
  console session.
* **Product bug, `e2210a7`.** `mcp-proxy --key-file` refused every key file
  on Windows: the UCRT copies the owner's permission bits into group/other,
  so the POSIX `st_mode & 077` check always failed. Windows now uses the
  owner-only DACL rule of `--mcp-token-file` (`md_win_read_path`). New test
  `Windows mcp-proxy owner-only key file`: owner-only key accepted
  (`signing as c6047f9441ed`), refused after granting Everyone read, refused
  in a non-private directory.

macOS (this branch, `meson test -C build-agent --num-processes 4`):
**134 OK, 0 FAIL, 4 SKIP** (POSIX escape fallback, FIPS embedded node,
FIPS native LAN, AX live). Packaging units: `test-packaging.py` 10 OK on
macOS after the final SBOM commit (`72099d7`, BOM-tolerant manifest read for
the `-Sign` path); on Windows `Windows MSI packaging authoring` passed with
the earlier 9 (including the SBOM tests). `test_notices.py` OK.

## 2. MSI, installed smokes and SBOM

WiX 5.0.2 (`5.0.2+aa65968c`, x64 under emulation) was extracted into the lane
with `msiexec /a` after checking the official MSI's SHA-256 (`097383B2…`; the
upstream MSI is not Authenticode-signed).

```
build-msi.ps1 -Stage <lane>\build\stage -Output <lane>\msi -Wix <wix.exe> -Python <clangarm64 python>
MSI ICE validation passed; validation warnings retained in output log.
DRY RUN: unsigned payload and MSI; no signing store accessed.
metadesk-0.1.0-dev-arm64.msi  40,161,081 bytes  SHA-256 7F6D22CC…E1428E4A
validation: errors=0, ICE91=130 (expected per-user payload), other warnings 0
```

The MSI installs **per user** (`Scope=perUser`; `AssignmentType 0`). The admin
profile already holds a leftover Metadesk Start-menu folder and
`HKCU\Software\Metadesk.Installer` from an install on 12/23 (no registered
product); `test-install.ps1` correctly refuses to run there ("use a private
test user") and that state was not touched. All MSI steps therefore ran as a
fresh `md-qual` profile, from the console session:

* `test-install.ps1 -Msi … -EvidenceDirectory …`: exit 0 —
  `metadesk-host --help` and `metadesk-client --help` exit 0 from a fresh
  cmd, resolved from `%LOCALAPPDATA%\Programs\Metadesk-W10-Test`;
  `PASS: files, install directory, shortcuts, installer registry, product
  registration and user PATH removed/restored`.
* Isolated install for the smokes (`INSTALLDIR=%LOCALAPPDATA%\Programs\Metadesk-md72z137`):
  state 5, per-user, **47 installed PE hashes match `runtime-manifest.json`**,
  both shortcuts, `metadesk-host 0.1.0-dev`.
* `smoke-audio.py <installed>\metadesk-host.exe`: `PASS: installed host
  encoded Ogg/Opus and exercised libswresample and SpeexDSP`.
* `smoke-screenshot.py`: **BLOCKED (size band only).** The installed host ran
  as standalone MCP HTTP with the saved host role (NIP-46 `account pair` +
  `bind-role host nip46`, private relay, fixture signer), a live allowlist
  (`host allowlist loaded (v1): 2 member(s), 1 with agent`) carrying
  `agent` and `screenshot` for a disposable key, an owner-only policy
  enabling `screenshot` and `--capture-unattended`. The installed
  `mcp-proxy` signed NIP-98, the screenshot tools were advertised, DXGI
  duplicated `\\.\DISPLAY1 (1024x768)` showing a full-frame random-RGB
  pattern, and the host returned a **2,364,215-byte PNG** — the
  incompressible maximum for 1024×768. The smoke then fails its
  `5,100,000 < size ≤ 5 MiB` requirement, which needs about 1.7 million
  capture pixels. Raising the console resolution is a machine-wide display
  setting outside the granted permissions (and the live owner session).
  Run on a ≥1310×1320-pixel test display.
* Uninstall: product state −1; install directory, Start menu and installer
  key gone; user PATH restored.

SBOM: the release assembler (`packaging/release/assemble.py`) writes
CycloneDX only for the hosted release matrix, which has no Windows cell, so
there was no Windows generator. `packaging/windows/sbom.py` (`8dfff28`)
reuses the assembler's component shapes over the stage's
`runtime-manifest.json` and refuses a stage whose PE files or source lock
changed. On the clean stage:

```
sbom.py --stage <lane>\build\stage --msi <lane>\msi\metadesk-0.1.0-dev-arm64.msi \
  --revision 3f7a95f5e82c3daf16a6e740322efdbd2fcaffff --signing unsigned --output …cdx.json
CycloneDX 1.6; metadesk 0.1.0-dev; MSI sha256 7f6d22cc…; 53 components:
47 PE files (40 with MSYS2 package/version/license), FFmpeg 946fcce0 (LGPL),
nostrc e61df519 (static, libmetadesk-0.dll), secp256k1 6e2c8bc4 (static),
libvterm 0.3.3 (static, MIT), Dear ImGui 1.90.4, cacert.pem 2026-12-03
```

## 3. ConPTY, Job cleanup and elevation

`test_pty_conpty.exe` and its CLANGARM64 DLL closure were copied to a shared
directory readable (RX) by `md-qual`. Results:

| Subject | Session | Token | Run | Result |
|---|---|---|---|---|
| `md-qual` | 1 | Medium, `Users`, not admin | full | exit 0: `ConPTY policy shell/cwd/env, echo, exit code, resize, detached grandchild cleanup and host-loss Job cleanup passed` |
| `md-qual` | 1 | non-elevated | `--expect-disabled` | exit 1 (control: registration is allowed) |
| admin | 1 | elevated | `--expect-disabled` | exit 0: `ConPTY registration denied: session=1 elevated=1` |
| admin | 1 | elevated | full | exit 1 at registration (control) |
| admin (SSH) | 0 | elevated | `--expect-disabled` | exit 0: `ConPTY registration denied: session=0 elevated=1` |

The full run covers the four policy rejections (missing shell, directory as
shell, file as cwd, missing cwd — four `policy shell_executable or
shell_cwd is invalid` lines), the policy launch env/cwd and exit code 23,
resize, kill-on-close Job cleanup of a `DETACHED_PROCESS` grandchild, and
host loss: a separate host process is killed with `TerminateProcess` and the
fixture shell and its detached grandchild must both exit. `whoami /groups`
for `md-qual` showed `BUILTIN\Users`, `INTERACTIVE`, `CONSOLE LOGON` and
`Medium Mandatory Level`.

`md-qual` was created twice (ConPTY; then MSI/smokes), each time with a fresh
random password, and deleted each time with its profile:
`user exists: False`, `profile dir exists: False`, `profile registry: False`.

## 4. File and clipboard stream adapters on Windows

* The POSIX-only `clipboard files real stream loopback` and `viewer file
  transfer real stream loopback` now build and run on Windows (`136672d`).
  A shared fixture (`tests/file_loopback_fixture.inc`) supplies owner-only
  roots (SDDL `O:<sid>D:P(A;OICI;FA;;;<sid>)`), `C:/` policy spellings,
  native-path expectations for clipboard lists and Save As results, the
  instance lock and an OWNER RIGHTS-only spool check. Windows full suite: OK
  0.09 s and 0.11 s (serial; `is_parallel` off on Windows); macOS unchanged
  and OK.
* CF_HDROP (`98ced9d`), `test_clipboard_windows.exe` in console session 1:
  `CF_HDROP checks passed in session 1 (private window station)`,
  `PASSED: 53 checks`. It checks the written `DROPFILES` (wide, header
  offset, both paths including `UTF-8 ✓`), a legacy ANSI list, refusal of an
  unterminated list, of `MD_CLIPBOARD_MAX_FILES + 1` entries and of an empty
  list, refusal of relative paths, acceptance of UNC paths, and an
  Explorer-style copy (`SHCreateDataObject` over two real files +
  `OleFlushClipboard`) read back as the same UTF-8 paths.
* Not ported: `test_file_adapters` (MCP stdio file tools, inside
  `test_host_binding.c`). It drives the stdio server over POSIX `pipe()`
  descriptors and uses `mkdtemp`/`flock`/`O_DIRECTORY` and `/tmp` escape
  vectors; Windows needs the anonymous-pipe driver of `test_mcp_stdio_win.c`
  and `C:`/UNC escape vectors. It exercises MCP file tools, not the stream
  adapters; follow-up.

## 5. WASAPI

`MD_TEST_WASAPI_LIVE=1 test_audio_wasapi.exe --live`, console session 1,
default render endpoint (`High Definition Audio Device`, virtual), three
runs, each exit 0:

```
WASAPI live tone: 24000 frames at 48000 Hz, tone 1000 Hz, rms 0.071, timestamp error <= 0.001 ms, discontinuities 0
WASAPI live silence: 24000 zero frames, 0 non-zero after onset, timestamp error <= 0.001 ms
WASAPI live reopened: 24000 frames at 48000 Hz, tone 1000 Hz, rms 0.071, timestamp error <= 0.001 ms, discontinuities 0
WASAPI live loopback: PASS
```

The earlier "1–3 flagged discontinuities after a reopen" did not reproduce
in 3/3 runs on this virtual device; it still needs real ARM64 hardware.

Runbook (not safe on the shared VM):

1. **Default-device change.** Needs a second active render endpoint (the VM
   has one) and changes the default for every session. On a dedicated
   machine: start capture with demand, switch the default output in Sound
   settings, expect the pinned source to report loss (or continue on its
   pinned endpoint) and a fresh arm to follow the new default; no PCM after
   loss, no silent substitution.
2. **Session lock.** Locking the console would disrupt the shared owner
   session. On a dedicated machine: with demand, press Win+L; expect the
   WTS session notice to stop capture without PCM while locked, then a new
   demand after unlock to re-arm.
3. **Endpoint removal.** Endpoint state is machine-wide
   (`HKLM\…\MMDevices\Audio\Render\{id}\DeviceState`); disabling needs
   admin rights and affects every session and lane, so there is no per-user
   disable. On a dedicated machine: with demand, disable the endpoint in
   Device Manager (or unplug USB audio); expect `lost` once and no further
   pushes, then re-enable and confirm a new arm captures the tone again.

## Follow-ups

* Meson's Windows test PATH loads MSYS2's stock FFmpeg ahead of the private
  corrected build, so three tests fail unless the documented DLL copy is
  used. A Meson-side fix (e.g. a build-time copy of the corrected runtime
  beside test executables) would make the plain suite meaningful.
* Port `test_file_adapters` to Windows (anonymous-pipe stdio driver,
  Windows escape vectors).
* Screenshot near-cap smoke on a ≥1310×1320 capture-pixel Windows display.
* WASAPI default-device change, session lock, endpoint removal and the
  reopen discontinuity on real ARM64 hardware (runbook above).
* `smoke-screenshot.py` polls `metadesk_screenshot_get` without honouring
  `retry_after_ms`; each poll logs a `desktop accessibility: not_required`
  INFO line on Windows, so a 2 s poll produces dozens of identical lines.
* `stage.py`'s libvterm gate reads the executables' symbol tables; a
  stripped release build would need another static-link proof.
* Pre-existing: `consent_fixture` is unused on Windows in
  `tests/test_host_binding.c` (warning).
