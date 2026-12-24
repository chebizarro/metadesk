# metadesk <VERSION> — <DATE>

> Release editor: replace every `<PLACEHOLDER>`; do not publish this template
> with missing source links or an unclassified dependency. Produce one codec
> statement per artifact; do not describe a distro's system FFmpeg as our build.

## What changed in v0.1.0-alpha.6

- **Viewer:** Mouse buttons and keys now support press, hold and release
  (`input_edges`), so you can drag, drag-select and hold a key to repeat it.
  The full US key map includes the hyphen. The viewer opens fitted to the
  display's usable work area. Update both ends for press/hold/release.
- **First connection to an attended host:** An updated host sends a signed
  `session_pending` notice while approval or capture setup is in progress.
  An updated viewer shows “Waiting for approval on the host (or for capture
  to become ready)” instead of giving up at the initial deadline. Consent
  timeout or cancellation, an unusable portal grant and capture failing to
  deliver its first frame are reported separately.
- **Windows:** Relay TLS uses the packaged CA bundle, not the Windows
  certificate store. The corrected FFmpeg runtime supports low-latency
  Media Foundation H.264. If the host cannot deliver its first frame, it
  reports the failure and stays available for another connection. The native
  ARM64 MSI includes the NIP-46 remote signer and embedded FIPS node. MSI
  versions sort by release tag, and older versions cannot replace newer ones.
- **GNOME:** Portal logs explain why a screen-share or remote-control grant
  could not be used. Agent click-by-ID can activate eligible GTK3 and GTK4
  controls: on X11 the host verifies the hit; on Wayland it activates the
  accessibility control directly without sending pointer input. Wayland
  replies report `occlusion-unverified`, and the post-action reply includes
  the updated state when a change is observed.
- **Agent sessions:** On GNOME the host enables desktop accessibility as
  needed and restores the previous setting afterward, including recovery on
  restart after a crash. Video-only sessions leave it alone.
  `--no-enable-accessibility` leaves the setting under your control.
  For MCP HTTP, authorized requests and open event streams hold a lease;
  health checks and rejected requests do not. Unmanaged Unix hosts can
  reclaim verified stale management sockets without replacing live listeners.
- **Accounts and Manager:** Saved NIP-46 pairings can be restored with
  more specific diagnostics, including reconnecting after a bunker restart.
  Pair a remote signer in either Manager or with `metadesk-host account pair`.
  GTK and macOS Managers can check relay reachability and show advertised
  relay information. Update the Manager and viewer together for managed
  launch protocol v5.
- **Reliability:** A large frame still making progress no longer trips the
  silence watchdog. Busy relay inboxes make room for session traffic and
  embedded FIPS shutdown is bounded. The viewer can receive the host reply
  even when its inbox relays differ from the host's relay. Embedded FIPS holds early traversal
  offers until peer admission and tries private addresses for peers sharing
  a public address. The release pins nostrc at
  `e61df5198abef58f079a22ff1e1b5b9971879eee`.
- **Linux packages:** Ubuntu and Debian can install the native Manager with
  `install.sh --manager`. Native .deb/.rpm builds support local D-Bus signers
  (NIP-55L). The AppImage and Flatpaks do not contain the host; the Flatpak
  Manager does not display or scan pairing QR codes. Fedora uses the Flatpak
  for the Manager. The release assembly also generates an Apple silicon
  Homebrew cask; the owner still needs to create and publish the tap.

## Verified by hand, December 21–23

The release owner tested these paths on the release candidates:

- Windows ARM64 host with GNOME viewer, and GNOME hosts on X11 and Wayland
  with Windows ARM64 viewer: video, clicks, drag, drag-select, typing and
  key repeat. The owner also confirmed GNOME saved-permission reuse.
- The installed Windows ARM64 MSI ran as both host and viewer over the mesh
  with a GNOME peer. On Windows ARM64, the installer checks separately
  covered install, uninstall, upgrade and rejection of an older version.
- Agent click-by-ID on Windows and on GNOME X11 and Wayland, with GTK3 and
  GTK4 on GNOME and desktop accessibility initially off.
