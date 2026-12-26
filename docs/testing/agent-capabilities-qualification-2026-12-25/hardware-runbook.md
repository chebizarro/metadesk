# Hardware qualification runbook — agent capabilities (md-72z1.37)

These checks need hardware that the shared development machines and VMs do
not have: two physical machines per platform pair, real speakers and a
high-frame-rate camera, a 6K/8K display, and a real Windows PC with
removable audio endpoints. Each check lists its setup, steps, the exact
command or MCP call, the pass criteria and where to record the result.

**Record every result** in
`docs/testing/agent-capabilities-qualification-2026-12-25/hardware-results.md`
(create it on the qualification branch on first use), one section per check
ID below, with: date, operator, both machines' OS/build/hardware, the
installed artifact name and SHA-256, `metadesk-host --version` and
`metadesk-client --version`, the exact commands, the verdict (PASS, FAIL or
BLOCKED with the reason) and the evidence (output lines, measurement tables,
SHA-256 of saved files). No absolute personal paths, keys, bunker URIs or
screen contents in that file. Keep raw camera footage and images outside the
repository.

## 0. Common setup

### 0.1 Artifacts

Install the release artifacts from one revision on every machine: the DMG
(`Metadesk.app`, `Metadesk Manager.app`), the Windows ARM64 MSI, and the
deb/RPM packages. Use the installed executables only:

| Platform | Host | Viewer |
|---|---|---|
| macOS | `/Applications/Metadesk.app/Contents/MacOS/metadesk-host` | `/Applications/Metadesk.app/Contents/MacOS/metadesk-client` |
| Windows | `%LOCALAPPDATA%\Programs\Metadesk\metadesk-host.exe` (per-user MSI) | `metadesk-client.exe` beside it |
| Linux | `/usr/bin/metadesk-host` | `/usr/bin/metadesk-client` |

On macOS, grant **Screen & System Audio Recording** to the installed host
identity first (see `macos-interactive-plan.md` §3), never to Terminal.

### 0.2 Identities, relay and grants

Use throwaway host, viewer and agent identities and a private relay, exactly
as in [e2e-runbook.md](../e2e-runbook.md) "Native observation helpers": run
`deploy/containers/reference/client-fixture.py` on one machine with
`--relay LAN_IP:PORT` and a NIP-5F signer per role, bind the host role with
`metadesk-host account add nip5f HEX` / `account bind-role host nip5f HEX`,
and pass the same `--relay ws://LAN_IP:PORT` to every account, access, host
and client command. On macOS the exact local commands are in
`macos-interactive-plan.md` steps 4–5.

Base capabilities come from `metadesk-host access --relay "$RELAY" add NPUB CAPS`.
**Feature grants** (`screenshot`, `audio-live`, `audio-record`, `files-read`,
`files-write`, `shell`) are edited on a running host. Use a Manager's
**Access** page (**Edit Access…**), or, on any host including Windows, the
owner-only CLI (md-lyku):

```sh
metadesk-host access [--socket PATH] grant-features NPUB files-read files-write
metadesk-host access [--socket PATH] show-features NPUB
```

The feature must be enabled by the host's capability policy, and granting
`shell` also needs `--i-understand-shell-runs-commands`. A stdio MCP client
gets its features from the policy's `stdio` list instead.

### 0.3 Capability policy

Each check names its policy file. Create it owner-only (`chmod 600` on POSIX;
on Windows in a profile directory only the user can read) and pass its
absolute path with `--capability-policy`. Policies are read once at startup.

### 0.4 stdio MCP driver

`md-mcp-call.py` (Appendix A) starts `metadesk-host ... --mcp`, lists tools,
runs the given tool calls in order, collects `pending` operations by handle,
and saves image/audio blocks to an output directory, printing only their size
and SHA-256. With `mcp-proxy` arguments instead of host options it drives an
HTTP host through the NIP-98 proxy. Save it outside the repository, for
example as `~/md-qual/md-mcp-call.py` (the macOS qualification also ships it
as `qual-out/tools/md-mcp-call.py`), and run it with Python 3.

