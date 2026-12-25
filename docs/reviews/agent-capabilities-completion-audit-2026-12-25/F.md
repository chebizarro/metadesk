# Audit group F — W5 shell (md-72z1.26 … md-72z1.31)

Auditor scope: branch `audit/agent-capabilities` @ 41df953, read-only. Plan: `docs/plans/agent-capabilities-screenshot-audio-files-shell-2026-12-24.md` §2.4 (shell tools), §2.8, §2.9, §5 Phase 5. Merges examined: 6d74e39 (W5.1), 0f0e17f (W5.3), 39de13e (W5.5), 0e64c44 (W5.2+W5.4), b4a3b86 (W5.6).

| Bead | Verdict | One-line reason |
|---|---|---|
| md-72z1.26 W5.1 PTY service, API, VT screen | **COMPLETE** | Real HostPty service (handles, cursors, 64 KiB input queue, 256 KiB ring, libvterm snapshot, inert OSC), wired into MCP and stream; TUI fixture test passes. Doc nits only. |
| md-72z1.27 W5.2 POSIX launcher + Linux scope | **GAPS** | Launcher is real and wired, but the real-launcher cleanup tests aren't hermetic and fail 6/6 on this macOS host. The plan's policy shell/cwd override is missing although docs claim it. No test for host-handle inheritance and no test that proves the scope works. |
| md-72z1.28 W5.3 ConPTY + Job | **GAPS** (small) | Backend is complete and correct. The non-elevated run is tracked in .37. `test_pty_conpty` has no host-loss scenario, so the "same cleanup proofs" are incomplete in code. |
| md-72z1.29 W5.4 macOS PTY backend | **GAPS** | Docs and Access warning state the detached-daemon limit. The cooperative-cleanup proof fails on this macOS host (same root cause as W5.2). The plan-required TCC attribution check was never done or documented, and no bead tracks it. |
| md-72z1.30 W5.5 Viewer terminal pane | **GAPS** (process) | Code and tests are complete and wired. The close reason carried "interactive UI qualification with a production launcher" into .31, but .31 closed without doing it or listing it, and no open bead tracks it. |
| md-72z1.31 W5.6 Shell audit, packaging, qualification | **GAPS** | Metadata-only audit and the shell warnings are real. The close-reason claim "libvterm in all packaging closures" is false: the Flatpak and AppImage clients omit it. THIRD_PARTY_NOTICES.md has no libvterm entry. macOS cleanup proofs don't pass here. Windows items are tracked in .37. |

## Test runs (macOS, `build-audit`, `--no-rebuild --num-processes 2`)

