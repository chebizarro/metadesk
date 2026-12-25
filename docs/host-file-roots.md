# Host file roots

File transfers are off unless locally configured. Configure separate `read_roots`
(export) and `write_roots` (drop) arrays in the capability policy. Each entry is
`{"id":"short-id","path":"/absolute/local/directory"}`. Enable `files-read` or
`files-write` separately. `clipboard_drop`, if present, names a configured write
root; otherwise clipboard drops select the first configured write root. This
service does not itself expose MCP, viewer, picker, or clipboard tools.

- Use physical paths without symlink components (for example `/private/var/...`
  rather than `/var/...` on macOS). Keep roots distinct from each other and from
  host policy, configuration and credential storage. Use dedicated directories;
  do not export them through aliases or bind mounts. A replaced or unavailable
  pinned root is not rearmed until restart.
- Export immutable files: finish them elsewhere and rename them into an export
  root. Reads check opened-file metadata around I/O; this is not a snapshot
  against concurrent same-user writers. Only regular, singly linked files are
  accepted. Export directories must be controlled by the host user or root,
  with no group/other write access or extended macOS ACLs on POSIX. Roots and paths are
  not enumerated over the wire.
- Drop roots and their traversed directories must be owned by the host user with
  no group/other permissions on POSIX, and no extended ACL on macOS. Same-user processes
  with full access to the directory are outside the file boundary. Destination
  directories must already exist. Uploads never replace a name, even when it
  appears after staging. Once published, a final is never removed by cancellation.
- The POSIX backend accepts local APFS/HFS or Linux ext-family, XFS, Btrfs and tmpfs
  roots. Linux requires `openat2` with no-cross-mount traversal. Write roots must
  pass the native exclusive-rename check (`renameat2`/`renameatx_np`); there is no
  replacing fallback. Crash recovery runs during startup under the host instance
  lock, a per-user runtime-directory lock shared across desktop sessions, and
  an exclusive write-root lock. Other desktop profiles sharing that runtime
  directory cannot arm uploads while the writer is active. Recovery only unlinks matching owner-private
  regular staging entries in the configured private drop tree, not directories,
  symlinks, hard links, export files or arbitrary user filenames.
- On Windows, use local fixed NTFS paths such as `C:/Users/me/Drop`; junctions,
  other reparse points, network drives and SUBST directories are not supported.
  The backend keeps every traversed directory open without delete sharing.
  Export directories must be owned by the host user, SYSTEM or Administrators
  and grant mutation only to those principals. Drop directories must be owned
  by and grant access only to the host user. Staging uses a protected user-only
  DACL, retained on publication. Windows qualifies native no-replace rename
  during startup, recovers under both the instance lock and a per-user recovery
  lock, and flushes staged bytes before rename. It does not claim a separate
  directory-metadata flush.
- MCP files are limited to 16 MiB, viewer files to 64 MiB, and a chunk to 256 KiB.
  There are at most four live handles per authority, eight per host, 256 MiB of
  staged reservations and 512 MiB of published bytes per running host per UTC
  day. The daily counter resets on restart or UTC-day rollover. These are
  **application quotas**, not filesystem quotas. Use OS quotas if the storage
  itself needs a hard limit.
- A handle expires after 60 seconds without progress or 30 minutes total, and
  cannot be resumed by a different owner. Only the most recent chunk is
  replayable on that live handle. SHA-256 receipts cover accepted file bytes, not
  the identity or honesty of the sender.
- Cancellation wins until the worker's final lease-checked publication claim.
  After that claim, collect the actual native outcome: only a successful
  no-replace rename commits bytes. A
  directory-sync failure after publication is `io_error` with `published: true`;
  do not retry the commit as a new upload. A stuck native call never blocks a
  transport lock; an API call that observes an expired I/O deadline disables
  admission, as does a shutdown drain timeout. Neither starts a replacement
  worker. A worker still unwinding owns its pinned roots and locks until exit.

## Retrieving test artifacts from launched apps

This answers the research spike `md-186e`: should an authorised agent be able
to fetch files written by an app under test (logs, JUnit XML, screenshots,
crash dumps), and how does that relate to app launch (`md-uf86`,
[launch design](designs/agent-app-launch-2026-12-22.md))?