MCP does not need the accessibility backend for the feature tools
(md-72z1.40). Without it, the host logs `host[mcp]: accessibility backend
unavailable (…); accessibility tools omitted, serving feature tools` and
serves screenshot, audio, files and shell. It still exits when the policy
enables no feature tool. The file tools' pending opens and reads are
collected or repeated automatically, and file data is saved like image
blocks.

## H1. Physical A/V latency (click-to-flash, W4.5)

Plan target: on a clean local route, **p95 live audio latency ≤ 250 ms** and
**p95 absolute A/V skew ≤ 100 ms**, with no growth over the run.

**Setup**
- Host and viewer are two physical machines on the same wired switch. Run it
  once per host platform (macOS, Windows, Linux) with any viewer platform.
- Viewer: built-in or wired speakers at moderate volume. Host: plug in wired
  headphones and lay them away from the camera, so the camera hears only the
  viewer's speaker. Do not mute the host output device.
- A phone or camera recording at **240 fps** with audio, on a tripod, framing
  both displays. Quiet room. Turn off Night Shift/True Tone and notifications.
- The fixture video, made once with FFmpeg (1 s period: a 50 ms white flash
  and a 10 ms 2 kHz click, starting together):

  ```sh
  ffmpeg -f lavfi -i "color=c=black:s=1280x720:r=60:d=120" \
    -f lavfi -i "aevalsrc=0.8*sin(2*PI*2000*t)*lt(mod(t\,1)\,0.010):s=48000:c=stereo:d=120" \
    -vf "format=yuv420p,geq=lum='if(lt(mod(T\,1)\,0.050)\,235\,16)':cb=128:cr=128" \
    -c:v libx264 -preset veryfast -crf 18 -c:a aac -b:a 192k -shortest clickflash.mp4
  ```
- Host policy `h1-policy.json`:
  macOS `{"v":1,"enabled":["audio-live"],"audio_source":"system"}`,
  Windows `{"v":1,"enabled":["audio-live"],"audio_source":"default"}`,
  Linux `{"v":1,"enabled":["audio-live"],"audio_source":"default"}`.
- Grants: viewer `video` (base) plus feature `audio-live` (Manager Access page or `access grant-features`).

**Steps**
1. Host (a qualified local indicator and Stop are required for `audio-live`):
   ```sh
   metadesk-host --attended --management-socket "$HOST_SOCK" \
     --capability-policy "$PWD/h1-policy.json" --relay "$RELAY" \
     --socket-signer "$HOST_SIGNER" --no-input
   ```
   Check `metadesk-host access --socket "$HOST_SOCK" features` lists
   `audio-live` as `ready` and armed.
2. Viewer:
   ```sh
   metadesk-client --host "$HOST_IP" --npub "$HOST_NPUB" --relay "$RELAY" \
     --socket-signer "$CLIENT_SIGNER" --feature audio-live --timeout 10000
   ```
   Press F1 and choose **Unmute host audio**. Close the overlay.
3. On the host play `clickflash.mp4` full screen (QuickTime Player, Films &
   TV, mpv) so the flash is visible on both displays.
4. Record 60 s of 240 fps video. Wait 30 s, then record a second 60 s clip
   to check for growth.
