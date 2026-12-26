# Linux packaging

W9 tooling, **not a qualified release**. See [VALIDATION.md](VALIDATION.md) for
actual results and remaining gates. The application is MIT. Native packages link
**system** FFmpeg; OCI requires the [FFmpeg](../ffmpeg/README.md) **container** profile and
its exact codec inventory. Cisco OpenH264 is never copied/downloaded by any tool
here. Do not substitute distro FFmpeg into a production OCI tree.

## Optional Manager in native packages

Release `.deb` builds (`debian/build-in-container.sh`) set
`MD_NATIVE_MANAGER=true`, so `build.sh native` also stages the GTK Manager, and
`debian/build-deb.sh` puts it in a second package, `metadesk-manager`. That one
depends on exactly the `metadesk` it was built with, because it uses private
interfaces of `libmetadesk`; the host and client need no GTK. Without the
variable the artifact is host + client only. The Manager needs
`libgtk-4-dev libadwaita-1-dev libgdk-pixbuf-2.0-dev libqrencode-dev libzbar-dev`
on the build system. RPM builders use `--with manager` (the spec declares the
pkg-config dependencies and RPM derives runtime dependencies). For a signed
Arch-native archive that includes the Manager, set `_with_manager=true` in the
AUR template; packaging rejects a mismatch between the archive and that list.
`xdotool` is only for native keyboard smoke tests; it is not a runtime package
dependency. The release RPM has no Manager yet (`md-hc59`). The separate Manager Flatpak includes its own video client but
omits QR support pending `md-rvu4`; it does not start a host.

## Inputs and ownership

Use an isolated matching-architecture Linux build root, not the main checkout.
Tools execute trusted ELFs (`ldd`); never process untrusted inputs. Outputs must
be new directories. Builds use **two jobs**, including upstream nostrc/nsync.
Meson has one native-only install option, `linux_package_rpath` (default false).
It emits the private RUNPATH at link/install time, avoiding destructive ELF
post-processing; OCI retains the existing empty install-RPATH behavior. Paths in commands below are absolute paths chosen by
the operator; `$SRC`, `$WORK` and `$NOSTRC` must not overlap output directories.

Pin metadesk and nostrc by full Git SHA. An exported source tree must contain
`.metadesk-commit` / `.nostrc-commit`, respectively (40 hex characters). Native
spec pins nostrc `e61df5198abef58f079a22ff1e1b5b9971879eee` and includes the
complete upstream source export **with its pinned submodules**, not a GitHub
archive with empty submodule directories. Record the archive hashes in release
provenance. Manifests include per-packaging-file hashes, source/nostrc revisions,
architecture, mode, FFmpeg policy and explicit dynamic-module boundaries.

`build-nostrc.sh` builds only required targets. Upstream at that pin forces JSON
shared even with `BUILD_SHARED_LIBS=OFF`. `static-json.py` creates a **private**
build overlay, archiving precisely the objects in CMake's trusted link manifest
(no globbing of stale objects, no editing upstream). Native staging rejects
nostrc/NIP shared dependencies. This overlay currently requires the Unix
Makefiles generator, which `build-nostrc.sh` selects for the two-argument
native/OCI profile. Portable producers can pass a third argument (a new
absolute install prefix) for the installed pkg-config SDK instead.

**Embedded FIPS node (md-yqcl.5).** Native packages carry nostrc's
`libfipsnode`, so FIPS sessions need no `fipsd`, TUN device or privilege;
`fipsd` stays a `Suggests`/optional dependency for `--fips-mode daemon`.
`build-fipsnode.sh SOURCE NEW_BUILD NEW_PREFIX` builds it as one static archive
from **its own nostrc revision** (`NOSTRC_FIPS_REVISION` in the release
workflow, `nostrc_fips_revision` in the spec; the export carries
`.nostrc-commit` like the other). The archive holds private copies of the
nostrc runtime it needs, so that revision is independent of the nostrc pin
above; it provides libfipsnode ABI 6 (metadesk needs 3 or newer). `build.sh native` takes the
prefix in `MD_FIPSNODE_PREFIX` and refuses to build without it.
`build-fipsnode.sh` stamps the prefix (`share/fipsnode`: revision, archive
hash, licence texts); `build.sh` checks the archive against the stamp, checks
it is the one on the link line and copies the stamp into the build as
`fipsnode-provenance`. `produce.py native` reads the revision and notices from
there (`--fipsnode-revision REV` makes it refuse any other revision), checks
that the shipped `libmetadesk` really contains the node and links no
`libfipsnode.so`, ships `nostrc-fipsnode-LICENSE`, `lwip-COPYING` and
`fips-upstream-LICENSE`, and records the revision under `fips` in the manifest. The
node adds libyaml to the build prerequisites; its other libraries were needed
already. OCI images build without it unless `MD_FIPSNODE_PREFIX` is set.

