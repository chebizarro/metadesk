# Packaging gate follow-ups (md-50ig, md-njz4, md-hpbe)

Date: 2026-12-25/26. Branch `fix/packaging-gates`, from the qualification
findings in [linux.md](linux.md) (L5, L9) and [macos.md](macos.md) (finding 4).
Linux runs used the shared VM (Ubuntu 24.04 aarch64, rootless Podman behind a
`docker` shim, user-scope Flatpak with GNOME 51 Platform/SDK), with:

```sh
TAG=v0.1.0-qual.2
NOSTRC_REVISION=e61df5198abef58f079a22ff1e1b5b9971879eee
NOSTRC_FIPS_REVISION=e61df5198abef58f079a22ff1e1b5b9971879eee
RUNNER_TEMP=<work>/rt-<format>
bash packaging/release/linux.sh build flatpak|arch
```

## md-50ig — Flatpak gate checks what loads

`packaging/flatpak/check-loaded-libraries.py`, run by `linux.sh build flatpak`
on each installed app: `ldd` inside the sandbox (`flatpak run --command=sh`,
with the `/app/lib`-first `LD_LIBRARY_PATH` of the `wrap-runtime.sh`
launchers) over every shipped ELF file. It fails when a shipped library (file
or symlink) is outside `/app/lib`, a library symlink leads out of the app, a
soname we ship (file name or ELF SONAME) resolves anywhere but
`/app/lib/<soname>`, anything resolves to another app directory, a library is
not found, or `ldd` itself fails. The soname-to-path map goes into the receipt
as `loaded_libraries`.

**Regression reintroduced** (the `opus` module without
`-DCMAKE_INSTALL_LIBDIR=lib`, Client built with `packaging/flatpak/build.sh`;
its own codec, decode and node smokes passed):

```
org.metadesk.Client, commit 9640ac97dee6, /app/lib64: cmake libopus.so libopus.so.0 libopus.so.0.11.1 pkgconfig
exit=1
org.metadesk.Client: shipped libraries are not the ones the sandbox loads:
/app/lib64/libopus.so: shipped outside /app/lib, which is the only app library directory the Flatpak loader searches
/app/lib64/libopus.so.0: shipped outside /app/lib, which is the only app library directory the Flatpak loader searches
/app/lib64/libopus.so.0.11.1: shipped outside /app/lib, which is the only app library directory the Flatpak loader searches
/app/bin/metadesk-client.bin: libopus.so.0 loads from /usr/lib/aarch64-linux-gnu/libopus.so.0, not the /app/lib64/libopus.so.0 we ship (runtime-resolved duplicate)
```

The same gate on the release-adapter Client, reinstalled from its bundle over
the regressed one (commit `be1b433aafec`), exits 0.

**Fixed tree, real release adapter** (`linux.sh build flatpak` at `e3199fa`):
both apps passed every adapter check including the gate; receipts
`org.metadesk.{Client,Manager}-v0.1.0-qual.2-aarch64.flatpak.json` record
`libopus.so.0 => /app/lib/libopus.so.0`. The final gate (`515f10e`) on the
installed apps:

```
org.metadesk.Manager (commit fc02680847fd, no lib64): exit 0
org.metadesk.Client  (commit be1b433aafec, no lib64): exit 0
  both: libSDL2-2.0.so.0 libavcodec.so.62 libavutil.so.60 libcjson.so.1 libjansson.so.4
        libmetadesk.so.0 libnostr-json.so.2 libnsync.so.1 libopus.so.0 libsecp256k1.so.5
        libsodium.so.26 libvterm.so.0 libwebsockets.so.19 libyaml-0.so.2 libyuv.so
        => /app/lib/<soname>; every other soname, and the dynamic loader, resolves
        to the GNOME 51 runtime (Manager 112, Client 45)
```

(`libb2` and `libnsync_cpp` are shipped but linked by nothing, which the gate
allows.)

## md-njz4 — Arch release target and namcap

`linux.sh build arch` (release matrix cell `arch` on x86_64 and aarch64):
`packaging/linux/aur/build-in-container.sh` in
`archlinux@sha256:ff915a70…e334` (x86_64) or
`menci/archlinuxarm@sha256:d37970…e3e8` (aarch64) builds the native tree,
archives it as `metadesk-TAG-archlinux-ARCH.tar.gz` (the asset the PKGBUILD
downloads), runs `makepkg --verifysource` and `--cleanbuild` on the PKGBUILD
with only `pkgver`, `_tag` and that checksum filled in, and requires a clean
namcap; the package is then installed in a clean container and smoke-tested
like the RPM. `assemble.py` adds the receipt as a native, system-FFmpeg SBOM
cell.

Run on the VM at `515f10e` (aarch64; x86_64 has no host here):

