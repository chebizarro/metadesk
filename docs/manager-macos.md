# macOS Manager

Metadesk Manager is an optional AppKit companion. Its sidebar has five sections:
**Hosts** syncs and connects; **This Computer** and **Access** manage a running
local host; **Identity** manages saved role assignments; **Relays** is an
offline route preview. The manager does not start a host or enable sharing.
Quitting it does not stop a host.

## Window, menus and editing

The window remembers its size and position (only its frame; page content and
the selected section are never restored). It always opens on Hosts, where
first-run guidance appears. Use the sidebar or View > Hosts … Relays (Command-1 to
Command-5) to move between sections; View > Refresh (Command-R) or the toolbar's
Refresh syncs Hosts, rechecks permissions in This Computer, reloads remembered
clients in Access and reloads accounts in Identity. Edit > Find > Find Hosts
(Command-F) searches saved hosts. File has Connect to Host (Command-K), Scan QR
Code, Import Hosts and Export Hosts. From any section they go to Hosts (opening
it if needed) and then apply its usual checks there: Connect to Host focuses
the Host field when Hosts is ready, or leaves you on its setup panel. Scan QR
Code, Import Hosts and Export Hosts are enabled or disabled the same way on
every section. They need your encrypted host list, which opens with your client
account. If that account is missing, or its signer isn't available, choosing one
says so (for example, **Add a Client Account First**) and offers the next step.
They are unavailable while Hosts is busy, while a sheet is open or while the
client role is being changed.

Cut, Copy, Paste, Delete, Select All, Undo and Redo work in every field and in
the contextual menu. With a saved host selected, Edit > Copy copies its public
npub. The manager writes to the pasteboard only when you choose Copy, Cut or
Copy Public Key. Fields that take a key, fingerprint, name, address or path,
including Search Hosts, accept text literally: no smart spaces, substitutions,
correction, case changes or Writing Tools, and the contextual menu doesn't offer
them, or Look Up, Translate, Search With Google or Share. They refuse any text
containing a private key (`nsec`, `ncryptsec`, also after `nostr:`) before it
is entered, however it arrives — typing, Paste, drag and drop or a Service — so
it is never shown, stored or recoverable with Undo or Redo; the page says why.

One field is deliberately typed only: **Confirm** in the changed-key sheet
refuses Paste, drag and drop and Services, and the new fingerprint above it
can't be selected. Typing it yourself, as the host's owner reads it to you, is
the check; copying it from the same sheet would prove nothing.

Sheets put the safe choice on Return and Cancel on Escape; destructive buttons
are never the default. Trust decisions have no Return default at all: reviewing
a new host, a changed host key and approving a request must be clicked.

## Install from the macOS DMG