- With the default viewer timeout, the owner answered the GNOME Wayland
  share prompt after about 42 seconds; the viewer showed it was waiting
  and then streamed.
- On December 23 at `0038113`, one full attended session ran over the
  public internet between two separate home/office networks. An Ubuntu 24.04
  arm64 host (NVIDIA DGX Spark, GNOME) captured a 1024×768 screen through the
  portal and encoded with hardware H.264 (`h264_nvenc`); the viewer was an
  Apple silicon Mac. Both ends used embedded mesh nodes and explicitly set
  `--fips-stun stun:HOST:PORT`. The project's rendezvous relay provided
  discovery; the pinned TLS 1.3 stream took a direct mesh path with no
  relay in the media path. About 650 frames were sent, all decoded and
  displayed, and pointer and keyboard input were delivered.

## Covered by automated checks

Release fixtures check the download matrix, checksums, source offers,
generated notes and cask, MSI version and package authoring, and signer and
embedded mesh producer settings. Product tests cover input events, delayed
consent, accessibility lease and action reply behavior. Earlier in the round,
hosted Linux and macOS CI and Windows ARM64 compile passed at `73302cc`;
the release dry run at `68233d0` built and assembled the Linux and macOS matrix
with package smokes, without publishing. These checks are not a desktop
acceptance run or a rebuild of those artifacts at the final candidate.
At `0038113`, hosted Linux and Windows ARM64 compile passed; the hosted
macOS run failed its private-relay routed bridge test. Local split runs
passed 121 tests with two skipped.

## Known issues and what was not verified

- **GNOME consent:** The portal's share-prompt answer sometimes does not
  reach the host (seen three times; intermittent, cause unknown, md-h8in).
  Restart the host and answer the prompt again.
- **GNOME agent clicks:** Wayland cannot verify that the target is uncovered.
  GNOME persists the desktop accessibility setting while the host's lease
  is active, until the host restores it. Already-running Chromium or Electron
  apps may need a restart to appear in the tree. Qt, Chromium and Electron
  were not runtime-tested.
- **Windows MSI:** Unsigned and built natively, not by the hosted release
  workflow. Only ARM64 was built and tested; there is no qualified x64 package.
  The installer adds no firewall rule. Mesh sessions do not need an inbound
  Windows TCP rule; direct-IP hosting may require a manual inbound allowance.
  Start-menu shortcuts pass no transport options and do not select mesh.
  A non-elevated install with UAC enabled and a live winget install have
  not been verified.
- **Accounts:** Directly entered keys are not restored after restart; saved
  NIP-46 pairings are. Remote signers requiring web-page approval
  (`auth_url`) cannot yet be paired.
- **Linux encoding:** If neither a suitable hardware encoder nor the optional
  OpenH264 runtime is available, the host can try libx264 only if its FFmpeg
  provides it. Bundled minimal LGPL FFmpeg does not include libx264; native
  .deb/.rpm packages use the distribution's FFmpeg and its licensing.
- **macOS:** The internet session above was the only hands-on run of the
  viewer this round. The macOS host was not hand-tested. Local automated
  tests passed; hosted macOS runners were mostly unavailable for later
  verification. Apple silicon apps are ad-hoc signed, not Developer ID
  signed or notarized (md-wdi3). There is no Intel Mac package.
- **Network quality:** The internet session was usable, but the owner saw
  jittery, heavily pixelated video and jerky pointer movement. Measured
  round-trip times were 50–500 ms (typically 150–300 ms). This release
  has not been tuned for internet links (md-dnx1).
- **Networks and artifacts:** Embedded mode has no default STUN server;
  for rendezvous both ends must pass `--fips-stun stun:HOST:PORT`. A host
  behind two layers of NAT (for example, a NATed VM on a machine behind
  a router) accepted the session over Nostr, but the mesh connect timed
  out. Traversal also failed between two machines behind different NATs
  on the same private LAN. The Windows embedded node has no relay
  rendezvous and needs static peer addresses; Windows was not tested
  across networks. When no path is found, only a connection timeout is
  reported (md-yxlk). Flatpak, AppImage, RPM and DEB were not rebuilt at
  the final candidate and hand-tested this round.
