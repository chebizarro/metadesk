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