Copy `Metadesk Manager.app` out of the arm64 DMG. It includes its own video
client and private libraries; Connect does not need `metadesk-client` on
`PATH` or `Metadesk.app` alongside it. For manual local hosting, use
`Metadesk.app/Contents/MacOS/metadesk-host` or your installed CLI on `PATH`.
The Manager is ad-hoc signed like `Metadesk.app` in the default unsigned DMG.
Expect each downloaded app to require its own
[first-launch approval](https://support.apple.com/en-us/102445). With ad-hoc
signing, expect Keychain items to be tied to the exact Manager build that
created them. After an update, macOS may prompt or refuse access, and pairings
may need to be made again. These are expected behaviors, not tested results.

Both packaged apps include a versioned certificate authority (CA) bundle at
`Contents/Resources/cacert.pem` for secure relay WebSockets and HTTPS host
lookup. The bundle is found relative to the app, not the working directory or
build machine. If it is missing or unreadable, reinstall the app; TLS does not
bypass verification. Developer executables outside an app use their default
trust configuration. Desktop-stream TLS uses the host's certificate pin, not
this bundle.

Coverage is limited to fixture tests and an offline smoke of the packaged
`dev.metadesk.Manager` executable. The smoke opens the real AppKit window and
quits normally without exercising connections, signers, Keychain, host IPC,
or user data. Signed on-screen qualification is still open (`md-8xlg`, `md-wdi3`).

## Build and run from source

With the normal macOS dependencies and a built, pinned nostrc tree:

```sh
meson setup build-mac-manager -Dmacos_manager=true -Dclient=true \
  -Dsigner_nip5f=true -Dsigner_nip46=true \
  -Dnostrc_root="$NOSTRC" -Dnostrc_build_dir="$NOSTRC/_build"
meson compile -C build-mac-manager -j2
meson test -C build-mac-manager --suite macos_manager --print-errorlogs
PATH="$PWD/build-mac-manager:$PATH" \
  build-mac-manager/src/macos_manager/metadesk-macos-manager
```

The app targets macOS 13 or later; development dependencies may require a
newer version. The bundle uses build-tree libraries. It is not a signed release
and cannot qualify the packaged host's permission identity. An app bundle
requires an executable `metadesk-client` inside `Contents/MacOS` or
`Contents/Helpers`; if neither works, Connect fails without looking at `PATH`.
Only unbundled development runs search beside the executable and then `PATH`. GLib is not linked by the Manager. If `gio-2.0` is
available when configuring, the suite also runs the GTK store against the
same relay vectors and exchanges real files between both implementations.

## FIPS preferences

New connections without a direct IP route default to `daemon`. In the app
bundle, FIPS settings are local to the `dev.metadesk.Manager` defaults domain;
they are never synced with your hosts. To use an embedded node, quit the
Manager, then set its mode and STUN servers:

```sh
defaults write dev.metadesk.Manager fipsMode -string embedded
defaults write dev.metadesk.Manager fipsStunServers -array 'stun:stun.example:3478'
```

Replace the example with a server you intend to use. Or set `fipsConfig` to an
absolute configuration file path and clear `fipsStunServers` with `-array`
and no elements. Don't set both. `auto` also accepts either option, but lets
you leave both empty. Switching back to `daemon` leaves the other settings
stored but unused. Direct IP routes don't read these settings.

## Hosts

1. Assign a client role in **Identity**, then open **Hosts** to load its encrypted
   cache. Until then Hosts shows what's missing and the next step: add a signer
   account, assign the client role, unlock the signer, pair a remote
   signer again, or free the private cache. Relay setup lives in the
   **Relays** section (Hosts links to it): enter explicit bootstrap relay URLs
   separated by spaces and choose **Save and Sync**. The Relays section shows
   the saved list each time it appears, whether or not Hosts has been opened,
   and **Save and Sync** stays unavailable until it has loaded. Save writes
   exactly the validated list shown — an empty list is saved and nothing
   connects — and its confirmations and results appear in the Relays
   section. **Check Relays** checks every relay in the field, saved or not,
   with the same shared check and wording as the Linux Manager's **Check
   Relay**: each relay gets one line saying whether it is reachable, with
   neutral NIP-11 detail (sign-in, payment, restricted posting, NIP-40 for
   host announcements), or why it can't be reached (name not found, refused,
   network unreachable, secure connection failed, no answer in time, not a
   relay). Checking saves nothing, publishes nothing and uses no signer; it is
   cancelled when the window closes. View > Refresh is separate: it syncs the
   saved list and never writes or offers to replace the file. Without relays, or while they are
   unreachable or catching up, Hosts shows any readable cached hosts and
   explains which actions can proceed. Both managers use the same per-user
   `$XDG_CONFIG_HOME/metadesk/manager-relays.ini` file (default `~/.config/metadesk`).
   GTK writes international relay hostnames in ASCII form. macOS accepts only
   ASCII hostnames on input and on load; enter the `xn--` punycode form for an
   international hostname. GTK's saved ASCII URLs can be read by both.
   The app automatically starts sync with saved relays after opening the
   address book and verifying the client role. Changing the client role closes
   and reopens Hosts for the new key and starts sync again; a label edit doesn't.
   A remote signer may ask to decrypt the address book or sign in to a relay as
   soon as Hosts opens, without a click or refresh. Replacing unreadable
   preferences requires confirmation. Clear the field and save to remove all
   choices; none is preselected or used as a fallback. `ws://` is unencrypted.
