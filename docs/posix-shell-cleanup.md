# POSIX terminal cleanup

The locally opted-in shell runs as the desktop user. It can run arbitrary
commands with that user's privileges; the cleanup mechanisms are not a sandbox
and do not enforce the file-transfer grants. The launcher uses the account's
passwd login shell and a small environment rather than copying host credentials.

- **Linux:** The supervisor attaches the shell to its own systemd user scope
  before releasing it to execute, and waits for systemd's stop job during
  teardown. If it cannot use a user scope, it cleans up the original process
  group instead and reports `cleanup: process_group` in local feature status.
  Jobs in other process groups or sessions can outlive that fallback.
- **macOS:** Cleanup targets the terminal's process group and also signals jobs
  it finds still in the terminal session. A deliberately detached descendant
  (for example via `setsid` or `launchctl`) can outlive the terminal. TCC
  attribution of subprocess access is not part of this cleanup guarantee.

The supervisor inherits a private connection to the host. If the host exits
without orderly shutdown, closing that connection triggers forced cleanup.

Run the cleanup scenarios with
`MD_TEST_PTY_CLEANUP=group meson test -C BUILD 'host PTY POSIX*'` on macOS
or on Linux with the user bus unavailable. On a Linux desktop with a working
systemd user bus, set `MD_TEST_PTY_CLEANUP=scope` instead. The expectation
checks the selected path rather than allowing a silent fallback.
