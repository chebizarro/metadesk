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

| Viewer action | Sandbox path | Behavior |
| --- | --- | --- |
| **Receive file…** / **Save screenshot…** | FileChooser `SaveFile` returns a document-portal path, `/run/user/UID/doc/ID/NAME`. | **Receive file…** opens the chooser first, without blocking the viewer, and asks the host for the file only once a destination is chosen. Cancelling the chooser, disconnecting or losing the `files-read` grant while it is open sends nothing to the host. Bytes are staged in the sandbox-private spool and length- and SHA-256-verified before the publish. Spool to document store is cross-device (`EXDEV`), so the client copies into a sibling `.metadesk-XXXXXX` inside the document directory, `fsync`s it and publishes with `renameat2(RENAME_NOREPLACE)`. |
| Receive onto an existing file | The chooser asks whether to replace. | metadesk never replaces: after the verified transfer the publish fails with `EEXIST`, the client reports that the file exists and the original is untouched. Choose a new name. |
| **Send** by drag-and-drop (Wayland) | SDL 2.32.10 resolves `application/vnd.portal.filetransfer` offers through `org.freedesktop.portal.FileTransfer.RetrieveFiles` into readable document paths (SDL is built with D-Bus). | Works when the drag source offers the file-transfer portal type (current GTK file managers do). |
| Drag-and-drop from a source offering only `text/uri-list`, or under the X11 fallback | The host path is not visible in the sandbox. | The client cannot open it and shows "Cannot read this file or it exceeds 64 MiB". No permission is widened to make this work. |
| **Send** through a file chooser | Not implemented: the client has no open-file picker yet. | Use drag-and-drop from a portal-aware file manager. |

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
- **Blocked:** a full Flatpak build and run. `org.gnome.Platform//51` and
  `org.gnome.Sdk//51` are not installed on the shared VM (only
  `org.freedesktop.Platform//25.08`), and installing runtimes there is out of
  scope. Portal drag-and-drop from a real compositor remains to be qualified
  on a machine with the GNOME 51 runtime.
