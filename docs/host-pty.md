# Host terminal service

The optional Meson `shell` feature (`auto`) builds the host PTY service when
libvterm >= 0.3.3 is available. When the local policy enables `shell`, the host
registers its platform launcher at startup: the POSIX launcher
(`src/host/pty_launcher_posix.c`) on Linux and macOS, or ConPTY
(`src/host/pty_conpty.cpp`) on Windows. Only then does MCP tools/list include
the seven `metadesk_shell_*` tools and stream negotiation offer `shell`. If
registration fails (an invalid policy override, a root/setuid host, or an
elevated or session-0 Windows token), shell status is `failed` and neither
transport advertises it. The fake launcher is linked only into the PTY test
executable.

Each host owns its single PTY service in `HostServices`. Under `--with-stream`,
MCP and the viewer borrow that same service and share the two-terminal host
limit. Shutdown fences transports, invalidates leases, then cancels PTYs before
transport quiescence. Disconnecting only the viewer does not cancel MCP PTYs.

The local access status lists shell sessions as bidirectional operations, with
transport, owner class and owner identity (the viewer or NIP-98 pubkey, or the
stdio connection instance) but no terminal contents. Use
`metadesk-host access stop shell OPERATION_ID` to cancel one session by its
status ID (not its MCP handle or wire ID). `metadesk-host access stop shell`
cancels all terminals and disarms shell until restart. An operation remains
listed through cleanup and, for a viewer, until its terminal frame is committed
by the writer or the connection is discarded.

A platform launcher must be registered before transport admission. By default
it runs the desktop user's login shell (the passwd shell on POSIX; `ComSpec`,
else `cmd.exe`, on Windows) in the home directory (`USERPROFILE` on Windows).
The local capability policy can override either with `shell_executable` and
`shell_cwd` (see [access.md](access.md)). On POSIX the override also runs as a
login shell (`argv[0]` is `-` plus its base name) with no arguments. The
launcher checks overrides when it registers: the executable must be an existing
regular executable file and the directory an existing searchable directory,
both absolute. It never searches `PATH` and never falls back to the default; an
invalid override leaves shell `failed` and logs which key was rejected, without
the path.

The child environment is built explicitly, never copied from the host. On
POSIX it is `HOME`, `USER`, `LOGNAME`, `SHELL`, `TERM=xterm-256color`, a fixed
`PATH`, and on Linux `XDG_RUNTIME_DIR`, plus the host's `LANG`/`LC_*` values
(`LANG=en_US.UTF-8` if the host sets no character set). macOS CoreFoundation
adds `__CF_USER_TEXT_ENCODING` to every process that links it. Windows passes a
fixed list of system and profile variables (`SystemRoot`, `PATH`, `TEMP`,
`USERPROFILE`, `APPDATA` and similar). Host-supplied `HostPtyConfig.env` entries
replace a default of the same name. The POSIX child holds only descriptors 0-2,
all on the PTY slave, which is its controlling terminal; the Windows child
inherits no handles. Nothing in an open request selects a program, argv, user,
directory or environment. The launcher must not elevate. Only an explicit local `shell` opt-in and a shell grant
can open a terminal; MCP also requires `agent`. Stdio uses its local policy
projection rather than a remote grant. These controls
authorize running commands as the desktop user, not a sandbox. Process groups,
cgroups/scopes and Jobs are for cleanup, not containment of untrusted code.

The backend submits spawn, resize and cleanup without waiting on the service
worker. It reports process exit independently of terminal EOF. In particular,
`CLEANED` describes the process scope, not EOF on the read endpoint: keep
endpoints usable until `release`. A failed spawn must already have cleaned up
any resources it acquired. Graceful termination and the forced cleanup request
(two seconds later) must work even if spawn has not yet reported readiness.
Generation tags are never reused; late backend events cannot change a newer
terminal. A backend that cannot confirm cleanup disarms shell for the rest of
the host instance and logs that outcome for local intervention.

The VT profile supports UTF-8 and the DEC alternate screen. A snapshot returns
only the visible screen (zero-based cursor, trailing blank cells trimmed), not
scrollback. Titles, OSC clipboard, hyperlinks and terminal strings have no host
side effects. Only device attributes and status/cursor reports can write VT
replies, through the bounded PTY input queue. A viewer replays VT for rendering
only: it must not send a second set of emulator replies. Interrupt inserts the
terminal's configured interrupt byte into the input queue.

Input receipts confirm enqueue, not execution. Output cursors acknowledge the
previous chunk on the next read, or via consumed stream credit. A full output
ring stops reading and closes after ten seconds without consumption. An owner
close, revocation or local stop discards payloads rather than draining them.
Normal exit retains final output and the screen for up to 30 seconds (two
retained screens host-wide); only bounded metadata survives in the 60-second
tombstones. Unsent reliable stream output keeps its capacity reservation until
queued, cancelled or expired. The host's local stderr log records shell
open/refusal, stop, exit and close (cleanup outcome), with operation
generation, owner class, transport, elapsed milliseconds and byte counts.
It excludes peer identities, terminal input/output, commands and environment
values. A bounded audit
queue keeps a blocked stderr sink off the process cleanup path and reports any
dropped metadata records once the sink recovers. There are no transcripts.

### Service availability on a bound stream

`MD_PKT_FEATURE_AVAILABILITY` (0x25) is a host-to-viewer snapshot after
the binding ACK. It is independent of `session_grants`: a local Stop
does not revoke the viewer's grant, and a recovery cannot add a grant.
Version 1 is seven bytes: version byte 1, then one status byte per
`MdWireFeature` in ID order. Ungranted entries are zero. A viewer that
doesn't recognize this packet ignores it as an unknown framed packet.

- **0 / available:** default, including before the first snapshot.
- **1 / degraded:** some functionality remains; don't hide the feature.
- **2 / unavailable:** hide the feature's start controls while unavailable.
- **3 / disarmed:** the owner stopped the feature; hide the start controls.

A service can publish partial loss with
`host_services_status_set(services, feature, HOST_FEATURE_DEGRADED)`,
total loss with `HOST_FEATURE_FAILED`, and recovery with
`host_services_status_arm(services, feature)`. For example, losing one
file root while others remain is degraded; report the individual root
error in the operation's response, not in this snapshot. Owner Stop is
sticky for the current host run and cannot be cleared by a readiness update.
Snapshots contain no root names, terminal data, or operation IDs.

A bound shell START that races owner Stop gets an operation STATE with
`state: "failed", code: "disarmed"`. A stopped, previously admitted
terminal gets `code: "cancelled"`. Neither closes the session.