| Test | Result |
|---|---|
| host PTY service | OK (0.20 s) |
| host PTY metadata-only audit | OK (0.18 s) |
| host PTY POSIX eof / stop / close / revoke / backpressure | **FAIL** ×5, SIGABRT at `tests/test_host_pty.c:181` "PTY worker did not report progress" (~3.1 s each) |
| host PTY POSIX host-loss | **FAIL**, exit 1 after 8.06 s (the forked "host" aborts the same way, so the parent's `tree_accept` 8 s poll gets nothing) |

Reproduced several times, at load averages from 26 to 55, both inside and outside the tool sandbox. **Root cause (measured):**
- The POSIX launcher always runs the account's passwd login shell as a login shell (`-zsh`; `src/host/pty_launcher_posix.c:330,345,587-591`), so the developer's rc files run.
- `ps` during the test showed the supervisor and `-zsh` spawned correctly, with zsh still running startup subprocesses.
- A standalone PTY probe of this account's login zsh with the launcher's environment was silent for **3.62 s** before the first prompt (`zsh -l -i -c exit`: 3.3–3.7 s).
- The test's `WAIT` aborts after **3 s without any worker progress** (`tests/test_host_pty.c:175-184`), so it fires before the shell reads the scripted command (`tests/test_host_pty.c:1127-1134`).

This is a non-hermetic test design, not a launcher crash. The proofs depend on the invoking user's shell startup time. md-mnc2 (load-flaky tests) does not cover these tests.

Windows `test_pty_conpty` is built (`meson.build:1629-1633`) but deliberately not registered as a `test()`, because it needs a limited interactive desktop. Running it is tracked in md-72z1.37.

---

## md-72z1.26 — W5.1 PTY service, API and VT screen → COMPLETE

Goal: handles, cursors, ring, libvterm snapshot. AC: deterministic TUI fixture covering screen, cursor, alt buffer, UTF-8, resize and interrupt.

Evidence:
- `src/host/host_pty.c` (1481 lines) has no stubs:
  - one terminal per owner and two per host (`ACTIVE`/`same_owner`, :118-126, :772-818)
  - 64 KiB input queue (`HOST_PTY_INPUT_MAX = MD_FEATURE_BYTE_WINDOW = 65536`) and 256 KiB output ring with absolute cursors and one-retry replay (:1021-1048)
  - state machine starting→running→closing→closed/failed (:28, :317-389, :477-531)
  - 30 min absolute / 5 min idle / 10 s backpressure deadlines (:469-475)
  - forced cleanup after 2 s, with fail-closed disarm when cleanup is unconfirmed (:344-354, :511-526)
  - 60 s tombstones (≤32) and 30 s retained final output (:361-386, :542-548)
- libvterm profile is shared with the viewer (`src/core/pty_vt_profile.h`). Host replies are limited to DA/DSR/CPR (`terminal_reply`, :247-255). OSC 52, hyperlinks and titles have no effect (the test feeds them, :291-299).
- MCP tools follow plan §2.4: 7 `metadesk_shell_*` tools, exact keys, schemas, no program/argv/cwd/env arguments (:1144-1234). Interrupt resolves VINTR in input order (:238-245, :434-451).
- Wiring: `host_pty_attach` + `host_pty_register_tools` in MCP/stdio (`src/host/main.c:2720, 2791-2794`) and the stream host (`main.c:3868-3872`, offered only when a launcher is ready). Stream receive/pump/dequeue/revoke are hooked at `main.c:337-418, 618, 1522, 1634-1644`. Local status/stop goes through `host_services` (`main.c:2106-2130`).
- Tests (`tests/test_host_pty.c`, all passing): `test_mcp` (screen with UTF-8 `café`, cursor x/visibility, alt-screen enter/leave, resize 42×9, interrupt `\003` and VINTR-disabled, partial writes, read replay/offset_conflict, exit-before-EOF ordering, stale-generation notify, live-grant revoke fencing); `test_stream` (credit/flow, 10 s stall timeout, close racing terminal dequeue); `test_limits` (idle/absolute TTL); `test_cohost` (shared limit, payload fence on close); `test_local_stop`; `test_audit`.

Nits (not gaps):
- `docs/host-pty.md:4-6` is stale. It still says "W5.1 does not register a platform launcher; neither MCP tools/list nor stream negotiation advertises shell", which stopped being true after W5.2 and W5.3.
- `docs/host-pty.md:22-24` claims the launcher "selects the desktop user's login shell (or a local policy override)". No override exists (see W5.2 gap 2).

## md-72z1.27 — W5.2 POSIX launcher + Linux cleanup scope → GAPS

Goal: a single-thread launcher, with the shell in a systemd user transient scope (or delegated cgroup) and the process group as fallback. AC: descendant cleanup proven on close, revoke, host loss and backpressure.

What's real:
- `src/host/pty_launcher_posix.c`. The host `posix_spawn`s a single-threaded supervisor (`metadesk-host --internal-pty-supervisor`, `main.c:4790-4792`). It closes inherited fds (`POSIX_SPAWN_CLOEXEC_DEFAULT` on macOS, `addclosefrom_np` on Linux, :313-326) and passes a fixed small environment (:339-346).
- The supervisor forks the shell behind a gate. On Linux it attaches the PID to `metadesk-pty-*.scope` via `StartTransientUnit` before releasing it (:113-122, :196-203) and stops the unit waiting on `JobRemoved` (:78-111, :232-237). Otherwise it reports `GROUP_ONLY`, which surfaces as `cleanup: process_group` in feature status (`host_services.c:172-196`).
- Host loss means the control socket closes, which leads to SIGKILL of the session (:212-231). Process status and PTY EOF are reported separately.
- Root and setuid are refused (:163, :582). `HAVE_PTY_SYSTEMD` builds only when libsystemd is found (`meson.build:986-1000`).
- Bead NOTES items are addressed. After a whole-shell Stop, shell is removed from offered features (`main.c:2111-2114`, asserted at `test_host_pty.c:1170-1171`). Stop racing a queued EOF with dropped trailing DATA is exercised with the real launcher (`test_host_pty.c:1159-1168`).

Gaps:
1. **The real-launcher cleanup proofs aren't hermetic and fail on this macOS host (6/6).**
   - Required: descendant cleanup proven on close, revoke, host loss and backpressure.
   - Actual: `real_pty()` (`tests/test_host_pty.c:1091-1177`) launches the developer's interactive login shell and aborts after 3 s of silence (`:175-184`). This account's login zsh is silent for about 3.6 s.
   - No test-only or policy shell override exists (gap 2), so the proofs can't be made deterministic.
   - Fix (S–M): run the fixture with a controlled shell (e.g. `/bin/sh` through the policy override or a test hook), or don't count shell-rc startup against the progress watchdog.
2. **No local-policy override for the shell executable or working directory.**
   - Plan §2.8: "the policy file may override it and its working directory." `docs/host-pty.md:22-24` says the launcher uses "the desktop user's login shell (or a local policy override)".
   - `src/core/capability_policy.c:174-191` accepts only `enabled`, `stdio`, `audio_source`, `read_roots`, `write_roots` and `clipboard_drop`.
   - `HostPtyConfig.cwd/env` exist, but `main.c:2791` passes `NULL` and `main.c:3868` sets neither field. The POSIX `submit` discards `env` (`pty_launcher_posix.c:467`), and the shell is always `pw_shell` (:587-591). Fix: M.
3. **No proof of "no host-handle inheritance".**
   - Plan §5 Phase 5 requires proving descendant cleanup *and no host-handle inheritance*. No test inspects the shell's open descriptors (e.g. `/dev/fd`) or environment.
   - The CLOEXEC/closefrom code exists but is unverified. Fix: S.
4. **The Linux scope's added guarantee isn't proven.**
   - The test tree (`test_host_pty.c:1127-1130`) stays in the shell's process group, so the process-group fallback passes it equally well.
   - Nothing shows that a descendant which leaves the group or session (`setsid`) is killed by the scope. `MD_TEST_PTY_CLEANUP=scope` only asserts which path was selected (:1112-1118), and CI doesn't set it.
   - Fix: S (add a `setsid` descendant case gated on scope mode).

Minor deviation (not counted): the plan says "prestarted, dedicated single-thread launcher". The implementation spawns a fresh single-threaded supervisor per session with `posix_spawn`. That meets the fork-safety intent (no `fork()` in the multithreaded host) but isn't recorded as a deviation.

## md-72z1.28 — W5.3 ConPTY + Job → GAPS (small)

Goal: suspended start into a kill-on-close Job. AC: the same cleanup proofs on Windows ARM64.

What's real (`src/host/pty_conpty.cpp`):
- `CreateProcessW(... bInheritHandles=FALSE, CREATE_SUSPENDED ...)`, then `AssignProcessToJobObject`, then `ResumeThread`. The Job has `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` and no breakaway flags (:274-322).
- Explicit null std handles (:296-299). Filtered environment with no host credentials (:154-181). Shell from `ComSpec`/`cmd.exe` (:142-152).
- Emptiness is proven by Job accounting (:324-341). `ClosePseudoConsole` and resize run on a separate owner thread while output keeps draining (:199-238).
- Elevated tokens and session 0 are refused (:549-561), and the API is probed at registration (:566-585). Wired via `host_pty_attach` under `_WIN32` (`host_pty.c:766-768`).

Tests: `tests/test_pty_conpty.cpp` covers echo, exit code 23, resize to 101×37, and cleanup of a `DETACHED_PROCESS` grandchild on terminate, plus a `--expect-disabled` mode.

Deferred-tracked: an unmodified non-elevated interactive run, elevated interactive denial, and the shell-enabled product build (md-72z1.37).

Gap:
1. **No host-loss proof on Windows.** "Same cleanup proofs" includes host loss, which on Windows is the kill-on-close Job firing when the host dies. `test_pty_conpty.cpp` covers only orderly terminate/release. (Revoke and backpressure reduce to the shared `terminate_tree` path in HostPty, which is acceptable.) Fix: S (spawn a child host process, kill it, assert the grandchild exits). Writing the test isn't environment-blocked; only running it is.

## md-72z1.29 — W5.4 macOS PTY backend → GAPS

Goal: POSIX launcher with process-group cleanup and a documented limit for deliberately detached descendants. AC: cooperative descendant cleanup proven; detached-daemon limit stated in docs and the Access warning.

What's real:
- macOS session sweep: `proc_listpids` + `getsid` signals jobs in other process groups of the terminal session, then `kill(-pid)` (`pty_launcher_posix.c:125-142`). Exit is watched with kqueue `EVFILT_PROC` (:144-157).
- The docs state the limit (`docs/posix-shell-cleanup.md:13-16`).
- Both Managers' shell checkbox tooltips state it (`src/manager/access-page.c:223-224`, `src/macos_manager/access_page.m:54`), with "This grant runs arbitrary commands as you" in the summaries (`access-page.c:426, 440-441`; `access_page.m:650-651, 698`).

Gaps:
1. **The cooperative-cleanup proof doesn't pass on this macOS host.** Same root cause as W5.2 gap 1. All `host PTY POSIX *` tests fail here.
2. **TCC attribution was not verified or documented.**
   - Plan §2.8 (macOS row): "verify attribution during W5.4 and document the result". §6 lists it as an item to verify.
   - `docs/posix-shell-cleanup.md:15-16` says only "TCC attribution of subprocess access is not part of this cleanup guarantee", which is not a result.
   - md-72z1.37's generic "macOS TCC prompts" line doesn't cover PTY-child attribution. Untracked. Fix: S (manual check with the signed app, then a doc line).

## md-72z1.30 — W5.5 Viewer terminal pane → GAPS (process only)

Goal: focused terminal input path with F1/Escape preserved. AC: held-key release and focus tests in `viewer_input.c`.

What's real:
- `src/client/terminal_view.{h,cpp}` renders the libvterm screen and owns focus and resize.
- `src/client/terminal_protocol.c`: START/COMMAND/DATA/CREDIT. Viewer-side VT replies are discarded (:65-69). Escape/F1 release focus (:168-172). Clicks resolve focus only when the pane is hovered (:217-222). Bounded input backlog.
- `src/client/main.c:2181-2237`: focused keys bypass `viewer_input.c`, F1/Escape stay local and release held remote input, and a pane click releases held keys and buttons.
- `ui.cpp`: **Open terminal…** with a confirmation modal ("grants command execution as the host desktop user"), plus **Stop terminal**.
- Built into `metadesk-client` whenever vterm is found (`meson.build:1211-1225`).
- Tests: `test_terminal_viewer` (`tests/test_host_pty.c:604-702`, run by "host PTY service", OK) uses the real `viewer_input.c`. It covers held-key release on focus (`md_viewer_input_release`, key-up emitted once), click-covered-by-another-window refusal, Escape/F1 unfocus, Ctrl-C/Alt-x/UTF-8 encoding, resize round trip, alt screen, credit consumption, stop and EOF.

Gap:
1. **The carried qualification was dropped.** The close reason says "interactive UI qualification with a production launcher carried into md-72z1.31". md-72z1.31's close reason doesn't mention it, it wasn't done there, and md-72z1.37 doesn't list it. Untracked. Fix: S (manual run, or add it to .37).

## md-72z1.31 — W5.6 Shell audit, packaging, cleanup qualification → GAPS

Goal: audit events without content, plus the Access-page warning. AC: elevated and wrong-session starts denied; cleanup proofs pass on each platform.

What's real:
- **Audit.** Stderr lines for open/refusal/stop/exit/close with owner_class, transport, generation, reason, duration, byte counts, exit and cleanup outcome. Peer identities and connection IDs were removed in this merge (`host_pty.c:197-220`). A bounded queue keeps a blocked sink off the cleanup path, and "host PTY metadata-only audit" asserts that no input, output, OSC text or pubkey appears (`test_host_pty.c:429-477`, OK).
- **Access warnings** in both Managers (see W5.4) and in `docs/access.md:88-92`.
- **Packaging:** Debian build deps plus a `libvterm0` runtime check (`build-deb.sh:82-84`), RPM `BuildRequires pkgconfig(vterm)`, AUR `libvterm>=0.3.3`, macOS pin and build (`deps.lock.json:43-48`, `build-deps.py:162-166`, licence auto-staged at :101-107), and Windows `runtime-licenses.json` plus `-Dshell=enabled`.
- **CI:** Linux `-Dshell=enabled` with libsystemd/libvterm. Native packaging builds set `shell=enabled`; OCI sets `shell=disabled`, matching §2.9.
- **Elevated denial in code:** POSIX root/setuid (`pty_launcher_posix.c:163, 582`); Windows elevated token or session 0 (`pty_conpty.cpp:549-561`).

Deferred-tracked (md-72z1.37): Windows non-elevated interactive ConPTY/Job cleanup, elevated interactive denial, the shell-enabled Windows product build, and release artifact builds.

Gaps:
1. **The close-reason claim "libvterm in all packaging closures" is false for the client-bearing Flatpak and AppImage.**
   - Plan §2.9: Flatpak Client must "stage … terminal dependencies for the bundled client". AppImage must add viewer dependencies to its measured closure.
   - `packaging/flatpak/modules.json` has no libvterm module. `packaging/flatpak/build-product.sh:16-19` doesn't pass `-Dshell`, so it falls back to `auto`. The AppImage reuses that script (`packaging/appimage/README.md:31`).
   - Result: those clients silently build without the terminal pane (`meson.build:1214`). Untracked. Fix: M.
2. **THIRD_PARTY_NOTICES.md has no libvterm row** (0 matches) even though the DMG and MSI bundle it. Plan §2.9 says to regenerate notices. Fix: S.
3. **"Cleanup proofs pass on each platform" isn't met on macOS.** All six POSIX cleanup tests fail on this host (W5.2 gap 1). Linux is covered only by the CI configuration, which I can't check here.
4. **Elevated and wrong-session denial has no automated POSIX test.** That's acceptable: the code check is trivial, the test suite skips as root (`test_host_pty.c:1222`), and POSIX has no defined "wrong session". Windows denial is tracked in .37. Noted, not counted.
5. The W5.5 carry-over was not discharged (see W5.5).

Out of my scope but seen: THIRD_PARTY_NOTICES.md also has no libpng row (W2.3's area).