**Recommendation.** Use the `files-read` feature over an export root. There is
no separate artifact channel, and launching never implies file access. The app
under test writes its outputs into a dedicated export root, and the agent reads
them by exact path with the `metadesk_files_*` read tools
([AGENT_API.md](AGENT_API.md#host-files)). Keep VM tooling (shared folders,
SSH, copying from a snapshot) for anything those limits don't fit: files over
16 MiB, whole-directory sync, deleting outputs, or a host without Metadesk.

### Grants: `files-read` is separate from `launch` and `shell`

- An agent that starts the app and collects its results needs both rights:
  `launch` (once md-uf86 ships) or `shell` to start it, and `files-read` to read
  the outputs. Neither implies the other. Each is revoked on its own, and
  `metadesk-host access stop files-read OPERATION_ID` ends one read.
- The local capability policy must list `files-read` in `enabled` (and in
  `stdio` for a stdio agent) and configure the export root in `read_roots`.
- Grant `files-read` to a remote principal from a Manager's Access page. The
  `metadesk-host access` CLI edits base capabilities only. A host without a
  Manager, such as a Windows test VM, can serve `files-read` to a stdio MCP
  agent on the VM itself through the policy's `stdio` list.
- Don't grant `shell` just to collect files. A shell can read anything the
  desktop user can, unbounded and unaudited per file. `files-read` is limited
  to the export roots and appears in the Managers' activity view and
  `access features`.

### The launch catalogue names the output location; the agent doesn't

The catalogue ([design §4.4](designs/agent-app-launch-2026-12-22.md#44-catalogue-format))
is owner-written. Put the output location there, not in an agent argument:

- Fix the results directory in the entry's literal `args`, `env` or `cwd`. Let
  the agent choose at most a run ID through a `text` slot, for example
  `{"type": "text", "max_len": 64, "pattern": "^[A-Za-z0-9-]+$"}`. The app or a
  fixed wrapper then writes `RUN_ID/junit.xml` under that directory.
- Don't expose an export root as a `file` slot's `roots`. File slots pass
  *inputs* to the app; they don't grant reads.
- Export roots aren't enumerated over the wire, so the agent must know each
  exact relative path (up to 16 components). A deterministic naming scheme
  keyed by the run ID is what makes retrieval possible.
- Finish each file outside the export root, then rename it in on the same
  filesystem: for example, write to `C:/Users/tester/md-stage/RUN_ID/` and
  rename into `C:/Users/tester/md-results/RUN_ID/`. Reads refuse files that
  change while open, and only singly linked regular files are exported.
- Start reading after the run's completion signal: `launch_exit` with its
  `exit_code` once launch ships, the shell's exit status, or a state visible in
  the accessibility tree. Don't poll the root for a file to appear. A missing
  file fails the open.

### Retrieval sequence

1. `metadesk_files_list_roots {"direction": "read"}` returns the root IDs this
   principal can read.
2. `metadesk_files_open_read {"root": "results", "path": "RUN_ID/junit.xml"}`
   returns `pending` with a handle. Collect the result with
   `metadesk_files_read_status {"handle": ...}`. It reports `open` with `size`,
   or the open failure.
3. Repeat `metadesk_files_read {"handle", "offset", "max_bytes"}` (at most
   262144 bytes per chunk), advancing `offset` to `next_offset` until
   `eof: true`. Repeat the same request to collect a pending chunk or replay
   the most recent one.
4. `metadesk_files_finish_read {"handle"}` closes the handle. Use
   `metadesk_files_cancel_read` to abandon it.

### Threat model and limits

- **Disclosure.** The agent can read only regular files under an owner-chosen
  root, by exact path, without symlink, hard-link, mount or reparse-point
  escapes. The app under test, like any same-user process, is inside the
  trust boundary: it can copy anything the user can read into the root.
  Use a dedicated, initially empty root on a disposable test VM, and revert the
  snapshot between runs. Metadesk has no delete tool and doesn't clean roots.
- **Clipboard bypass.** `files-read` with clipboard receive and `input` lets
  an agent copy any file the user can read from a native file manager (see
  [access](access.md)). Withhold `clipboard` if you rely on root scoping.
- **Size and transport.** MCP reads are chunked tool calls, each a signed
  NIP-98 POST or a stdio request: 16 MiB per file, 256 KiB per chunk, four
  handles per authority and eight per host, with the idle and lifetime
  timeouts above. Compress or split larger outputs in the app, or use VM
  tooling. There is no out-of-band download endpoint.
- **Bounded logs.** The launch design's optional per-entry stdout and stderr
  tail capture (phase 3) is meant for short diagnostics. Write full logs to
  files and collect them as above.
