# macOS interactive qualification plan (md-72z1.37, macOS slice)

Steps that need a logged-in Aqua session and a person (or a computer-use
driver) to see windows and answer macOS privacy prompts. The agent that built
the app ran everything else; see [macos.md](macos.md). Each step gives the
command, the expected window or prompt, and the pass criterion. Record the
verdict and evidence for every step ID in `macos.md` under "Interactive
results" (no absolute personal paths, keys or screen contents).

**Ground rules**
- Only answer prompts that name the Metadesk app or `metadesk-host`. If a
  prompt names Terminal, `sh`, `launchd`, Python, Claude or any other app,
  **Deny** it and record it as a FAIL of the attribution check.
- Run the product from the staged copy below, never from `~/Documents`
  (reading files there from the bundle triggers extra Documents-folder
  prompts and confuses attribution).
- Every product process gets a private `HOME`; the desktop user's own
  Metadesk configuration, Keychain items and relays are never used.
- The product and the fixture use only loopback addresses.

## 0. Variables (Terminal window 1)

The built artifacts are in `<worktree>/qual-out/` (`Metadesk.app`,
`Metadesk Manager.app`, the DMG, `tools/`); the pinned dependency prefix the
fixture compiles against is in `~/Library/Caches/metadesk-md-72z1.37-macos/deps`.

```sh
WT='<absolute path of the qual/macos-release worktree>'
Q="$HOME/md-qual-72z1.37"
umask 077
mkdir -p "$Q"
cat > "$Q/vars.sh" <<VARS
WT='$WT'
Q='$Q'
DEPS="\$HOME/Library/Caches/metadesk-md-72z1.37-macos/deps"
APP="\$Q/Metadesk.app"; FW="\$Q/Metadesk.app/Contents/Frameworks"
HOSTX="\$Q/Metadesk.app/Contents/MacOS/metadesk-host"
CLIENTX="\$Q/Metadesk.app/Contents/MacOS/metadesk-client"
RELAY=ws://127.0.0.1:47110
umask 077
VARS
. "$Q/vars.sh"
ditto "$WT/qual-out/Metadesk.app" "$APP"
ditto "$WT/qual-out/Metadesk Manager.app" "$Q/Metadesk Manager.app"
cp "$WT/qual-out/tools/md-mcp-call.py" "$Q/"
codesign --verify --strict --deep "$APP" && codesign --verify --strict --deep "$Q/Metadesk Manager.app" && echo SIGNATURES-OK
```

Pass: `SIGNATURES-OK`. In every further Terminal window first run
`. "$HOME/md-qual-72z1.37/vars.sh"`.

## 1. Private relay and signers (Terminal window 1, stays running)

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

Expected: `fixture ready`. Leave it running (Control-C at the end prints its
counters).

## 2. Accounts, grants, policy (Terminal window 2)