Ubuntu/Debian provide nsync; Fedora 44 aarch64 did not resolve `nsync-devel`.
The RPM builds pinned `third_party/nsync` 1.30.0 statically (commit
`5b420ef6b16532a4fad4be1fde8e483b6b7bd8f4`) with its Apache-2.0 notice and
`Provides: bundled(nsync)`. The rest of the linked Linux dependencies are distro
packages; no private FFmpeg, SDL, PipeWire, GLib or TLS stack in native packages.

## Native .deb and apt layout

Install development prerequisites in a disposable distro build root (see the
package list in `Containerfile.producer`; native builds do not need a private
FFmpeg prefix). Then:

```sh
"$SRC/packaging/linux/build-nostrc.sh" "$NOSTRC" "$WORK/nostrc-build"
"$SRC/packaging/linux/static-json.py" "$WORK/nostrc-build" "$WORK/nostrc-static"
"$SRC/packaging/linux/build-fipsnode.sh" "$NOSTRC_FIPS" "$WORK/fipsnode-build" "$WORK/fipsnode-prefix"
MD_FIPSNODE_PREFIX="$WORK/fipsnode-prefix" \
  "$SRC/packaging/linux/build.sh" native "$SRC" "$NOSTRC" "$WORK/nostrc-static" "$WORK/build"
"$SRC/packaging/linux/produce.py" native "$SRC" "$WORK/build" "$NOSTRC" "$WORK/native" \
  --fipsnode-revision "$(cat "$NOSTRC_FIPS/.nostrc-commit")"
"$SRC/packaging/linux/debian/build-deb.sh" "$WORK/native/tree" 0.1.0-1 "$WORK/deb"
lintian "$WORK/deb/"*.deb
"$SRC/packaging/linux/debian/apt-repo.sh" "$WORK/deb/"*.deb noble arm64 "$WORK/apt"
```

Releases do all of this in a container of each target
(`debian/build-in-container.sh`, targets in `../release/linux.sh`): Ubuntu 24.04,
Ubuntu 26.04 and Debian 13. Of the libraries the host uses, FFmpeg and libsecp256k1
change SONAME between them. A new target needs an image there, its name in the
release matrix (`release.yml`, `DEBS` in `assemble.py`) and in `install.sh`.

Build each distro ABI separately; do not
rename an Ubuntu binary tarball to claim Debian/Fedora/Arch compatibility.
`dpkg-shlibdeps` derives real SONAME/version dependencies. A `.deb` is assembled
with `dpkg-deb --root-owner-group`; no root install or service activation is used
on the producer. The apt layout has pool/, Packages/Packages.gz and Release with
hashes. **It is unsigned and must not be publicly published as-is.** The owner
must provide an apt origin/domain/suite policy and repository signing key,
create `InRelease` and `Release.gpg`, securely distribute the public key with
`signed-by=`, and set validity/rotation/retention policy. No key is embedded here.

Native libraries are private under `/usr/lib/metadesk`. Executables use the
Meson-generated, fixed **bundle-relative** `$ORIGIN/../lib/metadesk` RUNPATH; there are **no
producer paths** and no changes to `/etc/ld.so.conf*` or global ldconfig cache.
This is a deliberate native exception to OCI's *no RPATH at all* rule. Native
staging hashes its raw tree; Debian normalizes docs and emits package md5sums.

## RPM / Copr

`rpm/metadesk.spec` is a source-build spec, not a repacked Ubuntu executable.
The RPM passes native-only `--keep-debug`: rpmbuild, not the staging tool,
owns debug splitting/stripping. For a pre-release add `--define "prerelease alpha.5"`, which makes
the version `0.1.0~alpha.5`, in the source names below too. Create `metadesk-0.1.0.tar.gz` (top directory `metadesk-0.1.0/`, including the
export marker) and `nostrc-<full-sha>.tar.gz` (top directory `nostrc/`, including
its full-sha marker and submodules), place them in rpmbuild/SOURCES, and:

