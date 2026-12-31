# Computer use desktop eval

This is an OSWorld-style smoke benchmark on a **disposable, single-display
desktop**, using deterministic action traces instead of a model API.
It drives the production `metadesk_computer` tool over stdio. It does not
qualify Claude Code, Codex, Gemini CLI, Cursor, VS Code, proxy/HTTP, or a
particular model. Keep secrets, real files, and other applications out of
the test display.

| Task | Pass condition in the fixture, independent of MCP input submission |
|---|---|
| Open an app | Desktop launcher opens the Notes fixture app with its editor |
| Fill a form | Intake accepts both exact values (`Ada`, `MD42`) |
| Drag a file | Dropping `note.txt` into Archive moves a real file in a per-trial temporary directory, preserving contents |
| Navigate a menu | Actions → View → Compact events occur in that order and Compact is selected |
| Scroll and click | A real wheel event reveals the next catalog page, then the item is activated |

The isolated Chromium window runs the fixture desktop and apps from a
nonce-scoped loopback origin. No downloads or internet services are used by the
fixtures. The deterministic trace uses `normalized_1000` coordinates on the
full-screen viewport. The runner checks the captured extent against the
fixture viewport and checks two per-trial visual markers before input. It
also checks browser focus and the focused field before typing, rebinds each *replay step* to its own latest
screenshot, and waits for ordered fixture events with a deadline. Refusals,
mismatched geometry, and missing evidence fail the trial; input is not retried.
The fixture destinations and trace are benchmark ground truth, not model
predictions.

## Offline (normal CI)

```sh
python3 tools/e2e/computer-use/eval.py --self-test
meson test -C build 'Computer use desktop eval self-test'
```

This exercises five tasks in both modes against recorded observation fixtures and fixture
outcome checks, including exact file movement, negative form values, refusal, marker and focus checks,
missing evidence, invalid image/viewport geometry, stale targets, and stdio request correlation.
It does not start a browser or inject native input.

## Live replay (opt in)

Use a fresh VM or private compositor, not a workstation desktop. Provision a
Chromium-family executable, one unoccluded output, the normal OS capture/input
permissions, and a screenshot-enabled Metadesk build. For macOS, these are the
VM user’s Screen Recording and Accessibility grants. Do not connect an
untrusted agent or share the session bus, display sockets, or user profile of
your workstation. The runner starts a private browser profile and a host per
trial using `--mcp --mcp-computer` and a temporary screenshot capability policy;
that command does not bypass the platform/host consent workflow.

```sh
meson configure build -Dcomputer_use_eval=true
meson compile -C build
export MD_COMPUTER_EVAL_ISOLATED=1
export MD_COMPUTER_EVAL_BROWSER=/absolute/path/to/chromium
meson test -C build -v 'Computer use desktop eval'
```

The isolation variable is a deliberate opt-in, not a sandbox. Live replay
currently requires POSIX process-group cleanup; use the offline suite on
Windows. Even when
registered, the live test skips with code 77 unless it is set. Pass
`--host-arg=...` / `--browser-arg=...` for platform-specific launch options.
For JSONL output, trial counts, or a focused replay, invoke the runner directly.
The runner defaults to a 540-second whole-run deadline (override via
`--deadline` when running directly) and closes the host stdio on SIGTERM.

```sh
python3 tools/e2e/computer-use/eval.py \
  --host "$PWD/build/metadesk-host" --mode pixel --trials 3 \
  --task fill-form --task scroll-and-click > computer-use-results.jsonl
```

### Linux reference path

The [reference Sway/PipeWire session](../../deploy/containers/reference/video-validation.md)
provides a single headless output and portal capture. Build Metadesk with
`-Dwayland_input=true`; use an explicit Wayland input socket, not the uinput
fallback. In a matching isolated reference environment, provision a native
Wayland Chromium and use the existing `sway-session.sh` as the session
launcher. Example **consumer command** after that launcher has set
`WAYLAND_DISPLAY` and `XDG_RUNTIME_DIR`:

```sh
MD_COMPUTER_EVAL_ISOLATED=1 python3 /checkout/tools/e2e/computer-use/eval.py \
  --host /opt/metadesk/bin/metadesk-host --browser /usr/bin/chromium \
  --browser-arg=--ozone-platform=wayland \
  --host-arg=--input-backend --host-arg=wayland \
  --host-arg=--input-wayland-display --host-arg="$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY"
```

Allow capture on the isolated output with the reference session's
`MD_VIDEO_CONSENT=allow-isolated-output`. For container runs, use names/tags
beginning `md-cu-` and label both build and run with `md-cu=1`. Use a private
session and network namespace, do not mount any real desktop sockets or grant
uinput, and remove the container and test image after qualification.

### Hybrid and reporting

Enable accessibility on the test desktop, including its AT-SPI session on Linux.
Choose `--mode hybrid` in the direct runner, or pass the arguments through
Meson:

```sh
meson test -C build -v 'Computer use desktop eval' --test-args='--mode hybrid'
```

Hybrid replay captures via `observe`, matches each recorded selector against
a unique fixture mark, and sends its ID with that observation's screenshot ID.
Drag destinations use a mark; the drag's start remains an explicit recorded
point, as required by the MCP schema. For comparable image counts, action
calls suppress their automatic screenshot and the next `observe` follows
the fixture's expected interaction event when one is defined. Missing or
ambiguous marks, truncated mark lists, unavailable accessibility, and stale/moved target errors
fail the trial without retrying the action or falling back to pixels.

Reports for either mode include:

- success plus the task, trial, driver and OS;
- action steps attempted (initial observation excluded), MCP calls, images and
  elapsed time; hybrid reports additionally count observations, marks and
  truncated observations;
- decoded PNG bytes, base64 bytes and a reproducible image-token **estimate**
  of one token per 32×32 image patch, rounded up per axis. This is not measured
  vendor usage or a billing estimate.

The last JSON line contains the aggregate success rate. A failed trial yields a
nonzero exit and preserves its error and, if the host supplied it, injection
status. Reports do not store screenshots, private data, or model credentials.
