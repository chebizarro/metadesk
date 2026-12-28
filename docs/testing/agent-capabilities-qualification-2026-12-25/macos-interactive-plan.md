# macOS interactive qualification checklist (md-72z1.37, macOS slice)

This checklist is for a person at this Mac. It covers what the build agent
could not do alone: answering macOS privacy prompts, using native dialogs, and
watching windows. Everything else is recorded in [macos.md](macos.md).

Work through the numbered steps in order. Each step has commands to paste,
**You should see** (the expected window, prompt or output) and **Pass if**.
Record each verdict (PASS, FAIL or BLOCKED) and a short note in the
[results table](#results) at the end. Do not paste keys, screen contents or
absolute personal paths into it. Allow about 90 minutes.

The app under test is the integration build of `feature/agent-capabilities`
at `07a8c73`. It lives in `~/Library/Caches/metadesk-md-72z1.37-macos/app-int/`
(`Metadesk.app`, `Metadesk Manager.app`, `Metadesk-0.1.0.dmg`). The helper
scripts are in `<worktree>/qual-out/tools/`.

> The corrections from the [2026-12-27 hand-run](macos-interactive-results-2026-12-27.md#checklist-corrections)
> are folded in: macOS 27 permission names, all six features armed, the
> Manager's client account for step 15, the real home in step 20, the short
> script for step 21, the one-session rule for Part F and relay restarts. To
> pick up that run at step 22, see [Resuming at step 22](#resuming-at-step-22).

## Before you start

**Ground rules**

- Only allow prompts that name **Metadesk Host**, **Metadesk** or
  **metadesk-host**. If a prompt names Terminal, `sh`, `launchd`, Python,
  Claude or any other app, choose **Deny** and record a FAIL for that step.
- Leave **Accessibility** off for Metadesk for the whole session. On macOS 27
  this list is **Privacy & Security → Device Control and Data Access**. Step
  39 checks that MCP works without it.
- Every product process gets a private home folder under
  `~/md-qual-72z1.37`. Your own Metadesk settings, Keychain items and relays
  are never touched. Everything runs on loopback (127.0.0.1).
- You need three Terminal windows: **T1** runs the private relay, **T2** is
  for commands, and **T3** runs the viewer.

**Ad-hoc signature caveat.** No Developer ID identity was available, so the
apps are signed ad hoc. macOS ties each privacy grant to this exact binary.
The host's code identifier is generated (`metadesk-host-<hash>`), and its
designated requirement is its code hash. As a result:

- On macOS 27 the prompt names **Metadesk Host**, and System Settings lists
  the host as **Metadesk** (the app bundle's name), not `metadesk-host`. The
  entry is still tied to this exact binary.
- Any rebuild of `app-int`, even from the same source, gets a new identifier.
  The old grant stays listed but no longer applies, and macOS prompts again.
- Do not reuse a grant from an earlier build. Step 3 removes stale entries,
  and step 2 records which build you are testing. A stable signed identity is
  tracked as md-wdi3.

## Resuming at step 22

The 2026-12-27 run stopped before step 22 and kept `~/md-qual-72z1.37`: the
variables, keys, private homes, policies, export files and `host.plist` are
all there. Its processes are stopped, and the fixture's relay history went
with them. To resume from that state:

1. **Build.** If `app-int` was rebuilt (for md-ky28, which steps 22–35 need),
   run step 2 again and record the new identifier. A rebuilt host is a new
   binary to macOS: remove the old **Metadesk** entries (step 3), and answer
   the Screen Recording prompt again when the host starts (step 7).
2. **T1, relay and signers:**

   ```sh
   . "$HOME/md-qual-72z1.37/vars.sh"
   rm -f "$Q/host/signer.sock" "$Q/client/signer.sock"
   python3 -u -B "$WT/deploy/containers/reference/client-fixture.py" --tests "$WT/tests" \
     --crypto "$Q/nip5f-crypto" --relay 127.0.0.1:47110 --sockets "$Q" \
     --signer "host=$Q/host.key" --signer "client=$Q/client.key" --no-store-ephemeral
   ```

   Wait for `fixture ready`. If `vars.sh` points at a removed worktree, fix
   `WT` in it first (step 1).
3. **T2, allowlist, host and grants.** The allowlist was in relay memory, so
   add the principals and their features again:

   ```sh
   . "$HOME/md-qual-72z1.37/vars.sh"
   NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H access --relay "$RELAY" add "$CLIENT_NPUB" video,agent
   NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H access --relay "$RELAY" add "$AGENT_NPUB" agent
   host_job policy-b "${MCP[@]}"
   until grep -q 'serving' "$Q/host.err"; do sleep 1; done
   H access --socket "$Q/host.sock" grant-features "$CLIENT_NPUB" \
     screenshot audio-live files-read files-write shell --i-understand-shell-runs-commands
   H access --socket "$Q/host.sock" grant-features "$AGENT_NPUB" files-read screenshot audio-record
   ```

   The first grant prints the client's row with all five features, the second
   the agent's with three.
4. **Manager:** open it and connect with the custom socket (step 10). Check
   that **Host Features** shows all six rows armed (step 12).
5. **T3, viewer and terminal:** start the viewer (step 16), then open a
   terminal (steps 19–20), so step 22 has a `shell` operation row to stop.
6. Continue at step 22. Steps 36–40 already passed. Run step 41 only if you
   are ready to change the display settings it needs.

## Part A: setup

### 1. Variables (T1)

Edit the first line to the absolute path of the `qual/macos-release`
worktree, then paste the block.

```sh
WT='<absolute path of the qual/macos-release worktree>'
Q="$HOME/md-qual-72z1.37"
umask 077
mkdir -p "$Q"
cat > "$Q/vars.sh" <<VARS
WT='$WT'
Q='$Q'
CACHE="\$HOME/Library/Caches/metadesk-md-72z1.37-macos"
DEPS="\$CACHE/deps"; APPDIR="\$CACHE/app-int"
APP="\$APPDIR/Metadesk.app"; FW="\$APPDIR/Metadesk.app/Contents/Frameworks"
MANAGER="\$APPDIR/Metadesk Manager.app"
HOSTX="\$APPDIR/Metadesk.app/Contents/MacOS/metadesk-host"
CLIENTX="\$APPDIR/Metadesk.app/Contents/MacOS/metadesk-client"
TOOLS="\$WT/qual-out/tools"
RELAY=ws://127.0.0.1:47110
umask 077
VARS
. "$Q/vars.sh"; ls "$HOSTX" "$TOOLS/md-mcp-call.py"
```

**You should see:** both paths printed, with no "No such file" error.
**Pass if:** both exist. In every other Terminal window, first run
`. "$HOME/md-qual-72z1.37/vars.sh"`.

### 2. Build identity (T1)

```sh
(cd "$APPDIR" && shasum -a 256 -c SHA256SUMS | grep -c ': OK$')
codesign --verify --strict --deep "$APP" && codesign --verify --strict --deep "$MANAGER" && echo SIGNATURES-OK
codesign -dv "$HOSTX" 2>&1 | grep -E '^(Identifier|Signature)'
shasum -a 256 "$APPDIR/Metadesk-0.1.0.dmg"
```

**You should see:** `149`, `SIGNATURES-OK`,
`Identifier=metadesk-host-55554944766d19c56b2533c69879ee932908e42d`,
`Signature=adhoc`, and a DMG hash starting `fed6fce264e9`.
**Pass if:** all four match. If the identifier or hash differs, `app-int` was
rebuilt. Continue with it, but record the new identifier in the results table.

### 3. No stale privacy entries

Open **System Settings → Privacy & Security → Screen & System Audio
Recording**, then **Accessibility** (on macOS 27: **Device Control and Data
Access**).

**You should see:** no Metadesk or `metadesk-host` entry in either list.
**Pass if:** both lists are clean. Remove any old entry by selecting it and
clicking **−**.

### 4. Private relay and signers (T1, leave running)

```sh
cc -O2 -Wall -o "$Q/nip5f-crypto" "$WT/deploy/containers/reference/nip5f-crypto.c" \
  -I"$WT/src/core" -I"$DEPS/prefix/include" \
  "$FW/libmetadesk.0.dylib" "$FW/libcjson.1.dylib" -Wl,-rpath,"$FW"
for r in host client agent; do
  mkdir -p "$Q/$r"
  python3 "$WT/deploy/containers/reference/mesh-peer.py" --generate-key "$Q/$r.key"
  DYLD_LIBRARY_PATH="$DEPS/prefix/lib" \
    python3 "$WT/deploy/containers/reference/mesh-peer.py" --identity "$Q/$r.key" > "$Q/$r.json"
done
python3 -u -B "$WT/deploy/containers/reference/client-fixture.py" --tests "$WT/tests" \
  --crypto "$Q/nip5f-crypto" --relay 127.0.0.1:47110 --sockets "$Q" \
  --signer "host=$Q/host.key" --signer "client=$Q/client.key" --no-store-ephemeral
```

**You should see:** `fixture ready`.
**Pass if:** it prints that line and keeps running. Control-C at the end
prints its counters.

**If you restart the fixture.** Its relay history is in memory, and a stopped
fixture can leave its signer sockets behind:

1. Remove the stale sockets first:
   `rm -f "$Q/host/signer.sock" "$Q/client/signer.sock"`.
2. Start it again with the last command above (`python3 -u -B … client-fixture.py …`).
3. In T2, run the two `access … add` commands from step 5 again. Re-grant any
   features from steps 13 and 14, because the allowlist that held them is gone.
4. Restart the host with `host_job policy-b "${MCP[@]}"`, and quit and reopen
   the viewer and the Manager, so each reconnects to its signer.

### 5. Accounts, access, files and policies (T2)

```sh
. "$HOME/md-qual-72z1.37/vars.sh"
cat >> "$Q/vars.sh" <<'VARS'
j() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$Q/$1.json" "$2"; }
HOST_HEX=$(j host pubkey); HOST_NPUB=$(j host npub)
CLIENT_HEX=$(j client pubkey); CLIENT_NPUB=$(j client npub)
AGENT_HEX=$(j agent pubkey); AGENT_NPUB=$(j agent npub)
H() { env HOME="$Q/home-host" CFFIXED_USER_HOME="$Q/home-host" "$HOSTX" "$@"; }
C() { env HOME="$Q/home-client" CFFIXED_USER_HOME="$Q/home-client" "$@"; }
# One metadesk-client transfer: prints the exit code.
cli() {
  NOSTR_SIGNER_SOCK="$Q/client/signer.sock" C "$CLIENTX" --host 127.0.0.1 --npub "$HOST_NPUB" \
    --relay "$RELAY" --timeout 10000 "$@"
  echo "exit=$?"
}
VARS
. "$Q/vars.sh"
mkdir -p "$Q/home-host" "$Q/home-client" "$Q/home-mgr" "$Q/saves" "$Q/upload"
H account add nip5f "$HOST_HEX" 'md-72z1.37 host'
NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H account bind-role host nip5f "$HOST_HEX"
C "$HOSTX" account add nip5f "$CLIENT_HEX" 'md-72z1.37 client'
NOSTR_SIGNER_SOCK="$Q/client/signer.sock" C "$HOSTX" account bind-role client nip5f "$CLIENT_HEX"
NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H access --relay "$RELAY" add "$CLIENT_NPUB" video,agent
NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H access --relay "$RELAY" add "$AGENT_NPUB" agent
NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H access --relay "$RELAY" list

# Write roots must be private (0700) and free of ACLs, or the host disables them.
mkdir -m 700 "$Q/export" "$Q/drop"
printf 'exported by md-72z1.37\n' > "$Q/export/hello.txt"
head -c 62914560 /dev/urandom > "$Q/export/big.bin"
printf 'report from the viewer\n' > "$Q/upload/report.txt"
printf 'notes from the CLI\n' > "$Q/upload/notes.txt"
head -c 67108865 /dev/urandom > "$Q/upload/too-big.bin"
policy() {  # policy NAME FEATURE...
  python3 - "$Q" "$@" <<'PY'
import json, os, sys
q, name, *features = sys.argv[1:]
p = {"v": 1, "enabled": features,
     "read_roots": [{"id": "out", "path": q + "/export"}],
     "write_roots": [{"id": "drop", "path": q + "/drop"}], "clipboard_drop": "drop"}
if any(f.startswith("audio") for f in features):
    p["audio_source"] = "system"
fd = os.open(f"{q}/{name}.json", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
os.write(fd, (json.dumps(p) + "\n").encode()); os.close(fd)
PY
}
policy policy-a screenshot files-read files-write shell
policy policy-b screenshot audio-live audio-record files-read files-write shell
```

**You should see:** `access list` prints two rows: the client's hex key with
`video,agent`, and the agent's with `agent`.
**Pass if:** every command succeeds and both rows are there.

### 6. Host launcher (T2)

A host started from Terminal is attributed to Terminal by macOS. These
commands start it as a private launchd job whose program is the bundled
`metadesk-host` itself, so prompts name the host. The job signs with the
saved host role through `NOSTR_SIGNER_SOCK`. Do not add `--socket-signer`:
it replaces the saved role, and the MCP host then exits with "needs a saved
host role".

```sh
cat >> "$Q/vars.sh" <<'VARS'
# launchctl bootout returns before the job is gone; wait until it is.
host_stop() {
  launchctl bootout "gui/$(id -u)/dev.metadesk.md-72z1-37-host" 2>/dev/null
  while launchctl print "gui/$(id -u)/dev.metadesk.md-72z1-37-host" >/dev/null 2>&1; do sleep 1; done
}
host_job() {  # host_job POLICY_NAME [EXTRA_HOST_ARG...]
  host_stop
  python3 - "$Q" "$HOSTX" "$@" <<'PY'
import plistlib, sys
q, host, policy, *extra = sys.argv[1:]
plist = {"Label": "dev.metadesk.md-72z1-37-host", "Program": host,
         "ProgramArguments": [host, "--attended", "--management-socket", q + "/host.sock",
                              "--relay", "ws://127.0.0.1:47110",
                              "--capability-policy", f"{q}/{policy}.json", "--no-input", *extra],
         "EnvironmentVariables": {"HOME": q + "/home-host", "CFFIXED_USER_HOME": q + "/home-host",
                                  "NOSTR_SIGNER_SOCK": q + "/host/signer.sock",
                                  "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"},
         "StandardOutPath": q + "/host.out", "StandardErrorPath": q + "/host.err",
         "LimitLoadToSessionType": "Aqua", "ProcessType": "Interactive", "RunAtLoad": True}
open(q + "/host.plist", "wb").write(plistlib.dumps(plist))
PY
  : > "$Q/host.err"
  launchctl bootstrap "gui/$(id -u)" "$Q/host.plist"
}
MCP=(--with-stream --mcp-http 7710 --mcp-http-bind 127.0.0.1 --mcp-allow-host-list)
VARS
. "$Q/vars.sh"; type host_job | head -1
```

**You should see:** `host_job is a shell function`.
**Pass if:** it is defined.

## Part B: Screen Recording and system audio

### 7. Screen Recording prompt (T2)

```sh
host_job policy-a
```

**You should see:** within a few seconds, macOS asks whether
**"Metadesk Host"** may record this computer's screen and audio. The buttons
are **Open System Settings** and **Deny**. If nothing appears within 15
seconds, continue to step 8. The prompt then appears when the viewer
connects in step 16; come back and finish this step at that point.
**Pass if:** the prompt names Metadesk Host (or Metadesk, or
`metadesk-host`), not Terminal, `sh`, `launchd`, Python or Claude. Record the
exact title. Choose **Open System Settings** and turn on the **Metadesk**
entry under **Screen & System Audio Recording**. If macOS offers to quit and
reopen the app, choose **Later**.

### 8. Restart with audio and MCP, without Accessibility (T2)

```sh
host_job policy-b "${MCP[@]}"
until grep -q 'serving' "$Q/host.err"; do sleep 1; done; cat "$Q/host.err"
H access --socket "$Q/host.sock" features
```

**You should see:** no new prompt. `host.err` contains
`host[mcp]: accessibility backend unavailable (macOS Accessibility permission
not granted to this executable: …); accessibility tools omitted, serving
feature tools` followed by `host[mcp]: co-host serving on HTTP`.
`features` prints a JSON array in which `screenshot`, `audio-live`,
`audio-record`, `files-read`, `files-write` and `shell` all have
`"state":"ready"` and `"armed":true`.
**Pass if:** there is no prompt, the host keeps running without
Accessibility, and all six features are ready. ScreenCaptureKit audio uses
the same Screen & System Audio Recording grant. Also record whether System
Settings lists the host separately under "System Audio Recording Only"; it
should not need to.

From here on the host runs as started in step 8. If you ever restart it, use
`host_job policy-b "${MCP[@]}"`.

### 9. Client CLI before any feature grant (T2)

```sh
cli --receive-file out/hello.txt --save-as "$Q/saves/early.txt"; ls "$Q/saves"
```

**You should see:** "The host did not grant files-read to this viewer
(exit 4)", then `exit=4`. The `saves` listing is empty.
**Pass if:** the exit code is 4 and no file was written.

## Part C: Manager, Host Features and grants

### 10. Open the Manager and connect (T2)

```sh
open -n -a "$MANAGER" --env HOME="$Q/home-mgr" --env CFFIXED_USER_HOME="$Q/home-mgr"
echo "$Q/host.sock"
```

In the Manager, choose the sidebar item **This Computer**. Open the
disclosure **Use a custom management socket**, paste the printed path into
the **Socket** field, then click **Connect**.

**You should see:** the status changes to connected. The **Host** line reads
"Running in a Terminal session."
**Pass if:** it connects without an error.

### 11. Host permissions (Manager)

Same page: under **Permissions**, click **Recheck Permissions**.

**You should see:** **Screen Recording: Allowed** and **Accessibility: Not
allowed**.
**Pass if:** both match. This is the host reporting its own grants, not the
Manager's, which proves macOS attributes the launchd host to itself.

### 12. Host Features rows (Manager)

Same page, **Host Features** section.

**You should see:** six rows, all armed: `screenshot · ready · Armed`,
`audio-live · ready · Armed`, `audio-record · ready · Armed`,
`files-read · ready · Armed`, `files-write · ready · Armed` and
`shell · ready · Armed`. Each has a **Stop** button. Step 8's `features`
output already shows all six armed.
**Pass if:** all six rows appear in these states.

### 13. Grant the client its features (Manager)

Choose the sidebar item **Access**, select the client's row (its fingerprint
matches the start of `echo "$CLIENT_HEX"`), then click **Edit Access…**.
Tick **Take screenshots**, **Listen to live audio**, **Read exported files**,
**Write files to drop folders** and **Open an interactive shell**. Then tick
**I understand that shell access runs commands as me**, and save.

**You should see:** "This grant runs arbitrary commands as you." under the
shell checkbox. Once shell is ticked, **Save Access** stays off until the
confirmation is ticked too, just as the CLI needs
`--i-understand-shell-runs-commands` (md-amq6; the `07a8c73` build had
neither).
**Pass if:** the warning and the confirmation appear, and the client's
**Access** column lists the five features.

### 14. Grant the agent with the CLI, not the Manager (T2)

```sh
A() { H access --socket "$Q/host.sock" "$@"; echo "exit=$?"; }
A show-features "$AGENT_NPUB"
A grant-features "$AGENT_NPUB" files-read
A grant-features "$AGENT_NPUB" screenshot audio-record
A grant-features "$AGENT_NPUB" shell
```

**You should see:**

- `show-features`: one tab-separated row, the agent's hex key, `agent`,
  `features_v1:none` and `enabled:` followed by the six policy features, then
  `exit=0`.
- First grant: `features_v1:files-read`, then `exit=0`.
- Second grant: `features_v1:` now also lists `screenshot` and
  `audio-record`, then `exit=0`.
- `shell` without the flag: "access: granting shell requires
  --i-understand-shell-runs-commands. This grant runs arbitrary commands as
  you." and `exit=2`, with no change.

**Pass if:** all four match. The Manager's **Access** page also shows the
agent's new features without being refreshed.

### 15. Native open dialog in the Manager

Import Hosts adds hosts to the Manager's encrypted host list, which opens with
a client account. Without one, the command says **Add a Client Account First**
(md-n44v). Set one up for the Manager's private home first. In T2:

```sh
M() { env HOME="$Q/home-mgr" CFFIXED_USER_HOME="$Q/home-mgr" "$HOSTX" "$@"; }
M account add nip5f "$CLIENT_HEX" 'md-72z1.37 manager client'
NOSTR_SIGNER_SOCK="$Q/client/signer.sock" M account bind-role client nip5f "$CLIENT_HEX"
echo "$RELAY"
```

Quit the Manager (⌘Q) and reopen it so it can reach the client signer:

```sh
open -n -a "$MANAGER" --env HOME="$Q/home-mgr" --env CFFIXED_USER_HOME="$Q/home-mgr" \
  --env NOSTR_SIGNER_SOCK="$Q/client/signer.sock"
```

In the Manager's **Relays** section, enter the printed relay URL under
**Address Book Relays** and click **Save**. Then choose **Hosts** and wait
until it has synced. Finally, use the Manager menu **File → Import Hosts…**.

**You should see:** a native open panel.
**Pass if:** the panel opens. Click **Cancel**; nothing is imported. On the
**This Computer** page, reconnect with the custom socket (step 10) if the
Manager reopened there disconnected.

## Part D: viewer, live audio and the terminal pane

### 16. Start the viewer (T3)

```sh
. "$HOME/md-qual-72z1.37/vars.sh"
NOSTR_SIGNER_SOCK="$Q/client/signer.sock" C "$CLIENTX" --host 127.0.0.1 --npub "$HOST_NPUB" \
  --relay "$RELAY" --timeout 10000 \
  --feature screenshot --feature audio-live --feature files-read --feature files-write --feature shell
```

**You should see:** a "Metadesk" window showing this Mac's own desktop (a
mirror effect is expected).
**Pass if:** the video updates and no prompt names the viewer.

### 17. Overlay (viewer)

Press **F1**.

**You should see:** Phase connected; "Video: yes  Agent: yes  Input: no";
the buttons **Unmute host audio**, **Open terminal…** and **Capture
screenshot**; and a **Files** section containing **Receive file…** (with the
hint `Cmd+Shift+S`), **Send file…** (`Cmd+Shift+O`), and the typed fields
**Local file** and **Save to**.
**Pass if:** all of these are present.

### 18. Live system audio (viewer)

In T2 run `afplay /System/Library/Sounds/Glass.aiff`, then click **Unmute host
audio** in the viewer and play the sound again.

**You should see:** the sound plays again through the viewer, slightly
delayed. The button becomes **Mute host audio**, and the Manager shows an
`audio-live` operation row (viewer fingerprint, stream, host_to_viewer).
**Pass if:** you hear the audio and the row appears. **Mute host audio**
removes the row.

### 19. Terminal confirmation (viewer)

Click **Open terminal…**.

**You should see:** the dialog "Open host terminal?" with the text "This
shell grants command execution as the host desktop user." and the buttons
**Cancel** and **Open terminal**.
**Pass if:** the text matches.

### 20. Terminal session (viewer)

Click **Open terminal**, click inside the terminal pane, type
`id -un; echo "$HOME"; tty` and press Return.

**You should see:** a login shell prompt, then your user name, your account's
real home folder (`/Users/<you>`, not the host's private `home-host`: the
terminal is a login shell of your account), and a `/dev/ttys…` device. The
Manager shows `shell · Operation N · viewer <fingerprint> · stream · …` with
**Stop**.
**Pass if:** the output and the Manager row are both correct.

### 21. Shell child's privacy attribution (viewer, then T2)

The terminal pane can't paste, so put the command in a short script first. In
T2:

```sh
printf '/usr/sbin/screencapture -x "%s/pty-shot.png"; echo rc=$?\n' "$Q" > "$Q/shot.sh"
cat "$Q/shot.sh"
```

In the terminal pane, type `sh ~/md-qual-72z1.37/shot.sh` and press Return
(the pane's shell has your real home, step 20). Then in T2 run
`open "$Q/pty-shot.png"`.

**You should see:** most likely no prompt and `rc=0`. The shell is the
host's child and inherits its Screen Recording grant. Preview opens an
image showing real windows. An image of only the wallpaper is macOS's
output without permission.
**Pass if:** there is no prompt (or only one naming Metadesk Host), `rc=0`
and real windows appear in the image. Record exactly what happened. Deny any
prompt that names another app.

### 22. Stop one terminal from the Manager

In the Manager, click **Stop** on the `shell` operation row.

**You should see:** the viewer pane ends with "Terminal stopped" (or "Host
terminal failed"). The row disappears within about 2 seconds, and
`shell · ready` stays.
**Pass if:** only that terminal ends, and the feature stays ready.

### 23. Stop the shell feature

In the viewer, click **Open terminal…** → **Open terminal** again. Then in
the Manager, click **Stop** on the `shell · ready · Armed` feature row.

**You should see:** the terminal ends, the row becomes `shell · disabled`,
and **Open terminal…** disappears from the viewer.
**Pass if:** the feature stays disarmed for this host run. Later steps do not
need the shell.

## Part E: viewer file transfer, native dialogs and the files row

In these steps, the viewer's F1 overlay stays open. When a file dialog needs
a path, press ⇧⌘G in the dialog and paste the path that T2 printed.

### 24. Send file… with the native open dialog

T2: `echo "$Q/upload"`. In the viewer, set **Root ID** to `drop`, then click
**Send file…** (or press ⌘⇧O).

**You should see:** an open panel. Choose `report.txt` from the printed
folder. The viewer shows "report.txt (23 bytes)", and **Relative path**
becomes `report.txt`. Click **Send** (the button under the file name).
The status reads "File sent and verified".
**Pass if:** `cmp "$Q/drop/report.txt" "$Q/upload/report.txt" && echo SAME`
prints `SAME`.

### 25. Send file… onto an existing name

Repeat step 24 with the same file and the same relative path `report.txt`.
First, in T2, run `shasum "$Q/drop/report.txt"`.

**You should see:** "The host already has "report.txt". metadesk never
overwrites files; send it under a new name, such as "report (1).txt"."
**Pass if:** the refusal names a suggested free name, and
`shasum "$Q/drop/report.txt"` is unchanged.

### 26. Cancel Send file…

Click **Send file…**, then **Cancel** in the panel. Run `ls "$Q/drop"` before
and after.

**You should see:** the status "File selection cancelled" (or "No file
chosen"). No transfer starts.
**Pass if:** nothing was sent: the listing is unchanged.

### 27. Receive file… with the native save dialog

T2: `echo "$Q/saves"`. In the viewer, set **Root ID** to `out` and
**Relative path** to `hello.txt`, then click **Receive file…** (or press
⌘⇧S).

**You should see:** a save panel titled "Save received file", proposing
`hello.txt`. Save it in the printed folder. The status reads "File saved".
**Pass if:** `cmp "$Q/saves/hello.txt" "$Q/export/hello.txt" && echo SAME`
prints `SAME`. The file was requested only after you chose the destination.

### 28. Receive file… onto an existing name

Repeat step 27 and save as `hello.txt` in the same folder again. macOS asks
whether to replace it: choose **Replace**. Before that, run
`shasum "$Q/saves/hello.txt"` in T2.

**You should see:** ""hello.txt" already exists. metadesk never overwrites
files, even if you chose Replace; choose a new name, such as "hello (1).txt"."
**Pass if:** the refusal includes a suggested name, the hash is unchanged,
and no `hello (1).txt` was created without being asked.

### 29. Cancel Receive file…

Click **Receive file…**, then **Cancel** in the save panel.

**You should see:** the status "File receive cancelled".
**Pass if:** no new file appears in `"$Q/saves"`.

### 30. Typed-path Send

T2: `echo "$Q/upload/report.txt"`. In the viewer, set **Root ID** to `drop`
and **Relative path** to `typed-up.txt`. Paste the printed path into
**Local file**, then click the **Send** button directly under that field.
Then click it again.

**You should see:** first "File sent and verified". The second time, the
host's refusal: it already has "typed-up.txt" and suggests "typed-up (1).txt".
**Pass if:** `cmp "$Q/drop/typed-up.txt" "$Q/upload/report.txt" && echo SAME`
prints `SAME` and the second send is refused.

### 31. Typed-path Receive

Set **Root ID** to `out` and **Relative path** to `hello.txt`. Set **Save to**
to the printed `"$Q/saves"` path followed by `/typed-hello.txt`, then click
**Receive** under that field. Click it again. Then set **Save to** to
`~/tilde-hello.txt` and click **Receive**.

**You should see:** first "File saved". The second time, a refusal that
"typed-hello.txt" already exists, suggesting "typed-hello (1).txt". The
`~` path saves into the viewer's home.
**Pass if:** `cmp "$Q/saves/typed-hello.txt" "$Q/export/hello.txt" && echo SAME`
prints `SAME`, the repeat is refused, and `ls "$Q/home-client/tilde-hello.txt"`
exists. Only a leading `~` is expanded.

### 32. Drag-and-drop upload

Drag `report.txt` from the Finder (`open "$Q/upload"`) onto the viewer
window. Set **Relative path** to `dropped.txt` and **Root ID** to `drop`, then
click **Send**.

**You should see:** "report.txt (23 bytes)", then "File sent and verified".
**Pass if:** `cmp "$Q/drop/dropped.txt" "$Q/upload/report.txt" && echo SAME`
prints `SAME`.

### 33. Files row and Stop in the Manager

Set **Root ID** to `out` and **Relative path** to `big.bin` (60 MiB), click
**Receive file…** and save it in `"$Q/saves"`. While the progress bar runs,
look at the Manager's **This Computer** page, then click **Stop** on that row.

**You should see:** the row `files-read · Operation N · viewer <fingerprint>
· stream · host_to_viewer` with **Stop** while the transfer runs. After
**Stop**, the viewer shows a cancelled or failed status and the progress bar
disappears.
**Pass if:** the row appears during the transfer and disappears after Stop,
and `ls "$Q/saves"` shows no `big.bin`, partial or otherwise.

### 34. Screenshot save dialog, and Cancel

Click **Capture screenshot**, then **Save screenshot…**, and save in
`"$Q/saves"`. Then repeat and click **Cancel** in the panel.

**You should see:** "Screenshot staged in memory (N bytes)", then a save
panel titled "Save screenshot" proposing `screenshot.png`. After Cancel, the
status reads "Save cancelled".
**Pass if:** `file "$Q/saves/screenshot.png"` reports a PNG, and the
cancelled save wrote nothing.

### 35. Export root lost while running

In T2, run `mv "$Q/export" "$Q/export-moved"`. Watch the Manager's
`files-read` row, then try **Receive file…** for `hello.txt`. Afterwards run
`mv "$Q/export-moved" "$Q/export"`.

**You should see:** the receive fails with an error status.
**Pass if:** the receive fails. If the row still says `ready`, record "no
runtime readiness callback", a known open item in md-72z1.37. Make sure the
folder is moved back before continuing.

Quit the viewer (⌘Q in its window) before Part F.

## Part F: `metadesk-client --send-file` / `--receive-file` exit codes (T2)

First quit the viewer if it is still open. The host serves one session at a
time: while the viewer is connected, each `cli` command is refused with "host
is busy". Each command prints its exit code. See
[access.md](../../access.md#viewer-file-transfer) for the table.

### 36. Successful transfers

```sh
cli --send-file "$Q/upload/notes.txt" --to drop
cli --send-file "$Q/upload/report.txt" --to drop/cli-report.txt
cli --receive-file out/hello.txt --save-as "$Q/saves/cli-hello.txt"
cmp "$Q/drop/notes.txt" "$Q/upload/notes.txt" && cmp "$Q/drop/cli-report.txt" "$Q/upload/report.txt" \
  && cmp "$Q/saves/cli-hello.txt" "$Q/export/hello.txt" && echo ALL-SAME
```

**You should see:** `exit=0` three times, then `ALL-SAME`. `--to drop` on its
own keeps the local name `notes.txt`.
**Pass if:** all three exit 0 and the files match.

### 37. Existing names: exit 3

```sh
cli --send-file "$Q/upload/report.txt" --to drop/cli-report.txt
cli --receive-file out/hello.txt --save-as "$Q/saves/cli-hello.txt"
```

**You should see:** the host's "already has" refusal with `exit=3`. Then the
local "already exists … choose a new name, such as …" message with `exit=3`,
printed at once, before connecting.
**Pass if:** both exit 3 and neither file changed.

### 38. Refused or unreadable: exits 4 and 6

```sh
cli --receive-file out/no-such-file.txt --save-as "$Q/saves/none.txt"
cli --send-file "$Q/upload/missing.txt" --to drop
cli --send-file "$Q/upload/too-big.bin" --to drop
```

**You should see:** the first command fails with "Host refused or stopped the
file transfer (not_found)" and `exit=4`. The
second and third print "cannot read … as a regular file of at most 64 MiB"
with `exit=6`, at once, before connecting.
**Pass if:** the exits are 4, 6 and 6, and nothing new appears in `saves` or
`drop`. Exit 4 for not granted was already checked in step 9.

## Part G: MCP without Accessibility, and the installed screenshot smoke (T2)

### 39. Feature tools without the Accessibility grant

First confirm that **System Settings → Privacy & Security → Accessibility**
(on macOS 27: **Device Control and Data Access**) has no Metadesk or
`metadesk-host` entry, or that it is off.

```sh
shasum -a 256 "$Q/export/hello.txt"
python3 "$TOOLS/md-mcp-call.py" "$Q/mcp-out" \
  'metadesk_files_list_roots={"direction":"read"}' \
  'metadesk_files_open_read={"root":"out","path":"hello.txt"}' \
  'metadesk_files_read={"handle":"@handle","offset":0,"max_bytes":262144}' \
  'metadesk_files_finish_read={"handle":"@handle"}' \
  'metadesk_screenshot={}' \
  'metadesk_audio_record={"duration_ms":2000}' \
  'metadesk_find={}' \
  -- "$HOSTX" mcp-proxy --key-file "$Q/agent.key" --no-sse http://127.0.0.1:7710/mcp
```

Play a sound (`afplay /System/Library/Sounds/Glass.aiff` in another window)
during the 2-second recording.

**You should see:**

- The `tools:` line lists only what the agent is granted: the read-side
  files tools (`metadesk_files_list_roots`, `_stat`, `_open_read`,
  `_read_status`, `_read`, `_finish_read`, `_cancel_read`; no write tools),
  `metadesk_screenshot`, `metadesk_screenshot_get`, `metadesk_audio_record`,
  `metadesk_audio_record_get` and `metadesk_capability_cancel`.
- None of the accessibility tools appear: `metadesk_click`,
  `metadesk_dbl_click`, `metadesk_right_click`, `metadesk_find`,
  `metadesk_focus`, `metadesk_focused`, `metadesk_key_combo`,
  `metadesk_node`, `metadesk_scroll`, `metadesk_set_value`,
  `metadesk_subtree`, `metadesk_type`, `metadesk_windows`.
- `metadesk_files_read` ends with `"eof": true` and a `sha256` equal to the
  `shasum` printed first.
- `metadesk_screenshot` ends `ready` with a saved PNG, or `too_large` with
  `width`, `height` and `geometry`. Write down `width` and `height` for
  step 41.
- `metadesk_audio_record` ends `ready` with `format` `wav`, 48000 Hz, 2
  channels, and a saved file.
- `metadesk_find` returns `"Unknown tool"`.

**Pass if:** all of the above hold with Accessibility off.
`grep -c 'accessibility tools omitted' "$Q/host.err"` prints at least `1`.

### 40. Revoke with the CLI

```sh
H access --socket "$Q/host.sock" revoke-features "$AGENT_NPUB" files-read; echo "exit=$?"
python3 "$TOOLS/md-mcp-call.py" "$Q/mcp-out" \
  'metadesk_files_open_read={"root":"out","path":"hello.txt"}' \
  -- "$HOSTX" mcp-proxy --key-file "$Q/agent.key" --no-sse http://127.0.0.1:7710/mcp
```

**You should see:** the row now reads `features_v1:screenshot,audio-record`,
then `exit=0`. The `tools:` line no longer lists any files tool, and the open
returns `{"state": "failed", "code": "denied", …}`.
**Pass if:** the agent can no longer read files, and the screenshot tools are
still listed.

### 41. `smoke-screenshot.py` on the real display

The probe needs a full-screen, high-entropy picture at the display's capture
size (the `width` × `height` from step 39), drawn without scaling or color
conversion. Note your current wallpaper, Dock and display color settings
first, so you can restore them.

1. Make the noise picture. Replace `W` and `H` with the values from step 39:

   ```sh
   python3 - "$Q/noise.png" W H <<'PY'
   import os, struct, sys, zlib
   out, w, h = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
   raw = b''.join(b'\0' + os.urandom(3 * w) for _ in range(h))
   def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
   open(out, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
       + chunk(b'IDAT', zlib.compress(raw, 1)) + chunk(b'IEND', b''))
   PY
   ```

2. **System Settings → Displays → Color profile**: choose **sRGB
   IEC61966-2.1**.
3. **System Settings → Wallpaper → Add Photo…**: choose `noise.png` (⇧⌘G,
   paste `echo "$Q"`), then set it to **Fill Screen**.
4. **System Settings → Desktop & Dock**: turn on **Automatically hide and
   show the Dock**. Hide desktop icons with
   `defaults write com.apple.finder CreateDesktop -bool false; killall Finder`.
5. Run the probe. Within the 8-second delay, press ⌥⌘H then ⌘H so only the
   desktop shows, and move the pointer to a corner:

   ```sh
   sleep 8; python3 "$WT/packaging/smoke-screenshot.py" "$HOSTX" http://127.0.0.1:7710/mcp "$Q/agent.key"; echo "exit=$?"
   ```

**You should see** (bring Terminal back afterwards):
`PASS: full frame WxH is over the PNG cap and reports its geometry` (or
`returned a N-byte PNG` on a small display), `PASS: region [...] returned a
N-byte PNG`, `PASS: near-cap [...] returned a N-byte PNG` (N between
5,100,001 and 5,242,880), and finally `PASS: installed mcp-proxy returned
screenshots sized to the host's display`, then `exit=0`.
**Pass if:** you get the final PASS line and `exit=0`. Notes:

- A `SKIP: near-cap case` line appears only on a display too small to hold
  one (under about 5.2 MB of RGB scanlines). Record it; it is not a FAIL.
- "PNG outside near-cap range: N bytes" or "not showing a high-entropy
  pattern" means the picture was scaled or color-converted. Check Fill
  Screen, the exact size and the sRGB profile, retry once, and record N.

Then restore the wallpaper, color profile and Dock setting, and run
`defaults delete com.apple.finder CreateDesktop; killall Finder` (or restore
your previous value).

## Part H: cleanup and revoking the privacy grants

### 42. Stop everything (T2)

```sh
host_stop; echo HOST-STOPPED
pgrep -fl metadesk
```

Quit the Manager (⌘Q). In T1, press Control-C and record the fixture's
counters line.

**You should see:** `HOST-STOPPED`, and `pgrep` prints nothing.
**Pass if:** no Metadesk process remains.

### 43. Revoke the privacy grants

```sh
tccutil reset ScreenCapture dev.metadesk.Metadesk
tccutil reset Accessibility dev.metadesk.Metadesk
tccutil reset ScreenCapture dev.metadesk.Manager
```

Then open **System Settings → Privacy & Security → Screen & System Audio
Recording** (and **Accessibility**, which macOS 27 calls **Device Control and
Data Access**) and remove any remaining **Metadesk** or `metadesk-host` entry
with **−**.

**You should see:** each `tccutil` line prints "Successfully reset …
approval status for dev.metadesk.…". `tccutil` works by bundle ID, but the
launchd host is a helper executable that macOS records by path, so its
entry (listed as **Metadesk**) may survive. `tccutil reset ScreenCapture
metadesk-host-…` fails with "No such bundle identifier", which is why the
manual removal is needed.
**Pass if:** neither list contains `metadesk-host` or Metadesk.

### 44. Remove the scratch folder

```sh
rm -rf "$HOME/md-qual-72z1.37"
```

**Pass if:** the folder is gone. Keep `app-int` and the dependency cache;
the build agent's records refer to them.

## Results

Fill in one row per step. Verdict is PASS, FAIL or BLOCKED; put the evidence
(exact prompt title, status text, exit code, hash match) in the notes.

| Step | Check | Verdict | Notes |
|---|---|---|---|
| 1 | Variables | | |
| 2 | Build identity (identifier, hashes) | | |
| 3 | No stale privacy entries | | |
| 4 | Relay and signers | | |
| 5 | Accounts, access, policies | | |
| 6 | Host launcher | | |
| 7 | Screen Recording prompt names the host (Metadesk Host) | | |
| 8 | Audio and MCP host without Accessibility | | |
| 9 | CLI before grant exits 4 | | |
| 10 | Manager connects | | |
| 11 | Host permissions in the Manager | | |
| 12 | Host Features rows | | |
| 13 | Client grants in the Manager | | |
| 14 | Agent grants with `access grant-features` | | |
| 15 | Manager open panel | | |
| 16 | Viewer video | | |
| 17 | Overlay controls | | |
| 18 | Live system audio and its row | | |
| 19 | Terminal confirmation | | |
| 20 | Terminal session and row | | |
| 21 | Shell child's privacy attribution | | |
| 22 | Stop one terminal | | |
| 23 | Stop the shell feature | | |
| 24 | Send file… (open panel) | | |
| 25 | Send onto an existing name | | |
| 26 | Cancel Send file… | | |
| 27 | Receive file… (save panel) | | |
| 28 | Receive onto an existing name | | |
| 29 | Cancel Receive file… | | |
| 30 | Typed-path Send | | |
| 31 | Typed-path Receive | | |
| 32 | Drag-and-drop upload | | |
| 33 | Files row and Stop | | |
| 34 | Screenshot save and Cancel | | |
| 35 | Export root lost while running | | |
| 36 | CLI transfers exit 0 | | |
| 37 | CLI existing names exit 3 | | |
| 38 | CLI refused or unreadable exit 4 and 6 | | |
| 39 | MCP feature tools without Accessibility | | |
| 40 | CLI revoke takes effect | | |
| 41 | `smoke-screenshot.py` on the real display | | |
| 42 | Everything stopped | | |
| 43 | Privacy grants revoked | | |
| 44 | Scratch folder removed | | |
