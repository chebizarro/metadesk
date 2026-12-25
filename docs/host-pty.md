# Host terminal service

The optional Meson `shell` feature (`auto`) builds the host PTY service when
libvterm >= 0.3.3 is available. A build with the service is not a ready shell
backend. W5.1 does not register a platform launcher; neither MCP tools/list nor
stream negotiation advertises shell. The fake launcher is linked only into the
PTY test executable.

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

A platform launcher must be registered before transport admission. It selects
the desktop user's login shell (or a local policy override), initial directory
and sanitized environment. Nothing in an open request selects a program, argv,
user, directory or environment. The launcher must remove inherited host handles
and credentials and must not elevate. Only an explicit local `shell` opt-in and a shell grant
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