```sh
. "$HOME/md-qual-72z1.37/vars.sh"
cat >> "$Q/vars.sh" <<'VARS'
j() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$Q/$1.json" "$2"; }
HOST_HEX=$(j host pubkey); HOST_NPUB=$(j host npub)
CLIENT_HEX=$(j client pubkey); CLIENT_NPUB=$(j client npub); AGENT_NPUB=$(j agent npub)
H() { env HOME="$Q/home-host" CFFIXED_USER_HOME="$Q/home-host" "$HOSTX" "$@"; }
C() { env HOME="$Q/home-client" CFFIXED_USER_HOME="$Q/home-client" "$@"; }
VARS
. "$Q/vars.sh"
mkdir -p "$Q/home-host" "$Q/home-client" "$Q/home-mgr" "$Q/saves"
H account add nip5f "$HOST_HEX" 'md-72z1.37 host'
NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H account bind-role host nip5f "$HOST_HEX"
C "$HOSTX" account add nip5f "$CLIENT_HEX" 'md-72z1.37 client'
NOSTR_SIGNER_SOCK="$Q/client/signer.sock" C "$HOSTX" account bind-role client nip5f "$CLIENT_HEX"
NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H access --relay "$RELAY" add "$CLIENT_NPUB" video,agent
NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H access --relay "$RELAY" add "$AGENT_NPUB" agent
NOSTR_SIGNER_SOCK="$Q/host/signer.sock" H access --relay "$RELAY" list

mkdir -m 700 "$Q/export" "$Q/drop"
printf 'exported by md-72z1.37\n' > "$Q/hello.tmp" && mv "$Q/hello.tmp" "$Q/export/hello.txt"
head -c 62914560 /dev/urandom > "$Q/big.tmp" && mv "$Q/big.tmp" "$Q/export/big.bin"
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

Pass: `access list` prints two lines, the client's hex key with `video,agent`
and the agent's with `agent` (verified by the agent with this exact block).

## 3. Host under launchd, so TCC sees the bundle (Terminal window 2)

A host started from Terminal is attributed to Terminal. The host is started
as a private launchd job whose program is the bundled executable itself (not
the `metadesk-host-agent` shell wrapper, which would make `/bin/sh` the
responsible process). It signs with the saved host role, whose NIP-5F
endpoint comes from `NOSTR_SIGNER_SOCK`: do not pass `--socket-signer`, which
replaces the saved role and makes `--mcp-allow-host-list` exit with
"needs a saved host role".

The release build signs `metadesk-host` ad hoc with the generated identifier
`metadesk-host-<hash>`; its designated requirement is its cdhash, so expect
privacy prompts and System Settings entries to say **metadesk-host**, and
expect any grant to stop matching after a rebuild (stable signed identity is
md-wdi3).

```sh
host_job() {  # host_job POLICY_NAME [EXTRA_HOST_ARG...]
  launchctl bootout "gui/$(id -u)/dev.metadesk.md-72z1-37-host" 2>/dev/null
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
  launchctl bootstrap "gui/$(id -u)" "$Q/host.plist"
}
MCP=(--with-stream --mcp-http 7710 --mcp-http-bind 127.0.0.1 --mcp-allow-host-list)
host_job policy-a
```

The agent verified this job with `--no-capture` (no privacy prompt):
`launchctl print gui/$(id -u)/dev.metadesk.md-72z1-37-host` shows
`state = running`, and `H access --socket "$Q/host.sock" features` reports
`files-read`, `files-write` and `shell` as `ready` and armed.

| ID | Expected | Pass criterion |
|---|---|---|
| I3.1 Screen Recording prompt | Within a few seconds of `host_job policy-a` (at the latest when the viewer connects in §5), macOS shows "“metadesk-host” would like to record this computer's screen and audio" (or names Metadesk), with **Open System Settings** and **Deny** | The prompt names `metadesk-host` / Metadesk, not Terminal, `sh`, `launchd`, Python or Claude. Record the exact title. Choose **Open System Settings** and turn on that entry under **Privacy & Security → Screen & System Audio Recording** (if macOS offers to quit and reopen it, choose **Later**) |
| I3.2 Accessibility for MCP | **Privacy & Security → Accessibility** → **+** → in the file dialog press ⇧⌘G, paste the value of `$HOSTX` (`echo "$HOSTX"`), **Open**, and turn the new `metadesk-host` entry on | Entry present and on. MCP in either mode needs the accessibility backend: without this grant `--mcp-http`/`--mcp` hosts log "host[mcp]: accessibility backend unavailable" and exit (verified by the agent) |
| I3.3 Restart after grants | `host_job policy-a`; `tail -5 "$Q/host.err"` | No new prompt; no "requires prior Screen Recording authorization"; no "accessibility permission not granted" |
| I3.4 System-audio permission | `host_job policy-b "${MCP[@]}"`, then `H access --socket "$Q/host.sock" features` | No new prompt: ScreenCaptureKit audio uses the same Screen & System Audio Recording grant and the audio backend never requests permission itself. `audio-live` and `audio-record` are `ready`/armed; `tail "$Q/host.err"` shows the MCP HTTP server listening on 127.0.0.1:7710. Record whether System Settings lists the host under a separate "System Audio Recording Only" list (it should not need to) |
| I3.5 Audio without grant (negative) | Only if I3.1 was denied: `host_job policy-b` | No prompt; `audio-live`/`audio-record` not ready; stderr says capture requires prior Screen Recording authorization |

From here on the host runs with `host_job policy-b "${MCP[@]}"`.

## 4. Manager: connect, Host Features, grants (computer-use)

```sh
open -n -a "$Q/Metadesk Manager.app" --env HOME="$Q/home-mgr" --env CFFIXED_USER_HOME="$Q/home-mgr"
```

| ID | Action | Expected | Pass criterion |
|---|---|---|---|
| I4.1 | Sidebar **This Computer** → disclosure **Use a custom management socket** → Socket field: the value of `$Q/host.sock` → **Connect** | Status connected; **Host**: "Running in a Terminal session." | Connected without error |
| I4.2 | Same page, **Permissions** → **Recheck Permissions** | **Screen Recording: Allowed** | The host (not the Manager) reports its own grant as Allowed: proof that TCC attributes the launchd host to the bundle |
| I4.3 | Same page, **Host Features** section | Rows `screenshot · ready · Armed`, `audio-live · ready · Armed`, `audio-record · ready · Armed`, `files-read · ready`, `files-write · ready`, `shell · ready`, armed rows with **Stop** | All six listed with these states |
| I4.4 | Sidebar **Access** → select the client's row → **Edit Access…** → tick **Take screenshots**, **Listen to live audio**, **Read exported files**, **Write files to drop folders**, **Open an interactive shell** → save | The shell box shows "This grant runs arbitrary commands as you." | The client's **Access** column lists the features |
| I4.5 | Same for the agent's row: tick **Take screenshots** and **Record audio** | | Agent row lists them |
| I4.6 | Manager menu **File → Import Hosts…** | Native **NSOpenPanel** opens | Panel opens; press **Cancel**; nothing imported (native open dialog check) |

## 5. Viewer, live audio and the terminal pane

Terminal window 3:

```sh
. "$HOME/md-qual-72z1.37/vars.sh"
NOSTR_SIGNER_SOCK="$Q/client/signer.sock" C "$CLIENTX" --host 127.0.0.1 --npub "$HOST_NPUB" \
  --relay "$RELAY" --timeout 10000 \
  --feature screenshot --feature audio-live --feature files-read --feature files-write --feature shell
