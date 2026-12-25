# File transfer in the Flatpak

The Flatpak ships only `metadesk-client` and `metadesk-manager`
(`build-product.sh` never stages a host). The host file service (pinned
export and drop roots, staging, quotas, no-replace publication) therefore
never runs in the sandbox, and a Flatpak has **no configured roots**.
Configuring roots for a sandboxed host is refused by design: root pinning
needs real, owner-private local paths, which a sandbox could reach only
through `--filesystem` grants that these manifests do not make. Share files
from a native host package instead.

The bundled viewer uses portals only, with no new `finish-args`. Portal bus
names are reachable from every sandbox by default. `tests/test_flatpak_files.py`
fails if a manifest gains `--filesystem`, a bus socket, the
`org.freedesktop.Flatpak` host-spawn name, `--device=all`, a portal
`--no-talk-name` or a staged host.

Drag-and-drop is never the only way to move a file. Every direction has a
picker path and a command-line path that work in the Flatpak, on Wayland and
under the X11 fallback.

| Viewer action | Sandbox path | Behavior |
| --- | --- | --- |
| **Send file…** (Files panel button, or Ctrl+Shift+O while the F1 controls are shown) | FileChooser `OpenFile` (single file, `multiple: false`) returns a document-portal path, `/run/user/UID/doc/ID/NAME`, readable by this app. | The chooser runs without blocking the viewer. The client opens the chosen path once, refuses anything but a regular file, takes the size from the open descriptor (`fstat`, at most 64 MiB) and reads that descriptor through the document store, so the bytes sent are the file that was measured. The upload name defaults to the real leaf `NAME`. Then choose the host write root and press **Send**. Cancelling the chooser, disconnecting or losing `files-write` while it is open sends nothing. |
| **Receive file…** / **Save screenshot…** (Ctrl+Shift+S receives) | FileChooser `SaveFile` returns a document-portal path, `/run/user/UID/doc/ID/NAME`. | **Receive file…** opens the chooser first, without blocking the viewer, and asks the host for the file only once a destination is chosen. Cancelling the chooser, disconnecting or losing the `files-read` grant while it is open sends nothing to the host. Bytes are staged in the sandbox-private spool and length- and SHA-256-verified before the publish. Spool to document store is cross-device (`EXDEV`), so the client copies into a sibling `.metadesk-XXXXXX` inside the document directory, `fsync`s it and publishes with `renameat2(RENAME_NOREPLACE)`. |
| Receive onto an existing file | The chooser asks whether to replace. | metadesk never replaces. If you choose Replace, the client sees that the destination exists before it asks the host for any byte. It explains that metadesk never overwrites files and suggests a free name such as `NAME (1).EXT`; the original is untouched. A name that appears during the transfer is still refused by the `RENAME_NOREPLACE` publish, with the same message. |
| **Send** by drag-and-drop (Wayland) | SDL 2.32.10 resolves `application/vnd.portal.filetransfer` offers through `org.freedesktop.portal.FileTransfer.RetrieveFiles` into readable document paths (SDL is built with D-Bus). | Works when the drag source offers the file-transfer portal type (current GTK file managers do). The dropped path is opened the same way as a **Send file…** choice. |
| Drag-and-drop from a source offering only `text/uri-list`, or under the X11 fallback | The host path is not visible in the sandbox. | The client cannot open it and shows "Cannot read this file or it exceeds 64 MiB". No permission is widened to make this work. Use **Send file…** instead. |
| `metadesk-client --send-file LOCAL --to ROOT_ID[/NAME]` / `--receive-file ROOT_ID/PATH --save-as LOCAL` | Paths are resolved inside the sandbox, which has no host filesystem: only app-visible locations such as `~/.var/app/org.metadesk.Client` work. | Same state machine, receipt verification and no-replace save as the viewer, without a window. An existing `--save-as` file is refused before connecting. The exit code reports the outcome (see `docs/access.md`). |
| **Local file** + **Send** / **Save to** + **Receive** (typed paths in the Files panel) | Typed paths are resolved inside the sandbox: only the sandbox's own files, such as `~/.var/app/org.metadesk.Client`, are reachable. A host path outside them cannot be opened. | Always available. Only a leading `~` is expanded and the result must be absolute; the same regular-file reader, 64 MiB limit and up-front no-replace check apply. When a chooser is unavailable, the typed fields lead the Files panel with a hint that names this sandbox limit. |
| No portal on the session bus | — | **Send file…** and **Receive file…** report that the chooser is unavailable and point at the typed **Local file** / **Save to** fields. There is no GTK or zenity fallback. |

Clipboard file copies (W3.5) follow plan §2.7 item 6: they are disabled where
the viewer spool cannot be exposed to other applications.

## Validation (2026-12-25)

- Document portal behavior was checked on the shared Ubuntu 24.04 ARM64 VM
  (xdg-desktop-portal 1.18.4). Documents were exported through
  `org.freedesktop.portal.Documents.AddNamedFull` for `org.metadesk.Client`
  with `read`/`write` permissions and the reuse-existing and
  as-needed-by-app flags, the same flags the FileChooser `SaveFile` backend
  uses. The client's exact primitives then ran against the app-scoped view
  `/run/user/UID/doc/by-app/org.metadesk.Client/ID/NAME`:
  - New name: sibling `mkstemp`, write and `fsync` succeed; the temporary
    file is invisible to the host directory and the doc listing; the
    `RENAME_NOREPLACE` publish succeeds atomically.
  - Existing name: the `RENAME_NOREPLACE` publish fails with `EEXIST`; the
    temporary file unlinks; the original is unchanged.
  - The documents were deleted afterwards.
- `flatpak document-export --noexist` from flatpak 1.14.6 crashes against
  that portal (GVariant signature mismatch), so the probe used the D-Bus API
  directly.
- The open picker (md-72z1.38) is exercised by `tests/test_file_picker_linux.c`
  against a fake FileChooser on a private test bus: `OpenFile` and
  `SaveFile` options, percent-encoded document-portal URIs, cancel, other
  responses, multiple or non-local URIs, and the portal leaving the bus
  mid-request. Reading the chosen path uses the same open, `fstat` and
  exact read as any regular file (`tests/test_file_actions.c`). A live
  document-store FUSE read through a real chooser is an interactive check
  in md-72z1.37, not run on the shared machines.
- **Blocked:** a full Flatpak build and run. `org.gnome.Platform//51` and
  `org.gnome.Sdk//51` are not installed on the shared VM (only
  `org.freedesktop.Platform//25.08`), and installing runtimes there is out of
  scope. Portal drag-and-drop from a real compositor remains to be qualified
  on a machine with the GNOME 51 runtime.
