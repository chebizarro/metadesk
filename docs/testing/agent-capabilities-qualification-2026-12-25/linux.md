# Linux release-artifact qualification (md-72z1.37, Linux slice)

Date: 2026-12-25/26. Machine: the shared Linux VM, Ubuntu 24.04.5 LTS on
aarch64 (10 vCPUs, 3.8 GiB RAM), rootless Podman, user Flatpak. Nothing ran
in the VM's live GNOME session, its PipeWire graph or its session/AT-SPI
buses: every desktop below is a private one inside a container (or, for the
portal check, inside a private user and mount namespace).

Branch `qual/linux-packages`. Release adapter inputs for every artifact:

```sh
TAG=v0.1.0-qual.1
NOSTRC_REVISION=e61df5198abef58f079a22ff1e1b5b9971879eee
NOSTRC_FIPS_REVISION=e61df5198abef58f079a22ff1e1b5b9971879eee
FEDORA=registry.fedoraproject.org/fedora@sha256:e47bc35e0f02d8b490f17c9a11dee69c87a393de8d4e5bc81a3fa04b7a7c7ab9
RUNNER_TEMP=<work>/rt-<format>
bash packaging/release/linux.sh build deb-ubuntu24.04|rpm|flatpak|appimage
```

`<work>` is the VM work directory; `<repo>` is a clean clone of the branch
base `def9e57342949c2b89f146ea9a629bde87558185`, so every release receipt
records that revision. `<repo-head>` is a clean clone at the branch head
carrying the fixes below (used for the fixed Arch package, the rebuilt
Flatpak and the current smoke scripts). The release adapter calls `docker`;
on the VM a shim runs rootless Podman. The AppImage producer ran inside an
Ubuntu 24.04 runner container (`linux-harness/appimage-build.sh`), whose
`podman` is a client of a temporary rootless Podman service, so its own
`verify-container.sh` smoke still runs in its own Fedora container.

Container images (all pinned by digest):

| Distro | Image |
|---|---|
| Ubuntu 24.04 | `docker.io/library/ubuntu@sha256:71ce974fca8456629225ce15108a7d8907a5a24da3afc1d45936d043dbf0d8eb` |
| Fedora 44 | `registry.fedoraproject.org/fedora@sha256:e47bc35e0f02d8b490f17c9a11dee69c87a393de8d4e5bc81a3fa04b7a7c7ab9` |
| Arch Linux ARM (2026-12-25) | `docker.io/menci/archlinuxarm@sha256:d37970b72b937a3444142825a6688e06d68ecbe075a873cc877869340049e3e8` |

## Artifacts

