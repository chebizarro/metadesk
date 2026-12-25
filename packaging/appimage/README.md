# Portable client AppImage (md-pqc7)

Client only, Linux native architecture. No host/service, compiler, input access,
OpenH264, x264 or x265 in the image. Build on the oldest supported glibc baseline
(Ubuntu 24.04 / glibc 2.39 for the measured ARM64 candidate). glibc and the ELF
loader remain system-owned. Desktop/driver dlopen behavior is not established by
an offline help/decode smoke; see `VALIDATION.md` for the exact matrix.

## Producer

Use a private directory, a clean metadesk export, and complete nostrc source at
`e61df5198abef58f079a22ff1e1b5b9971879eee` (including its pinned submodules if
using `packaging/linux/build-nostrc.sh`). The embedded FIPS node comes from a
second nostrc source at its own revision (`NOSTRC_FIPS_REVISION` in
`.github/workflows/release.yml`), with that revision written to its
`.nostrc-commit`; see [the native packages](../linux/README.md). Never consume a shared build tree.
Ubuntu native build dependencies are listed in `packaging/linux/debian/build-packages.txt`
(the release runner installs that list); add VAAPI/DRM, NV codec and AMF
**headers**, not vendor GPU runtimes. `build-product.sh` requires libvterm
(`-Dshell=enabled`) for the viewer terminal pane, and `assemble.py` refuses a
closure without `libopus` or `libvterm`. The canonical
`container` FFmpeg profile is also the Linux portable-image profile; x86_64
additionally needs oneVPL, ARM64 must not acquire QSV.

```sh
# All variables below are absolute, private paths. FFmpeg output must be absent.
PKG_CONFIG_PATH="$HEADERS/lib/pkgconfig" MD_FFMPEG_CFLAGS="-I$HEADERS/include" \
  sh "$SRC/packaging/ffmpeg/build-minimal-lgpl.sh" container "$FFMPEG_SOURCE" "$FFMPEG_OUT"
sh "$SRC/packaging/linux/build-nostrc.sh" "$NOSTRC" "$NOSTRC_BUILD" "$NOSTRC_PREFIX"
sh "$SRC/packaging/linux/build-fipsnode.sh" "$NOSTRC_FIPS" "$NODE_BUILD" "$NODE_PREFIX"
export MD_FIPSNODE_PREFIX="$NODE_PREFIX"   # build-product.sh refuses to run without it
export PKG_CONFIG_PATH="$FFMPEG_OUT/install/lib/pkgconfig"
export LD_LIBRARY_PATH="$FFMPEG_OUT/install/lib:$NOSTRC_PREFIX/lib"
sh "$SRC/packaging/flatpak/build-product.sh" "$SRC" "$NOSTRC_PREFIX" "$BUILD" "$PREFIX" client
python3 "$SRC/packaging/appimage/assemble.py" "$PREFIX" "$FFMPEG_OUT/install" "$APPDIR" --arch aarch64
sh "$SRC/packaging/appimage/make-image.sh" "$APPDIR" "$IMAGE" "$APPIMAGETOOL" "$TYPE2_RUNTIME"
sh "$SRC/packaging/appimage/dry-sign.sh" "$IMAGE" "$NEW_PRIVATE_SIGNING_DIR"
```

Download tools to a private directory and verify `tools.lock.json` **before
execution**. This lock uses versioned ARM64 and x86_64 inputs with separate
tool/runtime hashes, not overwritten `continuous` assets. `make-image.sh`
uses an explicit type-2 runtime and does not fetch anything itself.
`appimagetool` supports extract-and-run for FUSE-less builders. The resulting
image supports `--appimage-extract` and `APPIMAGE_EXTRACT_AND_RUN=1`; native
FUSE mounting must be checked separately on target desktops.

`assemble.py` verifies the exact codec inventory before walking the dependency
closure, rejects forbidden codecs and system FFmpeg substitution, removes
producer RPATHs, and records original and packaged DSO hashes in `bundle.json`,
along with the embedded node's nostrc revision (`fips`).
Its launcher scopes private libraries to this application. It also
points the bundled OpenSSL at the running system's CA certificate bundle, unless `SSL_CERT_FILE` or `SSL_CERT_DIR` is already set. SDL2 from the measured
Ubuntu build is real SDL2 (not the SDL3 compatibility wrapper).

## Embedded FIPS node

The client runs FIPS sessions in its own process with `--fips-mode embedded`
(see the [README](../../README.md)): no `fipsd`, TUN device or root. The node
is static code in `libmetadesk`; its notices are in
`usr/share/licenses/metadesk/`. Its key is an owner-only file outside the
image, `$XDG_STATE_HOME/metadesk/fips-client/node.key`, so replacing the
AppImage keeps it. The daemon and `--host` modes work as before.

## Smoke and compliance

`verify-container.sh` runs the image offline in another distribution and
requires the client to start its embedded node there
(`packaging/linux/verify-client-node.sh`).


The image carries `usr/libexec/metadesk/{verify-codecs,decode-smoke}` and a
643-byte synthetic H.264 frame. The latter calls the actual shipped
`md_decoder_*` API and checks one 16x16 RGBA frame, including libyuv conversion;
it is not merely FFmpeg's version/help output. `tests/make-fixture.c` generated
the input offline using distro FFmpeg/libx264; no generator or encoder library
is copied into the artifact. Fixture SHA256:
`de75b60e3df4da3dde9596f446582f56ac07891a6c39741bf84ba64b9e627bb2`.

The local GPG/zsync demonstration uses a new disposable identity, deletes its
private key, and writes an intentionally invalid update URL. No release key,
public endpoint, upload, or production signing claim. Detached signatures must
be verified by the owner-distributed release key before production use; zsync
metadata is not itself a signature.

The release producer records the installed Ubuntu binary/source version for
every copied distro DSO, places its copyright notice and common license text
in the AppDir, and supplies the exact source descriptor, upstream archives and
distro patches beside each architecture's image. The closure attachment also
includes pinned sources for the embedded runtime and its patched static libfuse.
Do not publish a standalone image without the matching attachments. See
[replacement and relinking instructions](../README.md#lgpl-library-replacement).