* `makepkg` finished `metadesk-bin 0.1.0qual.2-1`; the rendered PKGBUILD
  differs from the template in exactly `pkgver=0.1.0qual.2`,
  `_tag=v0.1.0-qual.2` and `sha256sums_aarch64=('2aee5853…12fa')`, the
  archive's checksum.
* `namcap PKGBUILD`: empty. `namcap -i` on the package: no error, no
  RELRO, host-type or "uninstalled dependency" finding; the one warning is
  `Dependency included, but may not be needed ('pipewire')`, and all 32
  linked dependencies are "detected and satisfied".
* Clean container: `pacman -U`, `pacman -Qkk` (33 files, 0 altered),
  `--help` for host and client, `smoke-audio` (`PASS: installed host encoded
  Ogg/Opus and exercised libswresample and SpeexDSP`), no unresolved
  library, embedded FIPS refusing without a signer, D-Bus signer reporting
  no session bus. No `libavcodec`/`libavutil` in the archive.
* Receipt `metadesk-v0.1.0-qual.2-archlinux-aarch64.tar.gz.json`: platform
  `arch`/`aarch64`, revision `515f10ee8f44`, nostrc FIPS node `e61df5198abe`,
  `private_origins` `{}`, the archive at 2,390,579 bytes.
  `assemble.py --sbom-only` on it records the measured cell `arch/aarch64`
  and the asset as `arch`, `aarch64`, `unsigned`, `System FFmpeg (not
  bundled)`.

namcap findings from L5:

* `specific-host-type-used x86_64`: the PKGBUILD names its archives from
  `arch=()` and `_tag`; `namcap PKGBUILD` prints nothing.
* `lacks FULL RELRO`: `build.sh native` links with `-z relro -z now` and
  `produce.py native` refuses an ELF file without `GNU_RELRO` and `BIND_NOW`.
  Shipped host, client and `libmetadesk`: `GNU_RELRO`, `FLAGS BIND_NOW`,
  `FLAGS_1 NOW`.
* Dependency checks: namcap 3.6 files every `ldconfig -p` entry that is not
  `libc6,x86-64` under i686 and looks 64-bit NEEDED libraries up under x86-64
  only, so on Arch Linux ARM every library, `libc.so.6` included, was an
  "uninstalled dependency" (41 warnings) and a missing `depends` entry was
  never reported. `aur/namcap/sitecustomize.py`, loaded only for the package
  check, fills that cache. Measured on the built package with the recipe's
  depends installed: the only remaining finding is
  `Dependency included, but may not be needed ('pipewire')` (the daemon;
  `libpipewire` is the linked library). Negative control, `nsync` deleted from
  the package's `.PKGINFO`:
  `E: Dependency nsync detected and not included (libraries ['usr/lib/libnsync.so.1'] needed in files ['usr/lib/metadesk/libmetadesk.so.0.1.0'])`.
  The producer fails on any namcap error and on "uninstalled dependency", so
  a namcap that changes shape cannot silently blind the check again.

## md-hpbe — DMG mounts without deprecated hdiutil verbs

macOS 27.0.1 prints `hdiutil: WARNING: 'hdiutil attach -readonly -nobrowse
-mountpoint ...' is deprecated. Please use 'diskutil image attach --readOnly
--mountOptions nobrowse --mountPoint ...' instead.` and the same for `detach`
(`diskutil eject`). `packaging/release/macos-image.sh` attaches with
`diskutil image attach --readOnly --nobrowse --mountPoint` where `diskutil
image` exists (macOS 26 and later) and with `hdiutil attach` on older
runners, where it is not deprecated; it detaches with `diskutil eject`, which
every supported release has. On this Mac the mount, payload checks
(`verify-app.sh` for both apps, codec rejection, embedded node, `measure_dmg.py`)
and EXIT-trap eject of `macos.sh` ran on the prebuilt
`Metadesk-0.1.0.dmg` with no warning; `test_macos_image.py`'s real-image test
fails with the old `hdiutil` calls (the warning above) and passes now.
`install.sh` and `make-dmg.sh` pass `-quiet`, which suppresses the warning.

## Tests

| Suite | macOS 27 | VM (Ubuntu 24.04) |
|---|---|---|
| `packaging/release` (unittest discover) | 51 OK, 1 skipped | 51 OK, 1 skipped (real DMG) |
| `packaging/linux/tests/test_safety.py` | 20 OK, 2 skipped (Linux readelf) | 20 OK |
| `packaging/appimage/tests/test_packaging.py` | 9 OK | 9 OK |
| `packaging/macos/test-packaging.py` | 14 OK | — |
| Meson suite (`build-agent`, at `515f10e`) | 157 OK, 0 FAIL, 4 SKIP (PTY escape fallback, two FIPS node, AX live) | — |