| Artifact | Bytes | SHA-256 |
|---|---|---|
| `metadesk-v0.1.0-qual.1-ubuntu24.04-arm64.deb` | 1,883,580 | `647f233077f7808bc7069e33b6f9ab94e17d2a02ff696064643aaa1f774bfc95` |
| `metadesk-manager-v0.1.0-qual.1-ubuntu24.04-arm64.deb` | 82,762 | `831b0307527d6474124776afddb8403a403f330cb6257af948f03974460145c1` |
| `metadesk-v0.1.0-qual.1-fedora44-aarch64.rpm` | 1,860,186 | `028c716c6628005534c916e95b06ae503557db099ee9b52c84eba6478cabb4e5` |
| `metadesk-0.1.0-archlinux-aarch64.tar.gz` (Arch-native release archive) | 2,378,515 | `e6953e486d0a33736dbafa3ce7d33e5dc1b4fb8ac0a11411d4a5b4cfd214f44b` |
| `metadesk-bin-0.1.0-1-aarch64.pkg.tar.xz` (fixed PKGBUILD) | 1,694,544 | `6aa83ccba538900f4ffb826b75805a03e60d34bacc40a19e00725f42ec28bca0` |
| `org.metadesk.Client-v0.1.0-qual.1-aarch64.flatpak` (base revision) | 5,042,448 | `1a28fc71f6e82c15eb88587ca5efab1253e7fb2bd983e759d3ebcc3064e10b0d` |
| `org.metadesk.Manager-v0.1.0-qual.1-aarch64.flatpak` (base revision) | 5,109,264 | `cb2f7c3eb285c04ca0a84dc01ab3c08c1b8ad9bf31ef5737ff40923eebdbce83` |
| `Metadesk-v0.1.0-qual.1-aarch64.AppImage` | 21,854,728 | `c509f9c949ca44be02405dda88ca29ee2e352d11a5393ad0eeb0c15eaa836602` |
| `linux.cdx.json` (= the SBOM run's `metadesk.cdx.json`) | 46,042 | `7bbd77c39d35e01480c32bb49801de3d6445fd36fc52174782f6630ddf1c574e` |
| `org.metadesk.Client-v0.1.0-qual.1-aarch64.flatpak` (rebuilt at `ddea34d`) | 5,043,744 | `88a6fa6d551589db3e1cbc7f6fa64b9292f0998456ff2234de4da99c2451a14c` |
| `org.metadesk.Manager-v0.1.0-qual.1-aarch64.flatpak` (rebuilt at `ddea34d`) | 5,102,528 | `970cc983a7f7a708ef7e7b06e4d5fde31c793897c669743b68a2cd61379f5fbf` |
| `linux-flatpak-fixed.cdx.json` (SBOM of the two rebuilt Flatpaks) | 13,678 | `5c5579f52bebab940e7a7331768d56d17b525a2ed9b6543e5a141d3c7936f03e` |

## Verdicts

| ID | Check | Verdict |
|---|---|---|
| L1 | deb build (`linux.sh build deb-ubuntu24.04`: lintian, release smoke) | PASS |
| L2 | deb in a clean Ubuntu 24.04 container: sanity, MCP stdio, smoke-audio, smoke-screenshot | PASS |
| L3 | RPM build (`linux.sh build rpm`: rpmlint, `rpm -V`, release smoke) | PASS (6 pre-existing rpmlint warnings) |
| L4 | RPM in a clean Fedora 44 container: sanity, MCP stdio, smoke-audio, smoke-screenshot | PASS |
| L5 | AUR package (`packaging/linux/aur/PKGBUILD`, makepkg) | FAIL, fixed (`5ffd2c7`, `02844db`), PASS |
| L6 | Arch package in a clean Arch Linux ARM container: sanity, MCP stdio, smoke-audio, smoke-screenshot | FAIL (exit 127), fixed, PASS |
| L7 | Flatpak Client and Manager (`linux.sh build flatpak` → `build-product.sh`, GNOME 51) | PASS |
| L8 | Flatpak terminal pane compiled in (libvterm, `-Dshell=enabled`) | PASS |
| L9 | Flatpak Opus playback dependency | FAIL, fixed (`1d5ebbe`), PASS on the rebuild |
| L10 | Flatpak document-portal FileChooser path (SaveFile download, OpenFile upload) | PASS (Client and Manager) |
| L11 | AppImage (`linux.sh build appimage` → `packaging/appimage`, `verify-container.sh`) | PASS |
| L12 | AppImage terminal pane and Opus | PASS |
| L13 | CycloneDX SBOM over the built artifacts (`assemble.py --sbom-only`, new) | PASS |
| L14 | `THIRD_PARTY_NOTICES.md` covers each artifact (ldd, package contents) | FAIL, fixed (`ddea34d`), PASS |
| L15 | Unit and Meson tests for the fixes (macOS build-agent, Linux) | PASS |
| L16 | Real compositor drag-and-drop, native paste into apps, live hardware | NOT RUN here (runbook below) |

## How the installed smokes run (L2, L4, L6)

`linux-harness/qual-container.sh DISTRO IMAGE PACKAGE_DIR <repo-head> OUT`
starts `podman run --rm --init --userns=keep-id --user 0:0 --device
/dev/dri/renderD128 --name md-72z1.37-smoke-DISTRO` with only the package
file, the harness and the repo's `packaging/smoke-audio.py`,
`packaging/smoke-screenshot.py` and `tests/account_startup_fixture.py` (the
stdlib test relay) mounted. Inside it:

1. **Clean install** with the distro's package manager only (`apt-get
   install ./pkg.deb`, `dnf install ./pkg.rpm` + `rpm -V metadesk`,
   `pacman -U` + `pacman -Qkk metadesk-bin`). Then, before any desktop
   package is added: `ldd` of host and client with no `not found`,
   `metadesk-host --version`, `metadesk-client --help`.
2. The desktop stack (sway, swaybg, xdg-desktop-portal(-wlr), PipeWire,
   WirePlumber, D-Bus, at-spi2-core, Mesa) is installed afterwards, so it
   cannot mask a missing package dependency.
3. Each phase runs as uid 1000 on a **fresh private desktop**
   (`linux-harness/desktop.sh`): `dbus-run-session`, headless Sway on GLES2
   with only the render node (xdpw 0.7.1 refuses ScreenCast on pixman, see
   `deploy/containers/reference/video-validation.md`), a 1310x1330 output with a
   random background and a one-second swaybar clock (xdpw 0.8 copies only on
   damage, so a static output never delivers a first frame), PipeWire +
   WirePlumber with a null sink `md-qual-sink`, and xdg-desktop-portal-wlr
   with `chooser_type=none` and `output_name=HEADLESS-1`. Readiness is a
   FIFO written by Sway's own `exec`, `gdbus wait` for each portal name and
   a bounded `pw-cli info 0` probe.
4. `linux-harness/installed_smoke.py stdio`: `metadesk-host --version`;
   `smoke-audio.py /usr/bin/metadesk-host`; `metadesk-host --mcp --no-input`
   initialize + tools/list without a policy; then with a private 0600
   policy `{"v":1,"enabled":["screenshot","audio-record"],"audio_source":"md-qual-sink"}`
   it waits for `host[mcp]: screenshot armed` and requires the feature tools.
5. `installed_smoke.py http` on a new desktop: a NIP-5F Unix-socket signer
   holding a random host key, the stdlib relay on loopback with the host's
   own pre-signed allowlist (kind 30000, `d=metadesk-allowlist`, agent + the
   `v1:screenshot` feature for a random client key; NIP-44 self-encrypted by
   `linux-harness/nostr_event.py`, which passes the BIP-340 and NIP-44 test
   vectors), `metadesk-host account add nip5f` / `account bind-role host`,
   then

   ```sh
   metadesk-host --mcp-http PORT --mcp-http-bind 127.0.0.1 --mcp-allow-host-list \
     --relay ws://127.0.0.1:RELAY --capability-policy POLICY --capture-unattended --no-input
   metadesk-host access features
   python3 smoke-screenshot.py /usr/bin/metadesk-host http://127.0.0.1:PORT/mcp CLIENT.key
   ```

   and SIGTERM; the host must exit 0.

Every wait has a deadline and follows a log line, reply or D-Bus name; none
is a sleep. `--mcp` and `--mcp-http` are mutually exclusive in the host, and
capture arms only on stdio or with management plus `--capture-unattended`,
hence two phases. xdg-document-portal logs `fuse: device /dev/fuse not
found` in these containers; uploads are covered by L10 instead.

## L1 — deb build: PASS

`linux.sh build deb-ubuntu24.04` from `<repo>`. Built
`metadesk_0.1.0~qual.1-1~ubuntu24.04_arm64.deb` and the Manager package.
`packaging/linux/debian/build-in-container.sh` runs `lintian --allow-root`
under `set -e`: exit 0, no tags. Release smoke lines from the log:

```
PASS: installed host encoded Ogg/Opus and exercised libswresample and SpeexDSP
ERROR: --fips-mode embedded requires a signer for Nostr session authorization
INFO: signer: NIP-55L D-Bus signer not available: no session bus (...)
```

(the last two are the expected refusals the adapter greps for), then the
Manager installs, `metadesk-manager --help` runs and its GSettings schema is
present. Receipts: revision `def9e57`, nostrc and nostrc_fipsnode
`e61df51`. Package payload: `metadesk-host`, `metadesk-client`,
`libmetadesk.so.0.1.0` (private, `/usr/lib/metadesk`), the user unit, man
pages, `metadesk-bundle.json`, `copyright` and the license files of
everything statically inside (nostrc, nostrc-fipsnode, fips, lwIP, Dear ImGui,
nsync) plus `THIRD_PARTY_NOTICES.md`. `Depends:` is generated by
`dpkg-shlibdeps` and names a package for every NEEDED soname.

## L2 — deb installed on Ubuntu 24.04: PASS

```sh
linux-harness/qual-container.sh ubuntu <ubuntu image> pkgs-deb <repo-head> out-deb
```

```
metadesk-host 0.1.0-qual.1                       (ldd host/client: 0 "not found")
PASS: installed host encoded Ogg/Opus and exercised libswresample and SpeexDSP
stdio without policy: {'name': 'metadesk', 'version': '0.1.0'} ['metadesk_find', 'metadesk_focused', 'metadesk_node', 'metadesk_subtree', 'metadesk_windows']
host[mcp]: screenshot armed; use access stop screenshot on this host's management endpoint or close stdio to stop
stdio with policy: ['metadesk_audio_record', 'metadesk_audio_record_get', 'metadesk_capability_cancel', 'metadesk_find', 'metadesk_focused', 'metadesk_node', 'metadesk_screenshot', 'metadesk_screenshot_get', 'metadesk_subtree', 'metadesk_windows']
host[mcp]: host allowlist loaded (v1): 2 member(s), 1 with agent (0 also input)
access features: [{"feature":"screenshot","armed":true,"operations":[],"state":"ready"}, ... all others "disabled"]
PASS: installed mcp-proxy returned a 5148592-byte PNG from the host
HTTP host exit 0
```

## L3 — RPM build: PASS

`linux.sh build rpm` from `<repo>` built
`metadesk-0.1.0~qual.1-1.fc44.aarch64.rpm`. `rpm -V` clean, the same
release smoke lines as L1. `rpmlint`: `4 packages and 0 specfiles checked;
0 errors, 6 warnings`. All six predate this work: `invalid-url` for Source0-2
(local tarballs), `incoherent-version-in-changelog` (the `~qual.1` test
tag), `files-duplicate` (the nostrc and nostrc-fipsnode LICENSE texts are
identical), `crypto-policy-non-compliance-openssl` (`SSL_CTX_set_cipher_list`
in `libmetadesk`).

## L4 — RPM installed on Fedora 44: PASS

```sh
linux-harness/qual-container.sh fedora <fedora image> pkgs-rpm <repo-head> out-rpm
```

```
rpm -V metadesk                                  (silent, exit 0)
metadesk-host 0.1.0-qual.1                       (ldd host/client: 0 "not found")
PASS: installed host encoded Ogg/Opus and exercised libswresample and SpeexDSP
stdio without policy: {'name': 'metadesk', 'version': '0.1.0'} ['metadesk_find', 'metadesk_focused', 'metadesk_node', 'metadesk_subtree', 'metadesk_windows']
host[mcp]: screenshot armed; ...
stdio with policy: ['metadesk_audio_record', 'metadesk_audio_record_get', 'metadesk_capability_cancel', 'metadesk_find', 'metadesk_focused', 'metadesk_node', 'metadesk_screenshot', 'metadesk_screenshot_get', 'metadesk_subtree', 'metadesk_windows']
host[mcp]: host allowlist loaded (v1): 2 member(s), 1 with agent (0 also input)
access features: screenshot armed:true state:ready
PASS: installed mcp-proxy returned a 5140968-byte PNG from the host
HTTP host exit 0
```

Fedora's sway carries a `cap_sys_nice` file capability that a rootless
container cannot grant (`execve` fails with EPERM); the harness runs a plain
copy from `/usr/local/bin` (sway loses only realtime scheduling).

## L5 — AUR package: FAIL, fixed, PASS

There is no release-adapter target for Arch, so the Arch-native archive was
made from the repo's own producers exactly as `packaging/linux/README.md`
describes (`linux-harness/arch-package.sh`, as root in the Arch container:
`build-nostrc.sh`, `static-json.py`, `build-fipsnode.sh`,
`build.sh native`, `produce.py native --fipsnode-revision`, `tar` of
`tree`), and `linux-harness/arch-makepkg.sh` ran `makepkg --verifysource`
and `makepkg --cleanbuild` as an unprivileged user on the PKGBUILD with
only the owner checksum filled in (`diff` shows that line alone).

First result: makepkg passed, but the package did not run (L6). Every
NEEDED soname of the shipped ELF files, from `readelf -d`:

```
ld-linux-aarch64.so.1 libatspi.so.0 libavcodec.so.63 libavutil.so.61 libbz2.so.1.0 libcjson.so.1
libcrypto.so.4 libc.so.6 libcurl.so.4 libdbus-1.so.3 libei.so.1 libgcc_s.so.1 libgio-2.0.so.0
libglib-2.0.so.0 libgobject-2.0.so.0 libjansson.so.4 libmetadesk.so.0 libm.so.6 libnsync.so.1
libogg.so.0 libopus.so.0 libpipewire-0.3.so.0 libpng16.so.16 libSDL2-2.0.so.0 libsecp256k1.so.6
libsecret-1.so.0 libsodium.so.26 libspeexdsp.so.1 libssl.so.4 libstdc++.so.6 libswresample.so.7
libsystemd.so.0 libudev.so.1 libuuid.so.1 libvterm.so.0 libwebsockets.so.21 libXau.so.6
libxcb.so.1 libxcb-xinput.so.0 libxkbcommon.so.0 libyaml-0.so.2 libyuv.so
```

`depends` lacked `nsync`, `libei`, `libxkbcommon` and `libyaml` outright,
and got `libsodium`, `glibc` and the GCC runtime only transitively. `libb2`
was listed but is not NEEDED (`--as-needed` drops it).

Fix (`5ffd2c7`): the missing packages are in `depends`, `libb2` is out,
and `package()` now calls `_needed_from_depends`, which refuses the build
when any NEEDED soname is neither inside the tree nor supplied by a package
that `depends` names or that provides a name in `depends` (resolved with
`ldconfig -p`, `pacman -Qo` and the local database's `%PROVIDES%`; makepkg
installs `depends` before `package()`). On the real Arch Linux ARM build the
gate then found three more (`02844db`):

```
metadesk: libpipewire-0.3.so.0 comes from libpipewire, which depends does not name
metadesk: libstdc++.so.6 comes from libstdc++, which depends does not name
metadesk: libgcc_s.so.1 comes from libgcc, which depends does not name
==> ERROR: A failure occurred in package().
```

With `libpipewire`, `libstdc++` and `libgcc` added (`pipewire` stays: it is
the daemon capture and playback talk to), `makepkg --verifysource` and
`--cleanbuild` pass. Negative control in the same container, the same
PKGBUILD with `nsync` deleted from `depends`:

```
metadesk: libnsync.so.1 comes from nsync, which depends does not name
==> ERROR: A failure occurred in package().
negative-control-refused
```

namcap (logged, not a verdict): `W: Reference to x86_64 should be changed
to $CARCH` for the PKGBUILD; for the package, `lacks FULL RELRO` on host,
client and `libmetadesk`, and "uninstalled dependency" for every library
including `libc.so.6`. With all dependencies installed in that container,
namcap's library lookup is evidently broken there, so its dependency
output is not evidence either way.

## L6 — Arch package installed on Arch Linux ARM: FAIL, fixed, PASS

Before the fix (`pacman -U` of the first package, clean container):

```
/out/ldd-host.txt:	libnsync.so.1 => not found
/out/ldd-host.txt:	libei.so.1 => not found
/out/ldd-host.txt:	libxkbcommon.so.0 => not found
/out/ldd-host.txt:	libyaml-0.so.2 => not found
metadesk-host: error while loading shared libraries: libnsync.so.1: cannot open shared object file
exit=127
```

After the fix (`linux-harness/qual-container.sh arch <arch image> pkgs-arch <repo-head> out-arch`):

```
metadesk-bin: 33 total files, 0 altered files
metadesk-host 0.1.0-qual.1                       (ldd host/client: 0 "not found")
PASS: installed host encoded Ogg/Opus and exercised libswresample and SpeexDSP
stdio without policy: ... ['metadesk_find', 'metadesk_focused', 'metadesk_node', 'metadesk_subtree', 'metadesk_windows']
host[mcp]: screenshot armed; ...
stdio with policy: ['metadesk_audio_record', 'metadesk_audio_record_get', 'metadesk_capability_cancel', 'metadesk_find', 'metadesk_focused', 'metadesk_node', 'metadesk_screenshot', 'metadesk_screenshot_get', 'metadesk_subtree', 'metadesk_windows']
host[mcp]: host allowlist loaded (v1): 2 member(s), 1 with agent (0 also input)
access features: screenshot armed:true state:ready
PASS: installed mcp-proxy returned a 5160029-byte PNG from the host
HTTP host exit 0
```

pacman 7 needs `--disable-sandbox` in a rootless container (its Landlock
download sandbox fails there), and Arch's sway has the same file
capability as Fedora's.

## L7 — Flatpak build: PASS

`flatpak --user` installed `org.gnome.Platform//51` and `org.gnome.Sdk//51`
from Flathub (left installed, as allowed). `linux.sh build flatpak` from
`<repo>`: both apps built with `packaging/flatpak/build.sh` →
`build-product.sh`, `appstreamcli validate --no-net` passed for both
metainfo files, the Manager's bundled client ran `--help`, `reject_codecs`
passed on each deployed tree, the fipsnode revision file matched
`e61df51`, and inside each sandbox:

```
PASS: exact minimal codec/parser inventory; LGPL-2.1-or-later
PASS: packaged metadesk H.264 -> 16x16 RGBA frame
```

(`verify-codecs`: `h264` decoder and parser, `h264_amf`, `h264_nvenc`,
`h264_vaapi` encoders; FFmpeg configured `--disable-gpl --disable-nonfree
--disable-version3`.)

## L8 — Flatpak terminal pane: PASS

`build-product.sh` configures `-Dshell=enabled` (asserted by
`packaging/appimage/tests/test_packaging.py`). In both installed apps
(`flatpak run --command=sh org.metadesk.{Client,Manager} -c "ldd /app/bin/metadesk-client.bin"`):

```
libvterm.so.0 => /app/lib/libvterm.so.0
```

`/app/lib/libvterm.so.0.0.0` is the pinned 0.3.3 module and its license is
in `/app/share/licenses/libvterm`. The client binary contains the pane's
strings (`strings -a metadesk-client.bin`: `Host terminal` ×2, `Input backlog
full; some keystrokes were dropped` ×1), which exist only when
`MD_HAVE_VIEWER_TERMINAL` compiles `terminal_view.cpp` in.

## L9 — Flatpak Opus: FAIL, fixed, PASS on the rebuild

Before the fix, in both apps:

```
libopus.so.0 => /usr/lib/aarch64-linux-gnu/libopus.so.0     (the GNOME 51 runtime's)
<deployed>/files/lib64: libopus.so libopus.so.0 libopus.so.0.11.1 pkgconfig cmake
```

The `opus` module was the only CMake module in
`packaging/flatpak/modules.json` without `-DCMAKE_INSTALL_LIBDIR=lib`, so
GNUInstallDirs put the reviewed Opus 1.6.1 in `/app/lib64`, which the
Flatpak loader never searches. Playback worked, but on the runtime's Opus,
while the notices and the SBOM listed the bundled pin (the SBOM even
recorded `lib64/libopus.so.0.11.1`). Fix `1d5ebbe` adds the option, and
`test_cmake_modules_install_on_the_loader_path` requires it on every CMake
module (it fails on the old file, naming `opus`).

Rebuilt with the same release adapter from `<repo-head>` at `ddea34d`
(receipts record that revision; the user installs of the first build were
removed first, because `build.sh` refuses to replace them). Both apps passed
the same release checks as L7, and:

```
org.metadesk.Client  (commit e32583f2df53): libopus.so.0 => /app/lib/libopus.so.0, libvterm.so.0 => /app/lib/libvterm.so.0
org.metadesk.Manager (commit 0ffa286b46fe): libopus.so.0 => /app/lib/libopus.so.0, libvterm.so.0 => /app/lib/libvterm.so.0
<deployed>/files/lib64: absent
```

The portal check (L10) passed again on the rebuilt Client. Its SBOM
(`assemble.py --sbom-only` from `<repo-head>`, cells `flatpak-Client/aarch64
flatpak-Manager/aarch64`, revision `ddea34d`) records
`lib/libopus.so.0.11.1`; it is committed as `linux-flatpak-fixed.cdx.json`.
The base-revision SBOM (`linux.cdx.json`) still lists `lib64/libopus.so.0.11.1`
for the first build, which is what that build shipped.

## L10 — Flatpak document-portal FileChooser: PASS

md-72z1.38's upload picker is not merged, so this checks the existing
document-portal path the viewer uses for downloads
(`src/client/file_picker_linux.c`: `SaveFile` with `handle_token` and
`current_name`, a Response on the predicted request path, one `file://`
URI) and the `OpenFile` read that an upload needs, through the real
`xdg-desktop-portal` and `xdg-document-portal` against the installed apps:

```sh
linux-harness/portal-check.sh org.metadesk.Client portal-client
linux-harness/portal-check.sh org.metadesk.Manager portal-manager
```

The script enters Podman's rootless user namespace and its own mount
namespace, mounts a tmpfs over `/run/user` (so the private session gets the
standard `/run/user/UID` runtime path that document paths and Flatpak's
sandbox assume, without touching the live session's), starts
`dbus-run-session`, a scripted `org.freedesktop.impl.portal.FileChooser`
backend (`portal_backend.py`; it stands in for the user's choice only) and
the system `xdg-desktop-portal`, which D-Bus-activates the document portal
and permission store. `portal_client.py` runs inside the sandbox with the
runtime's `python3`. Client result:

```
(<uint32 3>,)                                     FileChooser portal version
PORTAL {"app": "org.metadesk.Client", "save_path": "/run/user/0/doc/25405b47/qual-download.txt",
        "open_read": "upload payload 940201356475f22c\n", "open_path": "/run/user/0/doc/db565ad8/upload.txt",
        "host_path_readable": false, "host_path_error": "No such file or directory"}
host file the backend chose for SaveFile: saved by sandbox 63aba817313a377c
PASS: SaveFile and OpenFile go through the document portal into the installed sandbox
```

The Manager gave the same result (`/run/user/0/doc/db50d20c/...`). The
bytes written through the sandbox's document path landed in the host file
the dialog chose; the file opened for upload was readable through its
document path and not through its host path.

## L11 — AppImage: PASS

`linux-harness/appimage-build.sh <repo> <work>/rt-appimage2 <ubuntu image>`
runs `linux.sh build appimage` in the Ubuntu 24.04 runner container with
`packaging/linux/debian/build-packages.txt` plus the adapter's AppImage tools
installed and deb-src enabled (as `install_tools` does on a runner). The
adapter built the minimal LGPL FFmpeg (`container` profile), nostrc, the
fipsnode and the client with `build-product.sh`, assembled the AppDir with
`packaging/appimage/assemble.py` (which refuses a closure without libopus
or libvterm), ran `reject_codecs`, checked the fipsnode revision in
`bundle.json`, wrote the source offers (`source_offers.py`: 80 Ubuntu source
packages, 94 binary-package copyright sets plus `common-licenses`, and the
type2 runtime, libfuse, squashfuse and musl sources with the mimalloc, zlib
and zstd licenses) and `make-image.sh` produced the Type 2 image. Its own clean
different-distro smoke, `packaging/appimage/verify-container.sh` in the
pinned Fedora 44 image (`--network=none --read-only --cap-drop=ALL`):

```
Usage: /tmp/squashfs-root/usr/bin/metadesk-client [--host ADDRESS] --npub IDENTITY [OPTIONS]
INFO: fips-embed: embedded FIPS node running as npub1y4tdjhe...
License: LGPL version 2.1 or later
encoder: h264_amf / encoder: h264_nvenc / encoder: h264_vaapi / decoder: h264 / parser: h264
PASS: exact minimal codec/parser inventory; LGPL-2.1-or-later
PASS: packaged metadesk H.264 -> 16x16 RGBA frame
PRETTY_NAME="Fedora Linux 44 (Container Image)"
ldd (GNU libc) 2.43
```

Receipt: `appimage` / `aarch64`, revision `def9e57`, nostrc `e61df51`,
unsigned. (A first run built the same image but stopped at that smoke: the
harness's Podman shim passed a literal `$@`. Only the harness changed; the
numbers above are from the clean second run.)

## L12 — AppImage terminal pane and Opus: PASS

After `--appimage-extract`:

```
readelf -d usr/bin/metadesk-client: NEEDED libopus.so.0, NEEDED libvterm.so.0
LD_LIBRARY_PATH=usr/lib ldd: libopus.so.0 => squashfs-root/usr/lib/libopus.so.0
                             libvterm.so.0 => squashfs-root/usr/lib/libvterm.so.0
strings: "Host terminal" x2, "Input backlog full; some keystrokes were dropped" x1
```

`AppRun` puts `usr/lib` first on `LD_LIBRARY_PATH`, so the bundled copies
(Ubuntu's `libopus0` and `libvterm0`) are the ones loaded.
`bundle.json` lists exactly the 105 files in `usr/lib`.

## L13 — CycloneDX SBOM: PASS

`packaging/release/assemble.py` only assembles the complete release matrix
(21 cells), so commit `a1bd099` adds `assemble.py --sbom-only PACKAGES
NEW_OUTPUT`. It runs every receipt through the same checks as a release
(same revision and nostrc pin, matrix cell at most once, FFmpeg source
receipt with the producer's pin and runtime codec verification, reviewed
source offers), allows missing cells, writes `metadesk.cdx.json`
(CycloneDX 1.6), `build-manifest.json` and `SHA256SUMS`, and marks the BOM
`org.metadesk:release-matrix=partial` with the measured cells. It produces
no notes, cask, installer or source archive. Run from a clean `<repo>`
clone with only the new `assemble.py` copied in (so `git rev-parse HEAD` is
the receipts' revision):

```sh
TAG=v0.1.0-qual.1 NOSTRC_REVISION=e61df5198abef58f079a22ff1e1b5b9971879eee \
  python3 -B packaging/release/assemble.py --sbom-only ../sbom-pkgs ../sbom
```

Exit 0. Over the six base-revision receipts (deb, Manager deb, RPM,
Flatpak Client and Manager, AppImage):

```
CycloneDX 1.6
org.metadesk:git-revision=def9e57342949c2b89f146ea9a629bde87558185
org.metadesk:measured-cells=appimage/aarch64 deb-ubuntu24.04/aarch64 deb-ubuntu24.04-manager/aarch64 flatpak-Client/aarch64 flatpak-Manager/aarch64 rpm/aarch64
org.metadesk:release-matrix=partial
Metadesk-v0.1.0-qual.1-aarch64.AppImage: 106 components     (105 usr/lib files + FFmpeg)
org.metadesk.Client-v0.1.0-qual.1-aarch64.flatpak: 18 components
org.metadesk.Manager-v0.1.0-qual.1-aarch64.flatpak: 18 components
deb, Manager deb, RPM: 0 components each; nostrc, Dear ImGui
```

It is committed here as `linux.cdx.json`. The output directory also holds
`build-manifest.json`, the FFmpeg source archives of the AppImage and both
Flatpaks, the AppImage closure source tar (334 MB) and `SHA256SUMS`, whose
asset hashes match the table above. `source_offers.verify` accepted the
AppImage closure and both Flatpak library sets against their reviewed
routes.

Native packages carry no private libraries (the SBOM lists the package
itself; its system dependencies are the package manager's), the Flatpaks
list every `/app` DSO with its SHA-256 and the FFmpeg component with
encoders and source hash. The Arch package is not a release-matrix cell and
has no release receipt, so it is not in the SBOM.

## L14 — `THIRD_PARTY_NOTICES.md` coverage: FAIL, fixed, PASS

Compared against each artifact:

* **deb, RPM, Arch** (`readelf -d` NEEDED of every ELF file, list above,
  and `dpkg-deb -c` / `rpm -qlp` / `tar -t`): the private payload is
  Metadesk itself plus the statically linked nostrc, nostrc-fipsnode with
  lwIP and the fips port, and Dear ImGui, all with rows and shipped license
  files. Of the system libraries, `libsecret`, `libxkbcommon`, `libxcb`,
  `libxcb-xinput` and `libXau` appeared nowhere in the notices, `libei`
  only in the license table, and `bzip2` only as an MSI closure row,
  although `metadesk-host` links `libbz2` on Linux (OpenH264 fetch). The
  Manager deb adds GTK4, libadwaita, GdkPixbuf, libqrencode and ZBar, which
  have rows.
* **Flatpaks**: every `/app` DSO (`lib/libopus` after the fix, `libnsync`,
  `libnsync_cpp`, `libsodium`, `libb2`, `libvterm`, `libcjson`,
  `libavcodec`, `libavutil`, `libwebsockets`, `libsecp256k1`, `libjansson`,
  `libSDL2`, `libyuv`, `libnostr-json`, `libyaml`, and `libmetadesk`) is a
  `modules.json` module with a generated notices row; everything else
  resolves from the GNOME 51 runtime (`R`).
* **AppImage**: the 105 `usr/lib` files are exactly `bundle.json`'s
  `libraries`; each Ubuntu one is covered by its source package and
  copyright set in the `.closure` attachment, which `source_offers.verify`
  checked during L13, and `usr/share/licenses` carries the Ubuntu copyright
  files, the FFmpeg LGPL text, the runtime's licenses and Metadesk's. That
  is the AppImage route `THIRD_PARTY_NOTICES.md` describes ("measured at
  build time from Ubuntu packages and recorded ... in its `bundle.json` and
  source attachment").

Fix `ddea34d`: matrix rows for libsecret; libei, libxkbcommon, libxcb,
libxcb-xinput and libXau; and bzip2 (`OS` on macOS, `B` in the MSI, `S`
native, `base` container, `R` Flatpak); license rows for libsecret
(LGPL-2.1-or-later), libxkbcommon (MIT), libxcb/libxcb-xinput/libXau (MIT)
and bzip2 on Linux and macOS (bzip2-1.0.6).
`test_matrix_covers_native_linux_link_closure` maps every measured NEEDED
soname to a matrix row with an `S` or `P` native cell and requires the
license rows; it fails on the old file (six missing rows). `python3
packaging/release/notices.py --check` exits 0 (the generated section is
unchanged). The deb, RPM, Arch package, AppImage and base-revision Flatpaks were
built before this fix and ship the old `THIRD_PARTY_NOTICES.md`; the
Flatpaks rebuilt at `ddea34d` ship the corrected file.

## L15 — tests: PASS

| Platform | Command | Result |
|---|---|---|
| macOS (build-agent, normal build) | `meson setup build-agent -Dnostrc_root=… -Dnostrc_build_dir=… -Dsigner_nip5f=true && ninja -C build-agent -j4 && meson test -C build-agent --num-processes 4` | 135 OK, 0 fail, 4 skipped |
| macOS | `python3 -B -m unittest discover -s packaging/release` | OK (1 skipped) |
| macOS | `python3 -B packaging/linux/tests/test_safety.py` | 13 OK (1 skipped: needs Linux readelf) |
| macOS | `python3 -B packaging/appimage/tests/test_packaging.py` | 9 OK |
| macOS | `python3 -B packaging/test-smoke-screenshot.py -v` | 4 OK |
| Linux VM (Ubuntu 24.04, Python 3.12, `<repo-head>`) | `python3 -B packaging/linux/tests/test_safety.py` | 13 OK, none skipped (the ELF consumer fixture runs) |
| Linux VM | `python3 -B packaging/appimage/tests/test_packaging.py` | 9 OK |
| Linux VM | `cd packaging/release && python3 -B -m unittest discover` | 30 OK |
| Linux VM | `python3 -B packaging/test-smoke-screenshot.py`, `packaging/test-smoke-audio.py` | 4 OK, 3 OK |

The full Meson suite was not run on the VM host: it lacks the build
dependencies and system package installs are not allowed there. The four
release builds compiled the tree with Meson inside their containers.

`Linux packaging safety` (`packaging/linux/tests/test_safety.py`) was not
run by Meson or CI before; it is now a Meson test, so the AUR gate's tests
run with the suite.

## Fixes on this branch

| Commit | Change | Tests |
|---|---|---|
| `a1bd099` | `assemble.py --sbom-only`: CycloneDX SBOM over a measured part of the matrix | `test_sbom_only_measured_subset`, `test_sbom_only_keeps_per_asset_gates` |
| `0b5ef64` | `smoke-screenshot.py` waits `retry_after_ms` (bounded by its 5 s deadline) between `metadesk_screenshot_get` polls instead of polling hot | `test_collects_pending_handle_once_ready` (waits `[0.1, 0.25]`), `test_pending_past_deadline_fails` |
| `5ffd2c7` | PKGBUILD `depends` names every NEEDED provider; `package()` refuses a tree that needs anything else; packaging safety tests run under Meson | `test_aur_depends_cover_needed_sonames`, `test_aur_depends_gate_names_missing_package`, `test_aur_depends_gate_rejects_unresolved_soname` |
| `02844db` | PKGBUILD names the split `libpipewire`, `libgcc`, `libstdc++` | the same, plus the real makepkg run and negative control (L5) |
| `1d5ebbe` | Flatpak `opus` module installs into `/app/lib` | `test_cmake_modules_install_on_the_loader_path` |
| `ddea34d` | Notices name libsecret, libei, libxkbcommon, libxcb, libxcb-xinput, libXau, bzip2 on Linux | `test_matrix_covers_native_linux_link_closure` |
| `a835b7e` | `packaging/README.md`, `packaging/linux/README.md` and `VALIDATION.md`: Arch status and the depends rule | (documentation) |

## Runbook: Linux checks that need a real session or hardware (L16)

None of these can be proven headlessly here; each needs a person at a real
GNOME or KDE Wayland session (not the shared VM's) with the installed
artifact.

1. **Compositor drag-and-drop into the viewer** (deb, RPM, Arch, Flatpak,
   AppImage): drag a file from Nautilus/Dolphin onto the viewer window
   connected to a host with `files-write` granted. Expect the upload to
   start, the Files status row to show it, and the file to appear in the
   host's root. In the Flatpak, confirm the dropped file arrives through the
   document portal (`/run/user/UID/doc/...`), not a host path.
2. **Native paste into applications**: copy a file on the host desktop,
   paste in the viewer and vice versa; then copy text and an image in a
   native app with clipboard sync `--clipboard both`; paste into gedit /
   LibreOffice / Nautilus on the other side. Check the paste lands as the
   right MIME type, and that nothing crosses without the clipboard grant.
3. **Portal pickers with a real dialog**: Save (download) from the viewer
   and, once md-72z1.38 is merged, Upload, choosing files in GTK's and
   KDE's FileChooser dialogs (L10 used a scripted backend). Cancel must
   leave no partial file.
4. **Viewer terminal pane, interactive**: open the Host terminal pane in
   the Flatpak, the AppImage and a native package against a host with the
   `shell` feature granted; type, resize, paste a large block (expect the
   "Input backlog full" notice rather than a hang), close the pane, check
   the host PTY exits.
5. **Real audio devices**: `metadesk_audio_record` and live audio against a
   real PipeWire sink and USB headset, and Opus playback in the viewer on
   speakers; unplug the device mid-capture and change the default sink.
6. **ScreenCast portal on GNOME/KDE**: the screenshot feature through the
   real `xdg-desktop-portal-gnome` / `-kde` with its consent dialog
   (persisted restore token, revoke in Settings, multi-monitor and a
   fractional-scale output); here only xdpw on headless Sway was used.
7. **libei input on a real compositor**: remote input through the
   RemoteDesktop portal (GNOME 45+, KDE 6) with the `input` grant, and its
   refusal without the grant.
8. **Physical latency and large displays**: the cross-platform hardware
   items of the macOS slice's runbook (H1 click-to-flash latency, H2 6K/8K
   oversized-region screenshot, H3 native file paste between two machines,
   H4 installed GUI-to-GUI Send/Receive) with a Linux host and a Linux
   viewer.

## Follow-ups (not fixed here)

* namcap: `x86_64` literal in the PKGBUILD (`$CARCH` suggested) and
  `lacks FULL RELRO` on host, client and `libmetadesk` in the Arch-native
  tree (`build.sh native` link flags); namcap's dependency lookup did not
  work in the Arch Linux ARM container.
* rpmlint's six pre-existing warnings (L3).
* The native Arch archive has no release-adapter target, release receipt or
  SBOM cell; `packaging/linux/README.md` describes the manual steps
  `arch-package.sh` follows.
* The Flatpak release gate hashes every `*.so*` under `/app` but does not
  check what the loader resolves, which is how L9 went unnoticed; an
  `ldd`-inside-the-sandbox comparison would catch it.

## Harness

`linux-harness/` holds every script used above (POSIX sh and Python
standard library; `portal_*` use the runtime's PyGObject): `qual-container.sh`,
`desktop.sh`, `installed_smoke.py`, `nostr_event.py`, `arch-package.sh`,
`arch-makepkg.sh`, `appimage-build.sh`, `portal-check.sh`,
`portal_backend.py`, `portal_client.py`.