5. Cut each clip to the regions of interest and extract metadata (adjust
   `crop=w:h:x:y` to each display's rectangle in the camera frame):
   ```sh
   ffmpeg -i clip.mov -vf "crop=400:300:100:200,signalstats,metadata=print:key=lavfi.signalstats.YAVG:file=host-flash.txt" -an -f null -
   ffmpeg -i clip.mov -vf "crop=400:300:900:200,signalstats,metadata=print:key=lavfi.signalstats.YAVG:file=viewer-flash.txt" -an -f null -
   ffmpeg -i clip.mov -af "asetnsamples=n=48,astats=metadata=1:reset=1,ametadata=print:key=lavfi.astats.Overall.Peak_level:file=viewer-click.txt" -vn -f null -
   python3 av-latency.py host-flash.txt viewer-flash.txt viewer-click.txt
   ```
   `av-latency.py` is Appendix B. Audio latency is measured from the host's
   flash (which starts with the click at the source) to the viewer's click,
   so it includes the host display's own latency (a few ms): note it.

**Pass criteria**
- At least 20 paired events per clip.
- `p95 audio` ≤ 250 ms and `p95 |skew|` ≤ 100 ms in both clips.
- The second clip's p95 audio latency is not more than 20 ms above the
  first clip's (no growth).
- Video keeps playing if you choose **Mute host audio** mid-run.

**Record** the two summary lines, the host/viewer/camera details and the
crop rectangles under H1 in `hardware-results.md`, per host platform.

## H2. Static 6K/8K oversized-region screenshot (md-72z1.34)

A full frame from a source over the PNG/pixel limits must fail with
`too_large` (with width, height and geometry) and a region must then succeed
from the cached frame **on a static screen**. Run it on macOS, Windows and
Linux.

**Setup**
- A real 6K (for example 6016 × 3384) or 8K (7680 × 4320) display, set to its
  native pixel resolution (macOS: the HiDPI mode whose backing store is the
  native size; record the reported `width`/`height`). Make it the primary
  display or pass `--capture-output`.
- A **static** screen: a still, full-screen high-entropy image, no clock, no
  cursor movement, Do Not Disturb on. Nothing may change during the calls.
- Policy `h2-policy.json`: `{"v":1,"enabled":["screenshot"]}` (stdio gets
  `screenshot` because the `stdio` list is absent).
- Linux: a GNOME/KDE session with the ScreenCast portal; approve the local
  portal dialog at host start (this is the local arming step).

**Steps** (standalone stdio host; then repeat with `--with-stream` added to
the host arguments for co-host mode)
```sh
python3 ~/md-qual/md-mcp-call.py h2-out \
  'metadesk_screenshot={}' \
  'metadesk_screenshot={"geometry":"@geometry","region":"@region:0,0,2048,2048"}' \
  'metadesk_screenshot={"geometry":"@geometry","region":"@region:-2048,-2048,2048,2048"}' \
  -- "$HOST_EXE" --no-input --capability-policy "$PWD/h2-policy.json"
```
On Windows run the same with `py -3` and `metadesk-host.exe`; on Linux add
nothing else (the host uses the session's portal).

**Pass criteria**
- `tools:` includes `metadesk_screenshot`, `metadesk_screenshot_get`,
  `metadesk_capability_cancel`.
- Call 1 prints `"state": "failed"`, `"code": "too_large"`, a `width` and
  `height` equal to the display's capture size (≥ 6016 × 3384) and a
  `geometry`.
- Calls 2 and 3 print `"state": "ready"` with `region` equal to the requested
  rectangles, each saving a PNG of exactly 2048 × 2048 pixels (check with
  `sips -g pixelWidth -g pixelHeight` / `file`) of at most 5 MiB.
- Calls 2 and 3 complete within the 2 s work deadline while the screen stays
  static (no `timeout` or `unavailable`), and report the same `capture_ns`.
- The two PNGs show the top-left and bottom-right corners of the still image.

**Record** the three printed metadata lines (no pixels), PNG sizes and
SHA-256, display model and mode under H2 per platform and mode.

## H3. Native file paste across two real machines

Clipboard file copy/paste between the host's and the viewer's native file
managers, both directions, on each platform pair.

**Pairs** (viewer → host and host → viewer each): macOS ↔ macOS,
macOS ↔ Windows (both roles each way), Windows ↔ Windows. Linux has no file
clipboard backend in this build: for every pair with a Linux end, the check is
that the viewer or host reports the clipboard file feature as unavailable
explicitly (no silent success, no partial file).

**Setup**
- Host drop root: an empty, owner-only directory on a local volume (macOS
  `mkdir -m 700 ~/md-drop`; Windows a new folder in the user profile; use the
  physical path). Export files: any small files the desktop user can read.
- Host policy `h3-policy.json`:
  `{"v":1,"enabled":["files-read","files-write"],"write_roots":[{"id":"drop","path":"/ABS/md-drop"}],"clipboard_drop":"drop"}`
  (Windows: `"path":"C:/Users/NAME/md-drop"`).
- Grants for the viewer: base `video,input,clipboard`
  (`metadesk-host access --relay "$RELAY" add "$CLIENT_NPUB" video,input,clipboard`)
  and features `files-read,files-write` (Manager Access page or `access grant-features`).
- Test files: `a.txt` (1 KiB), `b.bin` (10 MiB random), a file with a
  non-ASCII name (`résumé.txt`), and a 70 MiB file for the limit check.

**Steps**
1. Host: `metadesk-host --capability-policy "$PWD/h3-policy.json" --relay "$RELAY" --socket-signer "$HOST_SIGNER"`.
2. Viewer: `metadesk-client --host "$HOST_IP" --npub "$HOST_NPUB" --relay "$RELAY" --socket-signer "$CLIENT_SIGNER" --clipboard both --feature files-read --feature files-write`.
3. Viewer → host: select `a.txt`, `b.bin` and `résumé.txt` in the viewer
   machine's Finder/Explorer, copy (⌘C / Ctrl+C); click into the viewer
   window on the host's Finder/Explorer showing any folder and paste
   (⌘V / Ctrl+V).
4. Host → viewer: in the viewer window, copy the same three files in the
   host's file manager; on the viewer machine paste into a local folder.
5. Limit: copy the 70 MiB file in either direction.

**Pass criteria**
- Step 3: the three files appear in the host's `md-drop` (the drop root, not
  the folder pasted into, unless that is the drop root) with identical
  SHA-256 (`shasum -a 256` / `Get-FileHash`) and the exact names; no existing
  name is replaced (paste twice: the second batch gets distinct names or is
  refused, never overwrites).
- Step 4: the three files paste on the viewer machine with identical SHA-256.
- Step 5: the viewer shows "Clipboard offer exceeds 64 MiB; use Send/Receive"
  (or the 64-files message) and nothing is published.
- The host's `access features` (or Manager **This Computer → Host Features**)
  lists the transfer while it runs, with owner and direction, and nothing
  after it finishes.

**Record** per pair and direction: file hashes on both ends, the pasted-to
locations and any notice text, under H3.

## H4. Installed GUI-to-GUI file transfer (Send/Receive)

The viewer's F1 **Files** panel with native open/save dialogs, between the
installed apps on two machines, for each platform pair (macOS, Windows, Linux
in both roles; Linux uses the portal file chooser).

**Setup** — as H3, plus an export root:
`{"v":1,"enabled":["files-read","files-write"],"read_roots":[{"id":"out","path":"/ABS/md-out"}],"write_roots":[{"id":"drop","path":"/ABS/md-drop"}]}`.
Put `report.pdf` (any 1–60 MiB file) in `md-out` by finishing it elsewhere and
renaming it in. Viewer features: `--feature files-read --feature files-write`.

**Steps**
1. Start host and viewer as in H3 (without `--clipboard`).
2. Receive: in the viewer press F1; under **Files** enter Root ID `out`,
   Relative path `report.pdf`, choose **Receive file…**. The native save
   dialog ("Save received file") opens; save to the Desktop.
3. Send: enter Root ID `drop`, choose **Send file…** (Cmd/Ctrl+Shift+O while
   the controls are shown) and pick a local file in the native open dialog
   (`NSOpenPanel`, `IFileOpenDialog` or the portal chooser). Set Relative
   path `sent.bin` and choose **Send**. Repeat once with drag-and-drop onto
   the viewer window and Relative path `dropped.bin`.
4. Repeat step 2 and press Cancel in the save dialog; repeat step 3 and press
   **Cancel file transfer** while the progress bar runs.
5. Try Relative path `../etc/passwd` and a 65 MiB file (viewer limit 64 MiB).
6. Without the dialogs: on the viewer machine run
   `metadesk-client --npub "$HOST_NPUB" --relay "$RELAY" --receive-file out/report.pdf --save-as ./report-cli.pdf`
   and `metadesk-client --npub "$HOST_NPUB" --relay "$RELAY" --send-file ./local.bin --to drop/cli.bin`,
   then run each again.

**Pass criteria**
- Step 2: the saved file's SHA-256 equals the host's `report.pdf`.
- Step 3: `md-drop/sent.bin` and `md-drop/dropped.bin` appear with the
  sender's SHA-256. A second send to the same name is refused with a
  suggested free name, rather than replacing the file.
- Step 4: "Save cancelled" / a cancelled status; no partial file in either
  location (staging entries are cleaned up).
- Step 5: refused with an error status; nothing written outside the roots.
- Step 6: exit 0 for both first runs with matching SHA-256; both repeats
  exit 3 and change nothing.
- The Manager or `access features` shows each transfer with direction while
  active.

**Record** per pair: hashes, statuses shown in the overlay, under H4.

## H5. WASAPI endpoint removal, default change and session lock (real Windows PC)

On a real Windows 11 ARM64 PC (or x64 if that is what the MSI targets) with
at least two render endpoints, one removable (USB or Bluetooth headset).
Also investigate the earlier VM observation: after a reopen, two of three
live runs reported 1–3 *flagged* (not silent) discontinuities.

**Expected behavior** (host code and `docs/access.md`): the selected endpoint
is pinned at startup. Removal or deactivation of that endpoint, a default
change while `audio_source` is `"default"`, and session lock, logoff or
console/remote disconnect all mark the audio source lost. It is not re-armed
or followed: audio readiness is withdrawn until a local restart, an
in-flight recording fails with `source_lost`, and video keeps working.

**Setup**
- Find endpoint IDs: `Get-PnpDevice -Class AudioEndpoint | Format-List FriendlyName,InstanceId`
  (the WASAPI ID is the `{0.0.0.00000000}.{GUID}` part of `InstanceId`).
- Policies: `h5-default.json` `{"v":1,"enabled":["audio-record","audio-live"],"audio_source":"default"}`
  and `h5-usb.json` with `"audio_source":"{0.0.0.00000000}.{USB-ENDPOINT-GUID}"`.
- Play continuous audio (a long music file) on the endpoint under test.

**Steps** (stdio MCP; run each case on a freshly started host)
1. Baseline, 10 s WAV clips:
   ```powershell
   py -3 $HOME\md-qual\md-mcp-call.py h5-base 'metadesk_audio_record={"duration_ms":10000}' 'metadesk_audio_record={"duration_ms":10000,"format":"ogg-opus"}' -- "$env:LOCALAPPDATA\Programs\Metadesk\metadesk-host.exe" --no-input --capability-policy "$PWD\h5-default.json"
   ```
   Do not add `--no-capture`: it disables the system-audio source as well.
   Steps 2–4 use the same command with one 10 s clip and the policy named.
2. Removal: start a 10 s clip with `h5-usb.json` and unplug the USB headset
   (or turn off the Bluetooth one) 3 s in.
3. Default change: start a 10 s clip with `h5-default.json` and change the
   default output in Settings → System → Sound 3 s in.
4. Session lock: start a 10 s clip and press Win+L 3 s in; unlock after 10 s.
5. Video survival: repeat 2–4 with a viewer connected (`--feature audio-live`,
   F1 → **Unmute host audio**) and check the video keeps updating.
6. Reopen: after each loss, restart the host and record three consecutive
   10 s clips. Count discontinuities: the clip metadata and host stderr report
   flagged discontinuities; also inspect the WAV for gaps (Audacity
   Analyze → Find Clipping / silence finder, or compare against the source).

**Pass criteria**
- Step 1: both clips `ready`, `duration_ms` 10000, WAV 48 kHz stereo, no
  discontinuity flags.
- Steps 2–4: the clip fails with `source_lost` (not a truncated `ready`), the
  host logs the loss once, `access features` shows the audio features no
  longer ready, a new `metadesk_audio_record` call returns `unavailable`, and
  nothing re-arms while the host keeps running. The host does not crash.
- Step 5: video continues; the viewer reports audio stopped, not a hang.
- Step 6: after restart, three clips with **zero** flagged discontinuities on
  real hardware. If flags recur, record the count, the endpoint/driver, and
  the host stderr lines, and file a follow-up with that evidence.

**Record** each case's printed metadata, the stderr loss line, and the
discontinuity counts under H5.

## Appendix A — `md-mcp-call.py`

Save as `~/md-qual/md-mcp-call.py`. Requires Python 3.8+.

```python
#!/usr/bin/env python3
"""Drive a metadesk-host stdio MCP server through a fixed list of tool calls.

usage: md-mcp-call.py OUTDIR [TOOL[=JSON] ...] -- HOST_EXECUTABLE HOST_ARG ...
`--mcp` is appended to the host arguments, unless they run `mcp-proxy` (the
NIP-98 stdio client of an HTTP host), which is used as given.
A `pending` reply with a handle is collected with the tool's `_get` (or
`_status`) companion, honoring `retry_after_ms`; a `pending` file read or
commit is repeated as the API requires. Binary content blocks and file
`data` are saved to OUTDIR and printed as size + SHA-256, never inline. In JSON
arguments "@geometry" and "@handle" become the last returned geometry and
handle, and "@region:X,Y,W,H"
a region of the last returned source size (negative X/Y count from the
right/bottom edge).
"""
import base64, hashlib, json, re, subprocess, sys, time
from pathlib import Path

COLLECT = {'metadesk_screenshot': 'metadesk_screenshot_get',
           'metadesk_audio_record': 'metadesk_audio_record_get',
           'metadesk_files_stat': 'metadesk_files_read_status',
           'metadesk_files_open_read': 'metadesk_files_read_status',
           'metadesk_files_open_write': 'metadesk_files_write_status'}
# Tools whose `pending` reply means "send the same request again".
REPEAT = {'metadesk_files_read', 'metadesk_files_write', 'metadesk_files_commit_write'}


def main(argv):
    if '--' not in argv or argv.index('--') < 1:
        sys.exit(__doc__)
    split = argv.index('--')
    out, calls, host = Path(argv[0]), argv[1:split], argv[split + 1:]
    out.mkdir(parents=True, exist_ok=True)
    command = host if 'mcp-proxy' in host else host + ['--mcp']
    proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    ident = 0

    def rpc(method, params=None, notify=False):
        nonlocal ident
        msg = {'jsonrpc': '2.0', 'method': method, 'params': params or {}}
        if not notify:
            ident += 1
            msg['id'] = ident
        proc.stdin.write(json.dumps(msg) + '\n')
        proc.stdin.flush()
        if notify:
            return None
        while True:
            line = proc.stdout.readline()
            if not line:
                sys.exit(f'{method}: host closed stdout (exit {proc.wait()})')
            reply = json.loads(line)
            if reply.get('id') == ident:
                return reply
            print('notification:', json.dumps(reply)[:300], flush=True)

    rpc('initialize', {'protocolVersion': '2025-03-26', 'capabilities': {},
                       'clientInfo': {'name': 'md-qual', 'version': '1'}})
    rpc('notifications/initialized', notify=True)
    tools = sorted(t['name'] for t in rpc('tools/list')['result']['tools'])
    print('tools:', ' '.join(tools), flush=True)
    geometry, size, handle, saved = None, None, None, 0
    for call in calls:
        name, _, raw = call.partition('=')
        def region(m):
            x, y, w, h = map(int, m[1].split(','))
            return json.dumps([x % size[0] if x < 0 else x, y % size[1] if y < 0 else y, w, h])
        raw = re.sub(r'"@region:(-?\d+,-?\d+,\d+,\d+)"', region, raw.replace('"@geometry"', json.dumps(geometry)).replace('"@handle"', json.dumps(handle)))
        args = json.loads(raw or '{}')
        reply = rpc('tools/call', {'name': name, 'arguments': args})
        while True:
            result = reply.get('result', {})
            meta = json.loads(result['content'][0]['text']) if result.get('content') else reply
            if isinstance(meta, dict) and meta.get('geometry'):
                geometry = meta['geometry']
            if isinstance(meta, dict) and meta.get('handle'):
                handle = meta['handle']
            if isinstance(meta, dict) and meta.get('width') and meta.get('height'):
                size = (meta['width'], meta['height'])
            for block in result.get('content', [])[1:]:
                data = base64.b64decode(block['data'], validate=True)
                saved += 1
                path = out / f'{saved:02d}-{name}.{block["mimeType"].split("/")[1]}'
                path.write_bytes(data)
                meta[f'saved_{saved}'] = f'{path} {len(data)} bytes sha256={hashlib.sha256(data).hexdigest()}'
            if isinstance(meta, dict) and isinstance(meta.get('data'), str):
                data = base64.b64decode(meta.pop('data'), validate=True)
                saved += 1
                path = out / f'{saved:02d}-{name}.bin'
                path.write_bytes(data)
                meta[f'saved_{saved}'] = f'{path} {len(data)} bytes sha256={hashlib.sha256(data).hexdigest()}'
            print(f'{name}:', json.dumps(meta), flush=True)
            if not (isinstance(meta, dict) and meta.get('state') == 'pending'
                    and (name in COLLECT or name in REPEAT)):
                break
            time.sleep(meta.get('retry_after_ms', 100) / 1000)
            if name in REPEAT:
                reply = rpc('tools/call', {'name': name, 'arguments': args})
            else:
                reply = rpc('tools/call', {'name': COLLECT[name], 'arguments': {'handle': meta['handle']}})
    proc.stdin.close()
    sys.exit(proc.wait())


if __name__ == '__main__':
    main(sys.argv[1:])
```

## Appendix B — `av-latency.py`

```python
#!/usr/bin/env python3
"""Pair click/flash onsets from ffmpeg metadata files and report p95 values.

usage: av-latency.py HOST_FLASH.txt VIEWER_FLASH.txt VIEWER_CLICK.txt
Flash files hold lavfi.signalstats.YAVG per camera frame, the click file
lavfi.astats.Overall.Peak_level per 1 ms window. An onset is the first sample
above the midpoint (flash) or -30 dBFS (click) after 300 ms below it.
"""
import math, re, sys


def series(path, key):
    t, out = None, []
    for line in open(path):
        if m := re.search(r'pts_time:([0-9.]+)', line):
            t = float(m[1])
        elif key in line and t is not None:
            value = line.split('=', 1)[1].strip()
            out.append((t, -math.inf if value in ('-inf', 'nan') else float(value)))
    return out


def onsets(samples, threshold):
    found, quiet_since = [], None
    for t, v in samples:
        if v < threshold:
            quiet_since = t if quiet_since is None else quiet_since
        elif quiet_since is not None and t - quiet_since >= 0.3:
            found.append(t)
            quiet_since = None
        else:
            quiet_since = None
    return found


def p95(values):
    ordered = sorted(values)
    return ordered[max(0, math.ceil(0.95 * len(ordered)) - 1)]


def main(host, viewer, click):
    flashes = [series(p, 'YAVG') for p in (host, viewer)]
    h, v = (onsets(s, (min(x for _, x in s) + max(x for _, x in s)) / 2) for s in flashes)
    a = onsets(series(click, 'Peak_level'), -30.0)
    rows = []
    for start in h:
        nv = next((x for x in v if 0 <= x - start < 1.0), None)
        na = next((x for x in a if 0 <= x - start < 1.0), None)
        if nv is not None and na is not None:
            rows.append((start, (nv - start) * 1000, (na - start) * 1000, (na - nv) * 1000))
    for row in rows:
        print('host flash %.3f s: video %.0f ms, audio %.0f ms, A/V skew %+.0f ms' % row)
    if len(rows) < 20:
        sys.exit(f'only {len(rows)} paired events; need at least 20')
    print(f'events={len(rows)} p95 video={p95([r[1] for r in rows]):.0f} ms '
          f'p95 audio={p95([r[2] for r in rows]):.0f} ms p95 |skew|={p95([abs(r[3]) for r in rows]):.0f} ms')


if __name__ == '__main__':
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:])
```