- **Not included:** Agent application launch (md-uf86).

## Install

On Linux, or a Mac with Apple silicon:

```sh
<INSTALL_COMMAND>
```

It picks the right package below and checks it against `SHA256SUMS`. Add
`-s -- --help` after `sh` for the options, such as installing without root.

On Windows 11 ARM64, use the separately built MSI if provided by the release
owner. To use the included mesh node, run the installed host and viewer with
`--fips-mode embedded` and an explicit FIPS configuration file with static
peer addresses. The Windows embedded node does not support relay rendezvous.
On platforms that use relay rendezvous, set `--fips-stun stun:HOST:PORT` on
both ends and configure a shared rendezvous relay. A host account is still
required; the installer does not provision one.

## Downloads and provenance

- <ARTIFACT_OS_ARCH_URL_AND_SHA256>
- metadesk revision: <COMMIT>; nostrc revision: <COMMIT>
- Package and library inventories, source pins and build evidence: <SBOM_AND_MANIFEST_URL>
- Build/configure logs, toolchain and FFmpeg patches: <REPRODUCIBILITY_URL>

## License and codecs

metadesk is MIT licensed, Copyright (c) 2026 Chris Daley (project started
2026-04-13). [Project license](../LICENSE); [third-party notices](../THIRD_PARTY_NOTICES.md).
Dependencies retain their own licenses. Include these files and the upstream
license/NOTICE texts in every artifact's licensing information.

**Bundled AppImage, DMG and Flatpak builds:** see the codec policy for each
artifact above. These use minimal LGPL FFmpeg, not a distro codec build.
No GPL codecs, libx264, libx265 or libopenh264 are included in that codec
payload. The codec inventory does not measure hardware encoding availability.

**Optional software fallback:** metadesk loads Cisco's prebuilt OpenH264
binary at runtime, downloaded **separately from Cisco to the user's device**;
OpenH264 is never bundled in our artifacts. Its source code is BSD licensed;
Cisco's conditional binary/patent terms are separate from the source license.
These release smokes do not qualify Cisco runtime acquisition or fallback.
See the [Cisco binary license](https://www.openh264.org/BINARY_LICENSE.txt).

**Native .deb/.rpm/AUR packages:** link system libavcodec/libavutil. The distro's
configuration and licensing apply, including libx264 only if supplied by that
distro. libx264 is otherwise only an optional source-build feature, not a
bundled-release fallback.

H.264 patents may impose obligations depending on jurisdiction and use.
Hardware encoding and open-source copyright licenses do not by themselves
establish patent clearance. Cisco's terms have conditions and limits. This
release note is not legal advice.

## Copyleft corresponding source and replacement

The **exact corresponding source** for each bundled FFmpeg build is attached
alongside its binary download. Each archive includes the upstream source
archive, any applied patches, the build recipe, full configure arguments,
license notices and codec inventory.

<FFMPEG_SOURCE_TABLE>

FFmpeg and the AppImage Ubuntu closure libraries are dynamically linked.
Users may replace the shared libraries with
compatible modified versions; replacement and local macOS re-signing
instructions (including AppImage extraction and Flatpak local rebuild):
<REPLACEMENT_INSTRUCTIONS_URL>. No restriction on reverse
engineering for debugging these modifications is imposed. If any LGPL
component is linked statically, provide relinkable application objects and
instructions at <RELINK_OBJECTS_URL_OR_NOT_APPLICABLE>.

Other redistributed copyleft components (including the AppImage runtime’s
static libfuse and any Ubuntu closure libraries): <COMPONENT_SOURCE_LINKS_AND_LICENSE_TEXT_LOCATIONS>.
Native distro packages use the distro's corresponding-source mechanisms:
<DISTRO_COPYRIGHT_AND_SOURCE_INSTRUCTIONS>.

The codec inventory in each source attachment is for that specific build.
