# Windows ARM64 MSI producer

This lane builds a **per-user**, native Windows ARM64 MSI using **WiX 5.0.2**
(v4 XML namespace). It installs under `%LOCALAPPDATA%\Programs\Metadesk`, adds
host/client Start-menu shortcuts and a **user** PATH entry. The package is
authored for per-user installation without elevation, but a non-elevated
install with UAC enabled was not verified. The default feature
creates no session-0 service, firewall rule, scheduled task, host process or
relay session. Capture/input must run in the logged-in user's interactive
session. The optional HostLogon feature only adds controls
for explicitly enabling an interactive logon task; neither it nor a shortcut
provisions an account.

The host and client ship the NIP-46 remote signer backend (nostrc NIP-46 and
NIP-04 plus Jansson). NIP-55L (D-Bus) and NIP-5F (Unix socket) are not enabled.
Configure an explicit bunker or provision a saved NIP-46 account as appropriate;
the host shortcut uses the current user's saved state. An ephemeral direct key
is not a restorable saved account.

Both executables carry the embedded mesh node, statically linked into
`libmetadesk-0.dll`. There is no daemon, TUN adapter, MSYS2 runtime requirement,
or installer firewall rule. Launch both sides with `--fips-mode embedded` and
`--fips-config FILE` with static peer addresses. The Windows embedded node
does not support relay rendezvous in this release (md-yxlk). The MSI supplies no secret key,
site configuration or default STUN service. See the
[embedded node guide](../../README.md#embedded-node-no-daemon).

The host and viewer Start-menu shortcuts pass no arguments. The host still uses
the ordinary TCP listener (direct IP, or daemon/TUN if configured); the viewer
requires a target and defaults to daemon mode for identity-based connections.
Neither shortcut selects embedded mesh. Changing them should be a separate
first-run setup choice, with explicit identity, relay and static peer configuration.

Embedded sessions carry the stream over peer UDP rather than an inbound
Windows TCP listener. Allow outbound relay and UDP traffic and its replies.
Managed firewall policies and NATs can still prevent peer reachability.
For direct-IP LAN sessions only, if Windows Firewall blocks the host, allow the
specific executable and TCP port on a trusted profile. Neither a successful
`--help` nor relay bridge readiness checks mesh connectivity or capture.

The node creates one key per role on first use:
`%LOCALAPPDATA%\metadesk\credentials\fips-node-{host,client}.dpapi`
(current-user DPAPI and owner-only DACLs). When the store is locked or
unavailable, Metadesk logs an owner-only fallback at
`%LOCALAPPDATA%\metadesk\fips-{host,client}\node.key`. That fallback is not
DPAPI-encrypted.

## Inputs and build

Use a CLANGARM64 shell in a private tree, **never** a sibling's build/install
paths. Prerequisites: MSYS2 clang, Python >=3.12, CMake, Meson, Ninja, pkgconf;
MSYS git/make/patch/diffutils; installed CLANGARM64 development/runtime packages
listed in `docs/testing/windows-build.md` plus libvpl, libsodium, libyaml, GLib, libpng, opus, libogg and speexdsp. The VM qualification
extracts the three missing MSYS tools privately, without altering its package
database. libvterm (MIT; host PTY service and viewer terminal pane) is not an
MSYS2 package input: `build-arm64.sh` compiles the locked 0.3.3 release archive,
the one the macOS and Flatpak producers use, and links it statically into both
executables. The proof survives stripping: Meson has the linker write a map
beside each executable (`-Wl,-Map`), and `stage.py` fails unless that map
belongs to the staged image (identical loaded sections, which stripping and
Authenticode leave alone), defines `vterm_new` in `.text` from `libvterm.a`,
and neither the executables' import tables nor the closure name a libvterm
DLL. It stages the `LICENSE` and records the archive, map hashes and linked
libvterm objects in `runtime-manifest.json`; `build-msi.ps1` checks the
receipt against the lock and requires that proof for both executables. All compile commands are bounded to `-j2`. In `sources.lock.json`,
`type: git` (FFmpeg, nv-codec-headers, nostrc and secp256k1) shallow-fetches
the full `commit`, verifies it and its `tree`, and exports only the locked
source. `type: git-blobs` verifies individual files by Git blob ID (AMF and
libyuv notices). `type: archive` verifies a published asset by `sha256`
(libidn2); `--cache` only applies to that type. `type: file` verifies
SHA-256 without extraction (GLib source tarball and upstream patch).
The current nostrc pin is `e61df5198abef58f079a22ff1e1b5b9971879eee`; Windows
builds both the SDK and the static node from that tree. The SDK also uses the
build-tree nostr-json import library. The producer applies a
[Windows NIP-11 trust patch](patches/0001-nip11-use-windows-ca.patch) to its
private copy so libcurl's separate HTTPS relay probe uses the same app-local
PEM as the WSS connection. The installer records and carries this patch.
AMF fetches only its pinned header subtree and license (58 Git-blob-hash-verified
files), not its multi-gigabyte repository containing unrelated SDK binaries.
Runtime DLL package versions are also pinned by the reviewed license policy.
Other MSYS2 development/tool package versions must match the qualification
inventory; package repositories are rolling, **not** an immutable SDK lock.
Do not call this a bit-for-bit reproducible release or a fully source-pinned
Windows dependency toolchain. Source tar mtimes, MSI IDs, Authenticode signatures
and RFC3161 timestamps are not normalized. File/component identities are stable.

```bash
export MSYSTEM=CLANGARM64
export PATH=/clangarm64/bin:/usr/bin
cd /c/Users/bizarro/md-w10
python metadesk/packaging/windows/fetch-sources.py inputs
bash metadesk/packaging/windows/build-arm64.sh inputs /c/Users/bizarro/md-w10/build
```

`build-arm64.sh` builds static MIT secp256k1 privately rather than inheriting the
VM's unowned DLL, sets FFmpeg's target explicitly to `mingw32/aarch64` (the MSYS shell itself is
x64-emulated), builds the complete Windows FFmpeg profile with the carried
MF `VT_BOOL` patch, then builds nostrc and both products. It never modifies
`packaging/ffmpeg/`. The stage contains only the recursive ARM64 PE import
closure, with an explicit SDL3 dlopen edge for sdl2-compat, not an indiscriminate
copy of MSYS2 bin. DLLs resolve only from the private FFmpeg/nostrc/product output and
CLANGARM64 prefix; API-set/System32 imports are OS-owned and not copied. Driver
DLLs dynamically loaded by NVENC/AMF are OS/user-owned, not bundled.
The ARM64 profile contains NVENC, AMF, and Media Foundation; QSV is x86-only.
Unknown runtime packages/versions, unresolved imports, non-ARM64 objects, forbidden codec
DLL names, unexpected FFmpeg codecs/configuration or MF patch drift fail.
The runtime inventory executable checks **the staged** avcodec/avutil DLLs.

`runtime-manifest.json` records hashes, imports, OS imports, package versions,
reviewed library license families and original package metadata. It records the
node's locked source, linkage and notices, hashes the PE that contains it, and
hashes the exact GLib source and MSYS2 build inputs in `sources/glib2/`.
The node's static linkage is proved as libvterm's is, so it survives a
stripped `libmetadesk-0.dll`: the DLL's linker map (`libmetadesk-0.map`) must
match its loaded sections and define `fips_node_create` in `.text` from a
member of the `libfipsnode-static` archive (`stage.py --fipsnode`) with that member's
exact size, and no node DLL may be imported. `build-msi.ps1` requires the
recorded proof.
Windows is not an input to the current GitHub release assembler; Windows
staging and MSI authoring enforce its lock and manifest. The VM's
libidn2 package omits license texts: the producer therefore requires hash-pinned
upstream 2.3.8 source and copies its licenses/library copyright header, also
shipping that upstream archive offline. This is not a substitute for publishing
the exact MSYS2 patches/recipe. libyuv LICENSE/PATENTS/AUTHORS are pinned to its
actual package source revision. `runtime-licenses.json`
is the versioned review allowlist; changing it requires inspecting the exact package's
upstream texts and actual library license, not guessing from its name. Dual
licensed libraries must use the documented non-GPL option. Full package/tool
versions and configure receipts remain in the build output. This gate does not
prove all possible runtime dlopens; installed help tests remove MSYS2/build paths
from DLL search and therefore catch missing startup libraries.

## Release versions

Pass the exact release tag (or proposed tag during qualification) as
`MD_RELEASE_TAG=v0.1.0-alpha.6` in the CLANGARM64 shell **before**
running `build-arm64.sh`. This is the same tag used by the release workflow
for its artifacts and Homebrew cask. The build passes it to Meson; the host
reports `metadesk-host 0.1.0-alpha.6` with `--version`. The MSI producer
reads that version from the staged host: there is no independent numeric
version to set. The MSI filename uses the public version without the leading
`v`. Meson's base version remains separate from the release label.

MSI compares only the first three numeric fields (limits 255, 255, 65535).
For public version `M.m.p`, ProductVersion is `M.m.(256*p + slot)`.
All three public components must be 0–255; prerelease numbers must be 1–63,
without leading zeros. The slots are `n` for `alpha.n`, `64+n` for
`beta.n`, `128+n` for `rc.n`, and 255 for final. Other suffixes, build
metadata, and out-of-range releases are rejected. For example:

| Release tag | MSI ProductVersion |
|---|---|
| v0.1.0-alpha.5 | 0.1.5 |
| v0.1.0-alpha.6 | 0.1.6 |
| v0.1.0-beta.1 | 0.1.65 |
| v0.1.0 | 0.1.255 |
| v0.1.1 | 0.1.511 |

Leave `MD_RELEASE_TAG` unset for an untagged development build. The host
and filename use the Meson base with `-dev`; the MSI uses reserved
ProductVersion `0.0.0`. Install it on a clean test account or uninstall an
existing Metadesk MSI first. It cannot replace a release. A release can
replace it, and it cannot co-install into the same directory; uninstall
before switching between different development builds.

## MSI and signing

Obtain WiX 5.0.2 from its [official release](https://github.com/wixtoolset/wix/releases/tag/v5.0.2).
The VM uses process-only `powershell -NoProfile -ExecutionPolicy Bypass` to
run these unsigned development scripts; no persistent execution policy changes.
It uses an administrative extraction of `wix-cli-x64.msi` into the private
lane directory (x64 tool runs under Windows ARM64 emulation):

```powershell
msiexec /a C:\Users\bizarro\md-w10\wix-cli.msi /qn TARGETDIR=C:\Users\bizarro\md-w10\wix
$wix = 'C:\Users\bizarro\md-w10\wix\PFiles64\WiX Toolset v5.0\bin\wix.exe'
$python = 'C:\msys64\clangarm64\bin\python.exe'
.\metadesk\packaging\windows\build-msi.ps1 -Stage .\build\stage -Output .\unsigned -Wix $wix -Python $python
```

Default is **unsigned dry run**, with no certificate-store access. Opt-in
`-Sign -CertificateThumbprint <thumbprint> -TimestampUrl <RFC3161-URL>
-SignTool <SDK-signtool.exe>` signs each PE, updates its recorded hash, builds the
MSI, signs it and runs `signtool verify /pa /all /v`. It uses CurrentUser\My
(`/s My`, no `/sm`). The owner must provide a trusted code-signing certificate
with an accessible private key (or adapt the explicit signing boundary for
Azure Trusted Signing: account/profile, identity permissions, client plugin,
metadata and approved endpoint). A self-signed certificate is **not** a release
identity and does not establish SmartScreen reputation. No production keys or
credentials belong in this repository.

After the MSI is built, write its CycloneDX SBOM from the same stage. The
hosted release assembler only covers the release matrix, so `sbom.py` describes
the natively built MSI with the same component shapes: every staged PE with its
SHA-256 and MSYS2 package, FFmpeg, nostrc (embedded FIPS node), secp256k1,
static libvterm, Dear ImGui and the CA bundle. It refuses a stage whose PE files
no longer match `runtime-manifest.json` or whose source inputs are not the
reviewed lock. Pass the full commit the stage was built from:

```powershell
& $python .\metadesk\packaging\windows\sbom.py --stage .\build\stage `
  --msi .\unsigned\metadesk-0.1.0-alpha.6-arm64.msi --revision <commit> `
  --signing unsigned --output .\unsigned\metadesk-0.1.0-alpha.6-arm64.cdx.json
```

`test-signing.ps1 -Run` demonstrates the same path using a one-day throwaway
CurrentUser certificate, temporarily trusts only that certificate in
CurrentUser\Root, and deletes both entries and the private key in `finally`. The current VM's SSH
context rejects both .NET and certificate-only `certutil -user` Root imports
with `ERROR_NOT_SUPPORTED`; trusted self-signed verification is therefore
**not qualified** here. The exact console/profile/policy cause is not established.
Do not change machine trust, disable verification or automate a console prompt.
Microsoft documents the [Root store's protected nature](https://learn.microsoft.com/en-us/windows/win32/seccrypto/managing-certificates-with-certificate-stores)
and the [explicit user-store certutil operation](https://learn.microsoft.com/en-us/windows-server/administration/windows-commands/certutil#-addstore).
Use a disposable copy of the stage: signing changes DLL/exe bytes. Production
signatures need an owner-approved RFC3161 service; timestamp availability is a
hard failure, not a reason to silently omit it.

The [Environment authoring](https://docs.firegiant.com/wix/schema/wxs/environment/)
uses `Permanent=no`, `System=no`; uninstall removes just our PATH entry.
The [MajorUpgrade authoring](https://docs.firegiant.com/wix/schema/wxs/majorupgrade/)
blocks downgrades and removes the previous product inside the install transaction.
Running the same MSI again enters normal Windows Installer maintenance
(repair with `msiexec /f`). A different MSI at the same version is refused;
publish distinct release tags rather than rebuilding an existing release. HKCU stores/restores the installed directory for normal
maintenance/uninstall; only the dedicated `Software\Metadesk.Installer` marker
tree is deleted, not application settings.
Never change UpgradeCode `0D682EE1-44D8-49AA-865E-EB91C50890FB` between releases.
Harvested per-user components use stable path-derived GUIDs and HKCU keypaths;
all authored subdirectories/shortcuts are removed on uninstall. User-created
files/configuration are never recursively deleted. Neither installer nor test
harness locks/disconnects the console or stops another lane's processes.

## Installed validation and winget (no submission)

```powershell
.\metadesk\packaging\windows\test-install.ps1 -Msi .\unsigned\metadesk-0.1.0-alpha.6-arm64.msi -EvidenceDirectory .\smoke
# Optional -UpgradeMsi points to an MSI built with a later release tag.
.\metadesk\packaging\windows\write-winget.ps1 -Msi .\unsigned\metadesk-0.1.0-alpha.6-arm64.msi -InstallerUrl https://example.invalid/metadesk/metadesk-0.1.0-alpha.6-arm64.msi -Output .\winget
winget validate .\winget
```

The winget generator reads ProductVersion and ProductCode from the finished
MSI. Winget uses the sortable numeric ProductVersion as PackageVersion,
matching Windows Apps & Features; the original release version is in the
file/URL and manifest release notes. Development MSIs cannot generate winget
manifests. The templates under `winget/` are examples, not release inputs.

The test uses `%LOCALAPPDATA%\Programs\Metadesk-W10-Test`, refusing any existing
product/menu/installer key. It launches new `cmd /d` processes using persisted
machine/user PATH, without MSYS2 or build-tree paths, checks both `--help`s and
installed PE hashes, uninstalls and checks files/shortcuts/registry/PATH cleanup.
MSI registration/cache is managed by Windows Installer, not manually deleted.
Do not run against another lane's binary directory. It is not a factory-clean
VM or a cross-OS stream test. `test-packaging.py` tests authoring identities and
scope locally; it is not a substitute for native install/uninstall.

The checked-in three-file winget set is a **non-submittable qualification
sample**: its URL is intentionally unhosted, and its hash/ProductCode refer to
the recorded local unsigned artifact. Regenerate **after final release signing**
with the actual HTTPS release URL. Match MSI version, architecture, scope,
hash and ProductCode. `winget validate` schema success alone does not establish
hosted download/install acceptance. See Microsoft's [manifest documentation](https://github.com/microsoft/winget-pkgs/blob/master/doc/manifest/schema/1.6.0/installer.md).
No manifest submission or public upload is performed here.
`build-msi.ps1` also runs `wix msi validate` and fails on ICE errors. ICE91
warnings are expected for this intentionally per-user-only payload; ICE61 warns
about the explicit same-three-part-version upgrade policy. Warnings are retained,
not suppressed, and are not represented as errors or a warning-free result.

## Release gates

Owner-supplied trusted signing/Trusted Signing, immutable Windows dependency
source/package lock (including OpenSSL family reconciliation), exact sources
for every redistributed LGPL library, same-release FFmpeg source publication,
release notes from `packaging/RELEASE_NOTES_TEMPLATE.md`, SBOM and hosted winget
install acceptance remain release gates. Source and license material is not a
blanket H.264 patent clearance. No OpenH264 runtime download/UI is claimed by
this packaging work. x64 and older Windows support require separate native
build/install qualification; the available VM is Windows 11 ARM64 only.

For alpha.6, the unsigned MSI was built natively outside the hosted release
workflow. The owner used the installed ARM64 host and viewer over the mesh
with GNOME peers. Install, uninstall, upgrade and downgrade rejection were
checked separately. Live winget installation was not tested. Native x64
product/installer qualification is tracked by **md-sfxh**.

## Optional host logon controls (W17)

Install `ADDLOCAL=Main,HostLogon` to add the explicit Enable Host at logon action.
Provision a host account before enabling it. The task is InteractiveToken/Limited,
never a session-0 service; stop/uninstall in the same interactive session.
See [host lifecycle](../../docs/host-lifecycle.md) for stop, logs and limitations.

## TLS trust

The Windows build and MSI use the same pinned
[2026-12-03 curl Mozilla CA extract](https://curl.se/ca/cacert-2026-12-03.pem)
as the macOS apps. The MSI stages `cacert.pem` next to its executables and
`licenses/cacert-MPL-2.0.txt`. Staging verifies the pin; the runtime manifest
records the source, version, SHA-256 and MPL-2.0 notice path. MSI authoring
checks the staged PEM against the manifest before harvesting. When updating
the bundle, verify the dated upstream PEM and checksum and update both
platform pins and the Meson copy input.

Host and client configure the bundle from their executable directory
before initializing any network clients. No user environment setup is
needed. For nostrc/libwebsockets (including the NIP-46 pool and embedded
FIPS relay rendezvous when enabled), they supply OpenSSL's default CA file
in the process environment; existing LWS Windows-store imports are unchanged.
The libcurl clients pass the same file explicitly. A nonempty operator
`SSL_CERT_FILE` overrides the shipped file. Peer and hostname verification
remain enabled; pinned desktop-stream TLS is unchanged. A missing bundle
without an override is a startup error.

Shipping a bundle avoids reliance on whether Windows has fetched a root
on demand. Switching to the Windows chain engine would require integrating
it consistently across the existing OpenSSL and libcurl clients.
See [the native relocated TLS check](../../docs/testing/windows-build.md#app-local-tls-trust-qualification).
