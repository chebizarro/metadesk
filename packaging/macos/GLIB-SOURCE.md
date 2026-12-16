# Source of the LGPL GLib libraries in the metadesk DMG

Both apps carry `Contents/Frameworks/libglib-2.0.0.dylib` (GLib,
LGPL-2.1-or-later). Its message-catalogue functions come from proxy-libintl
(LGPL-2.0-or-later), linked statically into that same dylib. This archive holds
the complete source of both, unmodified, at the revisions in
`deps.lock.json`, and the script that built them:

- `glib-*.tar.xz`: the upstream GLib release archive
- `proxy-libintl-*.tar`: `git archive` of the pinned commit
- `build-deps.py`, `git_source.py`, `deps.lock.json`: the build recipe and pins

## Rebuild and replace

1. Unpack GLib, and unpack proxy-libintl as `subprojects/proxy-libintl-0.5`
   inside it. Change either as you like.
2. Build with the `meson setup` options in the GLib section of `build-deps.py`
   (PCRE2, also pinned in `deps.lock.json`, must be found by pkg-config), on
   Apple silicon with `MACOSX_DEPLOYMENT_TARGET=13.0`.
3. Copy the app somewhere writable and replace
   `Contents/Frameworks/libglib-2.0.0.dylib`. With `install_name_tool`, give the
   new dylib the same install names for itself and for PCRE2 as the old one has
   (`otool -L` shows them).
4. Sign the dylib and then the app again: `codesign --force --sign - FILE`.