```sh
rpmbuild -ba --define "_topdir $WORK/rpmbuild" "$SRC/packaging/linux/rpm/metadesk.spec"
rpmlint "$WORK/rpmbuild/RPMS/"*/*.rpm "$WORK/rpmbuild/SRPMS/"*.rpm
```

Copr owner must supply the project/account, supported Fedora chroots/arches,
reviewed immutable source URLs/hashes and source uploads, maintainer identity,
release policy, and permission for bundled pinned nostrc/nsync. No Copr API call
is made. Fedora's distro FFmpeg codec coverage is its responsibility; help-smoke
is not hardware/video qualification.

## Arch / Omarchy

`aur/PKGBUILD` is an intentionally **unpublishable template** until the owner
publishes a release carrying the **Arch-native** x86_64 and aarch64 archives and
replaces both `OWNER_SHA256_*` values with their digests from that release's
`SHA256SUMS`, sets `_tag` to the release tag and `pkgver` to match
(`v0.1.0-alpha.6` is `0.1.0alpha.6`, which pacman orders before `0.1.0`).
`SKIP` checksums are not allowed. AUR's official Arch target is x86_64; aarch64
is an Arch Linux ARM extension.

The release adapter builds those archives (`../release/linux.sh build arch`,
the `arch` cell of the release matrix on each architecture). In Arch Linux
(x86_64) or Arch Linux ARM (aarch64), pinned by digest,
`aur/build-in-container.sh` builds the native tree as above (packages in
`aur/build-packages.txt` plus the recipe's own `depends`), archives `tree/` as
`metadesk-TAG-archlinux-ARCH.tar.gz`, runs `makepkg --verifysource` and
`makepkg --cleanbuild` on the PKGBUILD with only `pkgver`, `_tag` and that
architecture's checksum filled in, and requires namcap to be clean: no output
on the recipe, and no error (a linked library whose package `depends` lacks is
one), architecture literal, unresolved library or ELF file without full RELRO in
the package. namcap 3.6 files Arch Linux ARM's 64-bit libraries under i686 and
then finds none of them; `aur/namcap/sitecustomize.py`, loaded only for that
run, fills the cache it reads so the dependency check works on aarch64 too. The package is then installed in a clean container of the
same image and smoke-tested like the RPM. The archive is the release asset; its
receipt records the package's dependencies, and `assemble.py` adds it to the
SBOM as a native, system-FFmpeg cell.

`package()` refuses a tree with a NEEDED soname that neither the tree nor a
package named (or provided) in `depends` supplies, so `depends` must list the
real provider of every linked library (on current Arch: `libpipewire`,
`libgcc`, `libstdc++`, not only `pipewire` and `gcc-libs`).

Native trees link with full RELRO (`build.sh native` adds `-z relro -z now`
to `LDFLAGS`; `produce.py native` refuses an ELF file without it). No AUR SSH
key, push, or release download is performed by this lane.

## User service and device access

Packages install `/usr/lib/systemd/user/metadesk-host.service`; they **never
enable/start it**. After configuring the account/signer and desktop session,
the user may run `systemctl --user enable --now metadesk-host.service`.
Import DISPLAY/WAYLAND_DISPLAY and session environment via the desktop's normal
systemd user integration. Use a per-user drop-in to select explicit options.
`NoNewPrivileges=yes` and `UMask=0077` protect the user process/state. The unit
follows graphical-session.target; it is not a system/root daemon and does not
create or substitute a desktop. Installation and package removal do not touch
an existing user's running service.

No udev rule or broad `/dev/uinput` grant is shipped. Device/input enablement is
explicit administrator policy with the Linux-input lane; using accessibility
or observation-only mode must not require a globally writable device. Optional
Wayland input remains a source-build opt-in. No service smoke here exercises
live capture, AT-SPI, or uinput.

## OCI producer and runtime consumer

The host-only OCI producer is exempt from the embedded-node desktop release
requirement. It uses direct IP or a separate
[`fipsd` sidecar](../../deploy/containers/compose.mesh.yaml); the default recipe
does not supply a node prefix. An explicit private build using
`MD_FIPSNODE_PREFIX` can still link the static node.

`Containerfile.producer` uses the pinned Ubuntu 24.04 multiarch digest from the
contract validation. Supply a complete private context containing `src/`,
`nostrc/`, `ffmpeg-prefix/` from the architecture-specific container-profile build and a
curated `legal/` tree containing **each private dependency's exact notices,
corresponding source/patches/build instructions and LGPL replacement/relink
instructions**. The producer refuses a system/wrong-license/wrong-codec FFmpeg. Copied
pkg-config prefix/libdir/includedir fields are relocated and validated before
compilation; already-staged FFmpeg copies must byte-match their verified inputs.

```sh
podman build --layers=false -t localhost/md-w9-producer:local \
  -f "$SRC/packaging/linux/Containerfile.producer" "$WORK/context"
podman create --name md-w9-export localhost/md-w9-producer:local
podman cp md-w9-export:/output/tree "$WORK/runtime-bundle"
podman rm md-w9-export
# Use a PRIVATE COPY of deploy/containers as the context, not a source checkout.
cp -a "$SRC/deploy/containers" "$WORK/consumer"
cp -a "$WORK/runtime-bundle" "$WORK/consumer/runtime-bundle"
podman build --layers=false -t localhost/md-w9-agent:local \
  -f "$WORK/consumer/Dockerfile.agent" "$WORK/consumer"
"$SRC/packaging/linux/verify-image.sh" localhost/md-w9-agent:local md-w9-gates
```

The image checks SHA256SUMS, the manifest mode, no producer RUNPATH/RPATH and
in-image `ldd`. Runtime helper verifies hashes/closure and fail-closed
no-desktop behavior without any desktop mount. **Gate 5 and authenticated-session
SIGTERM still require a separately authorized matching-UID desktop run.**
Do not treat `verify-image.sh`'s explicit NOT RUN output as release acceptance.
Runtime probe expectations use the same target-architecture encoder selector as
the FFmpeg builder; QSV/libvpl are x86/x86_64-only. `verify-image.sh` writes
receipts under ignored `packaging/linux/output/receipts/`, or `MD_RECEIPT_DIR`.
Keep build/test command captures in that ignored output tree, not in Git.
Run both x86_64 and aarch64 matrices in owner CI without overriding the
architecture-specific encoder gates.
[`throwaway-bundle.sh`](../../deploy/containers/reference/throwaway-bundle.sh) remains historical fixture tooling, **not a
release producer**. Existing spike consumer/compose instructions stay historical.

`Containerfile.native-smoke` installs a real native .deb in a disposable image.
It is only package-install/entrypoint/signing-plumbing qualification, **not** the
minimal-LGPL production OCI channel and must never be promoted as such.

## Signed publish: inert unless explicitly executed

```sh
"$SRC/packaging/linux/publish.py" localhost/md-w9-agent:local ghcr.io/owner/metadesk:VERSION
# Prints commands; does not invoke podman/cosign, read keys or touch a registry.
```

Owner CI, **after all contract/legal gates**, supplies registry/repository,
credentials, immutable version/tag and arch-manifest policy, cosign private key
reference + separately trusted verification public key (or a reviewed keyless
OIDC policy), transparency/retention policy and promotion authorization. It can
then opt in with `--execute --key KEY --public-key PUB`. Push receipts resolve
the actual registry digest; both signing **and verification use that digest**,
not a mutable tag. Release mode keeps normal TLS and transparency defaults.

A local demo may use `--execute --local-demo` only for a loopback destination
`127.0.0.1:PORT/md-w9-*` or `localhost:PORT/md-w9-*`. Supply a throwaway key pair
and `COSIGN_PASSWORD`; no real key or registry credentials. Demo alone disables
TLS verification/transparency upload; with tested cosign 3.1.4 it explicitly
selects the deprecated legacy offline format and disables TUF service selection.
These offline compatibility flags are NEVER passed in release mode. It proves crypto/publishing plumbing, not
release trust, hosted CI or owner key policy. See
[cosign signing documentation](https://docs.sigstore.dev/cosign/signing/signing_with_containers/)
and the result summary in VALIDATION.md. Debian packaging conventions follow the
[Debian maintainer guide](https://www.debian.org/doc/manuals/debmake-doc/).

## Managed graphical-session host (W17)

The staged deb/rpm/AUR tree ships the refined opt-in systemd user unit.
Managed Linux video refuses rather than open portal consent UI; see
[host lifecycle](../../docs/host-lifecycle.md) before enabling the unit.
No linger or root service is installed.