2. Enter an `npub`, `nprofile`, lowercase hex public key, or NIP-05 name in
   **Host**. Enter an IPv4 or IPv6 address only in **Route hint**. **Review and
   Connect…** opens **Verify This Host**: check the fingerprint, full npub,
   NIP-05 status and requested access, then choose **Connect** or **Save
   Host**. A changed NIP-05 pin blocks connection: choose **Keep Old Key**, or
   verify the new key with the host and type its exact fingerprint to enable
   **Replace Key**. Review again before connecting. **Scan QR Code…** reads one QR code from
   a local image, accepts only a valid public `nprofile`, and sends it through the same review as typed text.
   Opening or pasting a `metadesk://connect/<nprofile>` link also enters review.
   See [host resolution](host-resolution.md#share-or-open-a-host-address).
   `nsec` and `ncryptsec` are cleared and refused, including when scanned. No
   camera or camera permission is used.
3. Search saved hosts from the toolbar, filter by tag, or switch the list to
   **Quick Connect** for favorites followed by local recent attempts. Sort by
   any column. Select a host and choose **Connect…** (or double-click it or
   press Return); **Edit…** changes its label, notes, favorite and tags, and
   removes it. Last-connected times are not synced. A new client key does
   not inherit the old key's grants; request access again from host admins.
4. Import `metadesk-hosts/1` files (File > Import Hosts) by checking only hosts
   whose fingerprints you recognize; the exact requested capabilities are shown. Existing pins are not overwritten. The explicit
   plaintext export contains public keys, labels and notes, not credentials or grants.

Cached hosts remain viewable without relays if the signer can read the cache.
With a verified client signer, readable host documents, and saved relays, you
can review and connect by key before sync finishes. NIP-05 names still need
catch-up on connected fetch routes, including when a typed key matches a saved
NIP-05 record. An `nprofile` can provide additional discovered relay hints but
cannot replace the saved relay list. Save Host stays disabled until the book is
writable and all required fetch routes are caught up. A key review using saved
host details warns when those details may be out of date. Resolve conflicts from
the sync-issue row by reviewing both versions, then choosing **Keep Newer
Version** or **Reapply My Edit**. Unknown schema and unreadable data are not
treated as an empty book. Separate collections aren't atomic; review and retry any pending
collections after partial acknowledgement.

The separate video client reports launch progress and relay failures.
**Cancel Connection** stops an unfinished launch. If a connected stream drops,
**Retrying** means the client is negotiating a new session. **Disconnect**
stays available and stops retries. The Manager shows Connected again only after
the host acknowledges a fresh bind. If the session ends, the Manager shows the
reason when known, such as “The host removed access.” Quitting the Manager
cancels an unfinished launch and leaves a handed-off video client running.
If the Manager reports a version mismatch, reinstall the Manager and client
together. See the [local launch protocol](stream-binding.md#local-manager-launch-protocol).

## This Computer and Access

**Show Host QR Code** displays the saved host role's public `nprofile` and
fingerprint. From there you can copy a connection link. It does not contact
the signer or check whether the host is running. For the optional
[Private Availability and Public Announcement](host-management.md#private-availability)
settings, connect to the local host first.

When you open This Computer or Access, the manager connects to the saved host
role's standard [management socket](host-management.md#endpoint-and-peer-trust)
automatically, and again whenever the host role is assigned, switched or
removed in Identity (removing it disconnects). On a host-role change the old
connection, its pending requests, remembered clients and any open approval
or confirmation sheet are discarded before the new socket is looked up. A
lookup that finds a different host role than Identity last reported is not
connected to; the page asks you to try again. **Try Again** first re-reads the
saved host role and then looks up the host for it, so a role changed by
another program is picked up without visiting Identity.
**Use a custom management socket** takes an absolute path instead; it is an
explicit choice and works with or without a host role, over the same
authenticated same-user connection, so a role change leaves it connected.
Clearing the field and choosing **Connect** returns to the standard socket,
looked up again for the current host role.
Status comes from an authenticated live subscription. Choose **Try Again** (or
View > Refresh) after a host restart or loss of the socket. Without a host role,
the page says so and links to Identity.
A reachable managed process is not proof of LaunchAgent registration, permission,
or capture readiness. If unreachable, the agent's process state is unknown.
**Disconnect Session** ends the slot without changing remembered access; an
occupied slot is not proof of a bound stream.

**Recheck Permissions** asks the authenticated host to report Screen Recording
and Accessibility preflights. **Unknown** means no trusted report. **Open
Settings** opens the matching list under System Settings → Privacy & Security:
**Screen & System Audio Recording** (Screen Recording before macOS 15) and
**Accessibility**, which macOS 27 calls **Device Control and Data Access**.
Grant access to the responsible host identity there, not the manager. The host
launched from the app bundle (its LaunchAgent) is listed as **Metadesk**, and
its prompts say "Metadesk Host". A host started from a terminal is attributed
to the terminal app. These buttons don't request permissions or enable sharing.

In **Access**, select a pending request and choose **Review Request…**. Check the
request's public key, fingerprint, requested permissions and remaining time. Only
requested and supported screen viewing is selected initially. Choose **Approve
Once**, **Approve and Remember** (exactly the checked permissions) or **Deny**.
Expired, cancelled, or stale reviews cannot approve. A notification opens the
review of exactly the request it announced, or nothing if that request has
gone. Remembered clients load when the host connects; View > Refresh reloads
them before editing with **Edit Access…**. **Revoke…**
removes the grant and ends that client's admission. **Disconnect and Revoke…**
uses the same host operation for the selected active client. The host blocks
that client locally before attempting the relay update; local removal and
unconfirmed relay removal are not the same result. Use **Allow Again** to
choose a new nonzero grant for a locally blocked client. See
[local removal](access.md#remove-access-on-this-host) for storage and relay failure behavior.

A signed app may post an open-to-review notification only when already authorized.
Notifications cannot approve and are withdrawn on expiry, cancellation and other
inbox removal. The manager does not request notification authorization. Unsigned
builds use the inbox only.

### Starting and stopping the host

The [macOS lifecycle contract](host-lifecycle.md#macos-bundle) defines no in-app
start/stop command for an already-registered agent. Sign-in to the Aqua session
starts an opted-in, registered agent; logout ends it. Registration and approval
belong to the installed app (`md-wdi3`). For manual use, provision the host role
and policy first. Then run the host in a terminal with its usual relay/routing
flags and a canonical private socket path, for example
`metadesk-host --managed --management-socket "$SOCKET" --relay "$RELAY"`.
Add `--attended` only to receive unlisted requests. Stop the foreground process
with Control-C. Do not run a second host for the same endpoint or manually
bootstrap the bundled `BundleProgram` plist.

## Identity and roles

Use **Add Account…** under the accounts list (Add Signer Account) to save the
public key and optional public label of an existing external signer account.
Use **Edit Label…** to rename it without
changing either role. The picker offers the local signer adapters in the build:
NIP-5F (local socket) and NIP-55L (D-Bus, only in builds that enable it). A
remote signer is paired instead, see below.
Direct-key accounts are not offered for new managed roles. An account saved by
a build that includes a signer type this one doesn't (for example a NIP-46
account in a NIP-5F-only build) is listed, but this build offers nothing it
can't do: no **Use for Client** or **Use for Host**, and a
note under the account says the build lacks that signer type.

Select a saved public account and choose **Use for Client** or **Use for Host**.
The signer must prove the selected key. FIPS hosting compares that key to the
local daemon's `show_status` npub; deselect the FIPS check only for direct-IP
hosting. Unassign roles without deleting accounts. A client change drains and
reloads Hosts under the new owner. Restart an already-running host to adopt its
new role.

Metadesk has no password. Unlock in the external signer, start a missing local
socket signer, or approve verification in the remote signer. Cancelling pending
verification prevents saving, but the backend call may need to drain. The existing
Keychain backend restores saved NIP-46 pairing without a prompt; unlock Keychain
externally if needed. Removing a signer account removes its assignments and any
Metadesk-held pairing, never the external signer's key. 

**Pair Remote Signer…** adds an account whose key is in a signer on another
device (NIP-46), or pairs a saved one again. Paste the `bunker://` link the
signer creates, or choose **Show QR Code** and scan it with the signer (or copy
the code there). The code is exchanged over up to three relays from **Relays**;
with none saved, Metadesk asks for one instead of choosing. Approve Metadesk in
the signer. It tells which account it holds, so there is no key to type: check
the public key that then appears. The pairing goes to Keychain, replaces an
earlier one for the same account, and assigns no role. Links and codes contain a
one-time secret; they are not saved or logged, and the sheet clears them.
**Cancel Pairing** gives up at once.
Create and manage signing keys only in the external signer.

## Differences from the Linux Manager and remaining limits

- No relay discovery/authentication status panel. The Relays section holds the
  bootstrap relay choices and an offline identity preview.
- No Grotto Control1 status panel or separate activity history; live sessions
  are in This Computer.
- No LaunchAgent registration or start/stop. No sharing/unattended setters exist
  in host IPC v1. macOS notification delivery has not been qualified.

## Signed-build qualification checklist

After `md-wdi3`, verify the packaged app and helper identity. Register the bundled
agent and observe login start and logout stop. Verify the privacy pane links,
deny/grant/recheck both TCC permissions on the responsible host, then exercise
actual capture and authorized input. With fixture identities first, verify native
Hosts review/edit/conflict sheets, HTTPS NIP-05, a real video launch and cancellation,
and that quitting leaves a connected client running. Exercise IPC restart/reconnect,
exact approvals and revocation, signed notification open and withdrawal, signer
lock and remote approval/cancel, Keychain ACLs and no fallback, FIPS match/mismatch,
and role switching. Save bootstrap choices, relaunch to check that they are
restored, and confirm clearing them leaves the address book offline without a
fallback relay. Display and scan the packaged app's host QR on another device,
compare the fingerprint, confirm the scan opens the normal trust review, and
verify that scanning a secret-key fixture refuses it without a camera prompt.
Add and relabel a public account with each supported signer backend.

Menus and editing, by hand with the keyboard and the menu bar: check that the
menu bar shows the application, File, Edit, View, Window and Help menus. In the
Host field, paste an npub with Command-V, select it with Command-A, copy and
cut it with Command-C and Command-X, undo and redo with Command-Z and
Shift-Command-Z, and use the same commands from the contextual menu. Type,
paste, drag in and insert with a Service an `nsec` fixture into Host, Route
hint, Relays > Host identity, Add Signer Account's public key and the
changed-key Confirm field: each refuses it, shows no part of it, and neither
Undo nor Redo restores it. Confirm that the changed-key Confirm field refuses
pasting its fingerprint and accepts it typed. Confirm the contextual menu of a
key field offers no Substitutions or Transformations.
Select a saved host and confirm Edit > Copy copies its npub; confirm nothing
reaches the pasteboard otherwise. Check Command-1 to Command-5, Command-R,
Command-F, Command-K, Command-W, Command-M and Command-Q, Hide and Show All,
Bring All to Front, and that items are disabled when they do not apply (for
example Export Hosts before the address book opens). Tab through every section
with Full Keyboard Access on; confirm Return and Escape in each sheet (no Return
default in Verify This Host, the changed-key sheet or Allow This Client to
Connect), VoiceOver labels on the sidebar, tables, image buttons and status
lines, Dark Mode and Increase Contrast, and that the window reopens at the size
and position it was closed at. Import a
matching NIP-46 fixture pairing, refuse a mismatched pairing, and verify that
assigning a role still requires the signer to prove the account key.
The `macos_manager` suite drives the AppKit controllers off-screen with
fixture models: the menu bar's items, actions and key equivalents; editing in
the connect field through the Edit menu with private pasteboards (never the
general pasteboard), including refusing a pasted `nsec`; host trust and pin
replacement and the trust sheets' button roles; access defaults and stale
requests; wrong-key signer refusal; and quit while a worker is active.
`meson compile -C BUILD macos-manager-snapshots` renders every section, sheet
and first-run state offscreen into a fresh `BUILD/snapshots/run-XXXXXX/out`
for design review; it refuses any root but a canonical meson build directory
owned by you, and keeps its home, configuration, state and runtime
directories inside that run. It opens the root one component at a time
without following links, validates the Meson marker and creates the run
directories through those descriptors, and refuses any path that would be
truncated. Paths it hands to Foundation and AppKit are re-resolved by them;
the run directory's 0700 mode is what protects those. The suite's renderer
guard checks refusals (including an overlong root and a symlinked ancestor)
for the renderer and for a test-only build of it, then uses that build for
one isolated render that draws every scene once (light appearance, default
size) and checks every artifact; without a window server it reports the test
as skipped. Scenes follow the build's configuration: a scene for a signer
type the build doesn't include (Pair Remote Signer without NIP-46) is reported as
`SKIP` and not expected, while any scene that applies must open. It uses
no synthetic input or permissions. The separate `account_keychain` test uses
an explicit private file Keychain and checks it never appears in the search list.
Neither fixture qualifies the signed or on-screen workflows above.
