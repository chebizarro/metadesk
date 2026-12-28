# Homebrew cask — Apple-silicon prerelease

The tap is planned, not published by this repository. Once the owner has
published both the prerelease and the tap:

```sh
brew install --cask chebizarro/metadesk/metadesk
```

This installs both apps (normally in Applications) and links
`metadesk-host` and `metadesk-client` into Homebrew's bin directory. It
requires Apple silicon and macOS 13 or newer for the payload; Homebrew's own
[support tiers](https://docs.brew.sh/Support-Tiers) are separate. The qualified
install name [trusts this cask](https://docs.brew.sh/Tap-Trust), not all code in
the tap. It does not grant trust in macOS.

## First launch and updates

Without Developer ID/notarization credentials the release DMG is unsigned
and its apps are ad-hoc signed. The cask leaves quarantine intact. Gatekeeper
can block each quarantined app on first launch. Verify the source and checksum,
then, if you trust it, try opening each app you intend to run from Finder and
follow Apple's [Privacy & Security → Open Anyway](https://support.apple.com/en-us/102445)
instructions, if offered. Managed policy may disallow the exception. Current
Homebrew no longer supports `--no-quarantine`; the cask neither strips
quarantine nor disables Gatekeeper. If policy blocks launch, use a notarized
build when available. The same first-launch restrictions apply to the direct
DMG; the cask mainly adds installation, PATH links, and updates.

Open Metadesk Manager from Applications. In a logged-in desktop session,
start `metadesk-host` from a terminal with your relay/account settings (see
`metadesk-host --help` and the [Manager guide](../../docs/manager-macos.md)).
The cask does not register or start the bundled LaunchAgent. Give Screen
Recording (Screen & System Audio Recording on newer macOS) and Accessibility
(Device Control and Data Access on macOS 27) to the responsible process shown
in System Settings, which may be the terminal for a CLI launch. The bundled
LaunchAgent host is listed as **Metadesk**. Allow Local Network access if prompted and needed for LAN
peers or relays; a background process may not present the same prompt as an
interactive app (md-tjo2). See [host lifecycle](../../docs/host-lifecycle.md#macos-bundle).

After an update, Gatekeeper may ask again. An ad-hoc signature is tied to
the build, not a stable developer identity. [TCC grants](https://developer.apple.com/documentation/technotes/tn3127-inside-code-signing-requirements)
and the Manager's Keychain access can need fresh approval. Developer ID and
notarization plus a stable responsible host identity (md-wdi3) are the path
to a normal first-run and upgrade experience. This cask does not meet
[official Homebrew cask acceptance](https://docs.brew.sh/Acceptable-Casks)
with the ad-hoc payload.

## Maintainer handoff

1. The release assembly renders `metadesk.rb` from the exact DMG it checksums.
   Download the workflow's `homebrew-cask` artifact or take `metadesk.rb` from the
   release assets. Assembly neither writes to nor needs credentials for a tap.
2. Publish the Metadesk prerelease using the existing release process. Before
   shipping the cask, verify its URL serves that public DMG and its SHA-256
   matches. Draft and dry-run URLs are not public install targets.
3. Create the public `chebizarro/homebrew-metadesk` repository and commit the
   reviewed file as `Casks/metadesk.rb`. Check a clean Mac install, both CLI
   links, first launch, host permissions, and an upgrade before recommending
   this route. Repeat the manual cask update for each selected prerelease.

The one `metadesk` token tracks the only distributed channel for now. If a
separate stable channel ships, reserve `metadesk` for stable and consider
`metadesk@alpha` for the opt-in channel, not as a co-installable duplicate:
both channels would claim the same app and binary paths. Livecheck uses
published GitHub prereleases with the matching arm64 DMG variant, not tags
without assets or drafts. A change from ad-hoc to notarized requires manually
publishing the newly rendered cask. The optional zap removes native app
preferences and saved window state, not XDG config/state, keys, or Keychain
items.

To render manually, supply a version (with or without `v`), exact release URL
and the real digest from `SHA256SUMS`:

```sh
python3 packaging/homebrew/render.py v0.1.0-alpha.6 \
  https://github.com/chebizarro/metadesk/releases/download/v0.1.0-alpha.6/Metadesk-v0.1.0-alpha.6-macos-arm64-adhoc.dmg \
  "$sha256" > metadesk.rb
brew style ./metadesk.rb
```

Current Homebrew refuses local paths for `brew audit`. After the tap is
published, audit by name: `brew audit --cask chebizarro/metadesk/metadesk`.
