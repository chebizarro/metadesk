# POSIX terminal cleanup

The locally opted-in shell runs as the desktop user. It can run arbitrary
commands with that user's privileges; the cleanup mechanisms are not a sandbox
and do not enforce the file-transfer grants. The launcher uses the account's
passwd login shell, or the policy's `shell_executable`, and the explicit
environment described in [host-pty.md](host-pty.md) rather than copying host
credentials. The host spawns a single-threaded supervisor (`metadesk-host
--internal-pty-supervisor`) for each terminal with `posix_spawn`, closing every
other descriptor; the supervisor forks the shell. No `fork()` runs in the
multithreaded host.

- **Linux:** The supervisor attaches the shell to its own systemd user scope
  before releasing it to execute, and waits for systemd's stop job during
  teardown. If it cannot use a user scope, it cleans up the original process
  group instead and reports `cleanup: process_group` in local feature status.
  Jobs in other process groups or sessions can outlive that fallback. The scope
  also removes descendants that called `setsid`.
- **macOS:** Cleanup targets the terminal's process group and also signals jobs
  it finds still in the terminal session. A deliberately detached descendant
  (for example via `setsid` or `launchctl`) can outlive the terminal. Local
  feature status always reports `cleanup: process_group` on macOS.

The supervisor inherits a private connection to the host. If the host exits
without orderly shutdown, closing that connection triggers forced cleanup.

## macOS privacy (TCC) attribution

TCC charges a protected access to the *responsible process*, not to the
process that makes the call. The launcher does not disclaim responsibility:
the host starts the supervisor with plain `posix_spawn`, and the supervisor
forks and execs the shell. The shell and all of its descendants therefore
share the host's responsible process. That is the app or launchd job that
started `metadesk-host`, or the terminal app if you started the host from a
terminal. The expected consequences are:

- **Screen Recording and Accessibility.** Shell commands use whatever the
  host's responsible identity holds. If the host can capture the screen or
  post input, so can `screencapture` or `osascript` run in the terminal, with
  no further prompt. If it holds neither, macOS's one-time alert names the
  host's app (or terminal), not the shell.
- **Files and folders, other apps' data, removable and network volumes,
  Automation.** The first access by a shell command prompts *on the host's
  local desktop* in the responsible app's name (for example "Metadesk would
  like to access files in your Documents folder"). The command blocks until
  someone answers, and a denial surfaces as `Operation not permitted`. Full
  Disk Access applies only if it was granted to that app.
- **Camera and microphone.** `Metadesk.app` declares no camera or microphone
  usage description. macOS terminates a process that requests those services
  for a responsible app without one, so expect such shell commands to be
  killed rather than to prompt.

A remote agent cannot see or answer these prompts. The plan's rule that a
remote call never raises an OS consent prompt covers metadesk's own capability
operations, not arbitrary commands in a granted shell. Answer unexpected
prompts with **Don't Allow**. This section states the expected attribution
from the spawn chain above. The check against the signed app is tracked in
md-72z1.37.

## Tests

Run the cleanup scenarios with
`MD_TEST_PTY_CLEANUP=group meson test -C BUILD 'host PTY POSIX*'` on macOS
or on Linux with the user bus unavailable. On a Linux desktop with a working
systemd user bus, set `MD_TEST_PTY_CLEANUP=scope` instead. The expectation
checks the selected path rather than allowing a silent fallback.

The scenarios are hermetic. The policy shell is the test executable itself: it
records the descriptors, controlling terminal and environment names it
received, then runs `/bin/sh -i`, which reads no rc files. Every scenario
checks that record (only fds 0-2 on the PTY, exactly the explicit environment
plus the test's launch entries, no planted host variable or descriptor). The
progress watchdog starts once the shell prompt appears. `escape` closes a
terminal whose descendant called `setsid`: under a user scope the descendant
must be gone; under process-group cleanup status must report
`cleanup: process_group` and the descendant must still answer. On Linux
builds with libsystemd, `escape-fallback` points the supervisor at an unusable
user bus to exercise the fallback.