```

| ID | Action | Expected | Pass criterion |
|---|---|---|---|
| I5.1 | Wait for the viewer window | A "Metadesk" window showing this Mac's desktop (mirror effect is expected) | Video updates; no prompt names the viewer |
| I5.2 | Press **F1** | Overlay: Phase connected; "Video: yes  Agent: yes  Input: no"; buttons **Unmute host audio**, **Open terminal…**, **Capture screenshot**, a **Files** section | All present |
| I5.3 | Play any sound on the Mac (for example `afplay /System/Library/Sounds/Glass.aiff` in Terminal window 2), then **Unmute host audio** | Sound is heard again through the viewer, delayed slightly; button becomes **Mute host audio**; Manager shows an `audio-live` operation row (viewer fingerprint, stream, host_to_viewer) | Audio plays; row present; **Mute host audio** removes the row |
| I5.4 | **Open terminal…** | Modal "Open host terminal?" with "This shell grants command execution as the host desktop user." and **Cancel** / **Open terminal** | Modal text matches |
| I5.5 | **Open terminal** → click the terminal pane → type `id -un; echo "$HOME"; tty` Return | Login shell prompt; output shows the desktop user, `…/md-qual-72z1.37/home-host`, a `/dev/ttys…` | Output correct; Manager shows `shell · Operation N · viewer <fingerprint> · stream · …` with **Stop** |
| I5.6 PTY TCC attribution (W5.4) | In the pane: `/usr/sbin/screencapture -x "$HOME/pty-shot.png"; echo rc=$?` | Either no prompt and `rc=0`, or a privacy prompt | Record exactly: whether a prompt appeared and the app it names; `rc`; then in Terminal window 2 `open "$Q/home-host/pty-shot.png"` and record whether the image shows windows (permission effective) or only the wallpaper (macOS's no-permission output). Do **not** allow a prompt naming anything other than Metadesk. Expected (POSIX launcher spawns the shell as the host's child with no responsibility disclaim): attributed to Metadesk, so it succeeds without a prompt |
| I5.7 | Manager: **Stop** on the shell operation row | Viewer pane ends with "Terminal stopped" (or "Host terminal failed"); the row disappears within ~2 s; `shell · ready` remains | Per-operation Stop ends only that terminal |
| I5.8 | Viewer: **Open terminal…** again, then Manager: **Stop** on the `shell · ready · Armed` feature row | Terminal ends; row becomes `shell · disabled`; **Open terminal…** disappears from the viewer | Feature Stop disarms shell for this host run |

## 6. Native save dialogs and the files status row

| ID | Action | Expected | Pass criterion |
|---|---|---|---|
| I6.1 | F1 → **Capture screenshot** → **Save screenshot…** | "Screenshot staged in memory (N bytes)", then an **NSSavePanel** titled "Save screenshot" proposing `screenshot.png` | Save into `md-qual-72z1.37/saves`; `file "$Q/saves/screenshot.png"` reports a PNG |
| I6.2 | Repeat, press **Cancel** in the panel | Status "Save cancelled" | No file written |
| I6.3 | F1 → **Files**: Root ID `out`, Relative path `hello.txt` → **Receive file…** | NSSavePanel "Save received file" proposing `hello.txt` | Saved file equals `$Q/export/hello.txt` (`cmp`) |
| I6.4 | Relative path `big.bin` → **Receive file…** → save; while the progress bar runs, look at Manager **This Computer** | Row `files-read · Operation N · viewer <fingerprint> · stream · host_to_viewer` with **Stop** | Row present while the transfer runs |
| I6.5 | Press that row's **Stop** | Viewer shows a cancelled/failed status; progress bar gone | No partial `big.bin` left in `saves`; row disappears |
| I6.6 | Drag `$Q/export/hello.txt` from Finder onto the viewer window; Root ID `drop`, Relative path `up.txt` → **Send file** | "hello.txt (23 bytes)" then **Send file** | `cmp "$Q/drop/up.txt" "$Q/export/hello.txt"`; a second **Send file** to `up.txt` is refused, never replacing it (the viewer has no open panel: uploads start by drag-and-drop) |
| I6.7 Root lost at runtime | `mv "$Q/export" "$Q/export-moved"` in Terminal window 2, then watch the `files-read` row; try **Receive file…** for `hello.txt` | Record the row's state and the receive error | Receive fails with an error status. If the row still says `ready`, record "no runtime readiness callback" (known open item in md-72z1.37); move the directory back afterwards |

## 7. Installed screenshot and audio smoke over MCP HTTP

`packaging/smoke-screenshot.py` needs a full-frame high-entropy PNG of
5,100,000 bytes to 5 MiB, that is about **1310 × 1320 capture pixels** with no
scaling. A physical Mac display cannot be set to that size: use a dedicated
virtual or dummy display set to 1310 × 1320 pixels showing a full-screen
random-noise image, start the host with `--capture-output id:N` for it
(`host_job policy-b "${MCP[@]}" --capture-output id:N`), and run:

```sh
python3 "$WT/packaging/smoke-screenshot.py" "$HOSTX" http://127.0.0.1:7710/mcp "$Q/agent.key"
```

| ID | Expected | Pass criterion |
|---|---|---|
| I7.1 | `PASS: installed mcp-proxy returned a N-byte PNG from the host` | The PASS line. Without a 1310 × 1320 display record BLOCKED (geometry), not FAIL |
| I7.2 Functional screenshot and audio record via HTTP | `python3 "$Q/md-mcp-call.py" "$Q/mcp-out" 'metadesk_screenshot={}' 'metadesk_audio_record={"duration_ms":2000}' -- "$HOSTX" mcp-proxy --key-file "$Q/agent.key" --no-sse http://127.0.0.1:7710/mcp` (play a sound during the recording) | The screenshot is `ready` (or `too_large` on a big display, with width/height/geometry) and the clip is `ready` with `format` `wav`, 48000 Hz, 2 channels; saved files listed with SHA-256 |
| I7.3 Revocation | Manager **Access** → agent row → **Edit Access…** → untick **Take screenshots** → repeat I7.2 | `metadesk_screenshot` is no longer listed / returns `denied`; audio still works |

## 8. Cleanup

```sh
launchctl bootout "gui/$(id -u)/dev.metadesk.md-72z1-37-host"
```
Quit the viewer and the Manager, Control-C the fixture (record its counters
line), then `rm -rf "$Q"`. In **System Settings → Privacy & Security →
Screen & System Audio Recording**, remove the Metadesk entry (select it, **−**).
