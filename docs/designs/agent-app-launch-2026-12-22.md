# Agent application launch and unattended host start (md-uf86): Design

Date: 2026-12-22. Status: **design only, nothing implemented.** Baseline: branch
`hardening`, tip `8129a78`. Not part of `v0.1.0-alpha.6`.

This is a desk study. I did not run builds or tests, and I did not connect to the
VMs, a relay or `gnome-dev`. Claims about current code cite file and function.
Claims about operating-system behaviour that I did not check in this repository
are marked **(unverified)**.

## 1. Context and scope

The owner wants agents to run applications on VMs for automated user-interface
testing. Today an agent can only act on what is already on screen:

- The action vocabulary is fixed at nine verbs (`action_map` in
  `src/core/action.c`): click, dbl_click, right_click, type, key_combo, scroll,
  focus, set_value, screenshot. `md_action_parse()` rejects anything else.
- MCP registers those nine plus five read tools (`tool_defs` and
  `md_mcp_register_tools()` in `src/core/mcp_tools.c`).
- There is no way to start a process, and there is no supported way to get an
  agent-serving host running on a logged-in desktop without a person.

On 2026-12-22 a Windows trial needed the owner to double-click a launcher, and
`tools/win/run-interactive.ps1` reached the desktop but could not leave a host
running (`WinError 5 Access is denied`). Section 7 explains why.

The document settles:

1. the launch operation and its results;
2. how launching is authorised;
3. the threats;
4. how each platform starts the process;
5. unattended host start;
6. the testing workflow end to end;
7. phasing;
8. open questions for the owner.

### 1.1 Facts the design depends on

| Fact | Where |
|---|---|
| Capabilities are a closed five-token vocabulary, in canonical order `video,agent,input,monitor,clipboard`. | `cap_table` in `src/core/session.c`; `cap_names[]` and `md_nostr_parse_caps()` in `src/core/nostr.c`; `capability()` in `src/core/managed_store.c` |
| An unknown token in a private allowlist grant gives that principal **zero**. An unknown token in a `session_request` capability array fails the parse. | `md_nostr_parse_caps()`; `parse_capability_array()` in `src/core/session.c`; `docs/access.md` "Private allowlist grant format v1" |
| Stream gates: actions need AGENT+INPUT, raw input needs INPUT, and each control operation checks its own bit. | `handle_client_packet()` in `src/host/main.c` (`needed = MD_CAP_AGENT \| MD_CAP_INPUT` for `MD_PKT_ACTION`) |
| A failed stream action sends **nothing** back. The host only enqueues a tree or delta when `md_agent_action_update()` returns one. | `handle_client_packet()`, case `MD_PKT_ACTION`; `agent_execute_locked()` in `src/core/agent.c` |
| The host **closes the stream** on an unknown `MD_PKT_SESSION_CONTROL` type. Only `monitor` and `quality` are understood; anything else falls into the quality check and closes. | `handle_client_packet()`, case `MD_PKT_SESSION_CONTROL` |
| MCP tool gating is per principal. Host-allowlist NIP-98 principals get their live `v1:` grant. Static npub, bearer, credential-less loopback and stdio get "all". | `docs/mcp-auth.md` "Per-principal tool capabilities (md-5km)"; `.required_caps` in `md_mcp_register_tools()` |
| Losing INPUT releases held buttons and keys without needing a grant ("No grant is needed to undo our own injections"). | `host_release_input()` and `host_watch_connection_policy()` in `src/host/main.c`; `md_input_release_held()` in `src/core/input.c` |
| `--managed` is a video-host mode and **refuses** `--mcp`/`--mcp-http` with exit 78. | `main()` in `src/host/main.c` ("--managed is a video host mode, not an MCP transport") |
| Supervised per-user host units already ship on all three platforms: a Windows logon task, a systemd user unit and a macOS LaunchAgent. None is enabled silently. | `packaging/windows/host-task.ps1`, `Metadesk.wxs` `HostLogon`; `packaging/linux/systemd/metadesk-host.service`; `packaging/macos/dev.metadesk.host.plist`; `docs/host-lifecycle.md` |
| A managed Linux host refuses portal capture and portal input **before** portal Start, because restore tokens do not guarantee no dialog. | `docs/host-lifecycle.md` "`--managed`", Linux capture and input limits |
| Accessibility nodes carry no process id. macOS ids embed the pid (`ax<pid>:<hash>`). AT-SPI ids embed the bus name. UIA ids are RuntimeIds. | `MdA11yNode` in `src/core/a11y.h`; `a11y_axui.m` (id format), `a11y_atspi.c` (`atspi:%s:%s`), `a11y_uia.cpp` (`u:` RuntimeId) |
| The Windows UIA backend already recognises session 0 and secure or locked desktops. | `uia_desktop_available()` in `src/core/a11y_uia.cpp` |

Two consequences shape everything below.

- **Authority is in the capability vocabulary.** A new right must be a new token,
  which old readers deny. That is fail-closed, so adding a token is safe.
- **The unattended host and the MCP agent surface are different processes today.**
  The part of the "no person" story that is missing is mostly a supervised
  agent-serving host. The autostart units themselves already exist.

## 2. Recommendation in brief

- Add a **`launch` capability**, separate from `input` and `agent`, granted
  through the same private allowlist, attended approval and Managers. A launch
  requires `agent` and `launch`. It does not require `input`: no grant implies
  another, as the existing rule says.
- Allow only launches from a **host-local catalogue with typed parameter slots**:
  owner-written, owner-only, never read from relays. With no catalogue there is
  no launch support, and the bit is removed from the host's supported mask, the
  way Linux removes `clipboard` today. Agents never send a command line, an
  environment, an executable path or a shell string.
- Launched processes are **tracked and owned by the principal** that started
  them. Revoking `launch`, removing or locally denying the principal, a kick,
  host stop and explicit terminate all end them, by the same rule as releasing
  held input: no grant is needed to undo our own launches. Transport loss gets a
  bounded grace period instead of immediate termination (open question 3).
- **First slice: Windows, MCP only.** Allow `--managed --mcp-http
  --mcp-allow-host-list` so the existing logon task can serve NIP-98 agents.
  Add the tools `metadesk_launch`, `metadesk_launch_catalogue`,
  `metadesk_launch_status` and `metadesk_terminate`. Add a `pid` field on
  window nodes. Use the existing `tools/e2e/windows-fixture.cpp` as the test
  app. macOS, Linux, stream-session launch and the Manager UI come later.
- **Elevation is never implied.** Windows uses `CreateProcessW` only: no
  ShellExecute verbs, no `runas`. Linux inherits the unit's `NoNewPrivileges=yes`.
  macOS uses LaunchServices, so the app gets its own TCC identity instead of
  inheriting the host's.

## 3. Launch operation

### 3.1 MCP surface (first slice)

Tools are registered only when a valid catalogue is loaded and `--no-launch` is
not set. `required_caps = MD_CAP_AGENT | MD_CAP_LAUNCH`. Existing
`notifications/tools/list_changed` handling (md-ht7) covers grant changes without
new mechanism.

| Tool | Input | Returns |
|---|---|---|
| `metadesk_launch_catalogue` | none | Entries visible to this principal: `id`, `title`, slot schemas (types, enums, bounds). No paths, arguments or environment are disclosed. |
| `metadesk_launch` | `entry` (string), `params` (object: slot→value), `wait` (`"spawn"` \| `"window"` \| `"exit"`, default `"window"`), `timeout_ms` (1000–120000, default 15000), `launch_id` (optional 32 lowercase hex, idempotency key) | A launch result (§3.3) |
| `metadesk_launch_status` | `launch_id` | The latest launch result |
| `metadesk_terminate` | `launch_id`, `force` (bool, default false) | The final launch result |

Add a resource `metadesk://launches`: this principal's tracked launches as JSON.
Agents can subscribe to it with the existing resource-subscription mechanism
(`docs/AGENT_API.md` "Resource Subscriptions"). An app exit then arrives as
`notifications/resources/updated` instead of being polled.

### 3.2 Stream-session surface (later phase)

A launch is a **control operation**, not an action verb. Two reasons:

1. Stream actions have no result path. A failed `MD_PKT_ACTION` sends nothing
   (`handle_client_packet()`). A launch must return a pid, windows and errors.
2. Adding a verb to `action_map` makes old hosts drop the packet silently
   (`md_action_parse()` returns -1). Gating a control message on a negotiated
   grant is explicit.

The messages use the existing bounded control and state packets (≤ 8 KiB JSON,
`MD_PKT_SESSION_CONTROL` / `MD_PKT_SESSION_STATE`):

```json
{"type":"launch","v":1,"launch_id":"<32 hex>","entry":"fixture","params":{"mode":"drag"},"wait":"window","timeout_ms":15000}
{"type":"launch_result","v":1,"launch_id":"<32 hex>","state":"running","pid":4242,"windows":[{"id":"u:2a.101b0.4","role":"window","label":"Fixture"}]}
{"type":"launch_exit","v":1,"launch_id":"<32 hex>","exit_code":0}
{"type":"terminate","v":1,"launch_id":"<32 hex>","force":false}
```

A client sends `launch` or `terminate` **only if the bound grant contains
`launch`**. Old hosts close the stream on unknown control types, so the grant
doubles as the feature negotiation. This follows the monitor and clipboard
precedent (`docs/access.md` "Session parity grants") of a capability token, not
the `input_edges` pattern. `input_edges` is an optional behaviour flag; `launch`
is authority, and authority must live in the grant so that `live_grants`
narrowing and revocation (`md_session_grants_receive()`) cover it. A new client
requests `launch` only when the user or agent asks for it. An older host fails
to parse such a request and gives no reply, so the client's existing correlation
deadline ends it, and the client should then say the host may predate launch
(inferred from `parse_capability_array()`; host-side handling of the parse
failure not traced).

### 3.3 Result and failure semantics

```json
{
  "launch_id": "<32 hex>", "entry": "fixture",
  "state": "running | exited | failed | handed_off | timeout | terminated",
  "pid": 4242, "started_at": 1795350000,
  "attribution": "pid | process_tree | heuristic | none",
  "windows": [{"id":"u:2a.101b0.4","role":"window","label":"Fixture","pid":4242}],
  "exit_code": null,
  "error": {"code": "elevation_required", "message": "…"}
}
```

| Situation | Result |
|---|---|
| Unknown entry, or entry not visible to this principal | `failed`, `unknown_entry`. The two cases look the same, so the catalogue is not enumerable. |
| Missing, extra or out-of-range parameter | `failed`, `invalid_params`, naming the slot but never echoing the value |
| Principal lacks `launch`, or launch is disabled on the host | MCP `isError` naming `launch`, as is done for `input` today |
| Per-entry `max_instances`, per-principal concurrent limit or rate limit hit | `failed`, `limit_reached` |
| OS refused to create the process | `failed`, `spawn_failed` with an OS error class (`not_found`, `access_denied`, `bad_format`) |
| Windows `ERROR_ELEVATION_REQUIRED` (740) | `failed`, `elevation_required`. Never retried elevated. |
| Desktop unavailable: session 0, locked, secure desktop, macOS non-Aqua, Linux without a graphical session | `failed`, `session_unavailable`, checked **before** spawning. Windows reuses the `uia_desktop_available()` logic. |
| Process exits before `wait` is satisfied | `exited` with `exit_code` |
| Launcher exits quickly and a window appears from a different, already-running process (single-instance apps, UWP brokers, `open` handoff) | `handed_off`. Windows are listed with `attribution:"heuristic"` and the other process is **not** tracked or terminated. |
| `wait:"window"` deadline passes while the process is still running | `timeout`. The process stays tracked. The agent can poll status, wait on the resource, or terminate. |
| Explicit terminate or a lifetime trigger (§4.6) | `terminated` |

Repeating a `launch_id` from the same principal returns the stored result
instead of launching again. This is the Nostr idempotency rule applied to a
non-Nostr request. Results are kept for the launch's lifetime plus 10 minutes,
at most 64 per principal.

**Waiting is event-driven.** The window wait subscribes to the backend's
window-created notifications: UIA WindowOpened, AT-SPI `window:create`, AX
`kAXWindowCreatedNotification` together with NSWorkspace launch notifications.
Process exit uses OS notifications: Windows job-object completion port, Linux
`pidfd`, macOS `DISPATCH_SOURCE_TYPE_PROC`. `timeout_ms` is a failure deadline,
never a readiness signal. Where a backend's change hint is itself polling-backed
(spec OQ-1), it stays inside that backend.

**Finding the window.** Add an optional `pid` to `MdA11yNode`, filled for
top-level window and frame nodes, and emit it from `metadesk_windows` and the JSON
tree. Sources:

- UIA: `get_CurrentProcessId`, already called on the root in `uia_root()`.
- AX: `AXUIElementGetPid`, already used for node ids.
- AT-SPI: the application's process id. Under Flatpak this may be a proxy or
  sandbox pid **(unverified)**, which is why `attribution` exists.

The host attributes windows to a launch when their pid is in the launch's tracked
set (job object, cgroup scope or process tree), and returns their node ids.
Agents then use ordinary `metadesk_subtree` and `metadesk_find`.

## 4. Authorisation model

### 4.1 A separate grant

- New bit `MD_CAP_LAUNCH = 1 << 5`. Canonical order:
  `video,agent,input,monitor,clipboard,launch`. Grows `cap_table`, `cap_names[]`
  (to 64 entries), `capability()` in `managed_store.c`, and the management IPC
  exact-mask validation.
- Required for launch: AGENT and LAUNCH. INPUT is not required: a smoke test that
  launches an app and reads its tree is legitimate. **Be honest about the
  combination**, though. On an unlocked desktop an agent with `input` can
  already start most programs by keyboard (Win+R, Spotlight, the GNOME
  overview). So `agent,input,launch` adds reliability, pids and lifecycle, not
  fundamentally new reach. The catalogue is a real boundary only for principals
  **without** `input`, and against confused-deputy arguments (§5). The Access
  page and the docs must say so.
- **Compatibility.** Old hosts and old MCP readers treat a grant containing
  `launch` as invalid, so that principal gets zero everywhere on old builds,
  including video. That is fail-closed and acceptable. Release notes must say
  "upgrade every host and MCP consumer before granting `launch`", as was done for
  private grants (`docs/access.md` "Legacy public permissions").

### 4.2 Who can grant it, and how the owner sees and revokes it

- **Grant.** Only through the paths that already write policy with the host-role
  signer:
  - `metadesk-host access add NPUB …,launch`;
  - attended `requests approve … launch [--remember]`, which can only select
    requested bits (`docs/host-management.md`);
  - the Manager Access page.

  `launch` is **never** part of a default or omitted-CAPS grant. In attended
  approval it is never pre-selected, and the dialog shows the warning from §4.1.
- **Allow Once** may include `launch` if the operator ticks it, since the
  operator is present.
- **MCP principals.** Narrow the md-5km "all" rule for this bit only:

  | Principal | Gets `launch`? |
  |---|---|
  | Host allowlist (NIP-98, live) | Only with the bit in its `v1:` grant |
  | stdio `--mcp` | Yes, if a catalogue is loaded. It runs as the same user, with the same authority as whoever started it. |
  | Static npub (`--mcp-allow-npub`, `--mcp-allow-file`) | **No.** It cannot be revoked live. |
  | Bearer token | **No** (open question 4) |
  | Credential-less loopback | **No.** Any local account can reach a loopback port; launching into this user's session would cross a user boundary. |

- **See.** Management `management.snapshot` / `management.subscribe` gain a
  `launches` array for each tracked process: `launch_id`, `peer`, `entry`, `pid`,
  `state`, `started_at`. They also gain `launch_supported` and a catalogue
  summary (entry ids and titles only). Both Managers show a "Launched by
  <client>" list with Terminate.
- **Revoke.**
  - Removing the bit through any existing path applies live, as in
    `host_watch_connection_policy()`.
  - New `launch.terminate` (`v`, `generation`, `revision`, `launch_id`) ends one
    process.
  - `session.kick` ends the session's launches (§4.6).
  - `access.revoke_local` (hardening plan F) ends everything owned by that peer.

### 4.3 Host-side policy: comparing the options

| Option | Expressiveness for testing | Abuse ceiling for a launch-only principal | Verdict |
|---|---|---|---|
| A. Arbitrary command lines (`argv`, cwd, env from the agent) | Complete | Remote shell as the desktop user. Persistence, data theft, anything. | **Rejected.** It turns `launch` into code execution and makes every other control decoration. |
| B. Named catalogue, fixed arguments only | Too low: tests need an input file, a URL, a mode flag | Exactly the listed programs | Too rigid; owners would work around it with wrapper scripts, which is worse. |
| C. Named catalogue plus **typed parameter slots** | Enough for parameterised tests | Listed programs, with values validated per slot | **Recommended** |

Option C works because the owner decides once, locally, what each program may be
given. The agent fills only declared slots. Validation is per type, and the
Windows command line is built by Metadesk's own quoting.

### 4.4 Catalogue format

The catalogue is a file in the host's private config directory. It gets the same
owner-only, no-symlink, regular-file checks as other private files
(`docs/accounts.md`, `docs/mcp-auth.md` "Bearer file permissions on Windows").
The host loads it at startup. Phase 1 has no hot reload, so changes need a host
restart. A later `launch.reload` IPC method can add reload. An invalid catalogue
disables launch entirely and logs why. It never partly enables.

```json
{
  "v": 1,
  "entries": [{
    "id": "fixture",
    "title": "Metadesk test fixture",
    "program": {
      "windows": "C:\\Users\\tester\\md-tests\\windows-fixture.exe",
      "linux":   "/home/tester/md-tests/gnome-fixture",
      "macos":   {"bundle_id": "org.metadesk.fixture"}
    },
    "args": ["--mode", {"slot": "mode"}, {"slot": "input", "prefix": "--file="}],
    "slots": {
      "mode":  {"type": "enum", "values": ["drag", "keys"]},
      "input": {"type": "file", "roots": ["C:\\Users\\tester\\md-tests\\inputs"],
                "must_exist": true, "extensions": [".json"]}
    },
    "cwd": "C:\\Users\\tester\\md-tests",
    "env": {"MD_FIXTURE_LOG": "1"},
    "max_instances": 2,
    "lifetime": "session",
    "principals": ["<64 hex, optional; absent = any principal holding launch>"]
  }]
}
```

Rules:

- **Program.**
  - Windows and Linux: an absolute path, canonicalised at load time and again at
    launch.
  - macOS: a bundle id or an absolute `.app` path only (§6.3).
  - Windows refuses `.bat`, `.cmd`, `.ps1`, `.vbs`, `.js`, `.lnk`, `.url` and
    `.msc` targets: `cmd.exe` re-parses batch arguments (the "BatBadBut" class),
    and the others go through file associations.
  - Interpreters (`python`, `node`, `powershell`, `bash`, …) are allowed only with
    **fixed** arguments. The validator warns, and requires `"interpreter": true`
    to acknowledge it.
- **Args.** Each element is a literal string or a whole-argument slot with an
  optional literal `prefix`. There is no concatenation inside literals and no
  shell. On Windows the host builds the command line from argv with the
  documented `CommandLineToArgvW` quoting rules, and unit tests round-trip it.
- **Slot types.**
  - `enum`.
  - `int` with `min`/`max`.
  - `text` with `max_len` ≤ 256: no NUL or control characters, no leading `-`
    unless `allow_leading_dash` is set, optional `pattern` (anchored).
  - `file`: canonicalised under one of `roots`. Refused: symlink or junction
    escape, `..`, UNC or device paths (`\\?\`, `\\.\`), NTFS alternate data
    streams (`:`), and leading `-`. Optional `must_exist` and `extensions`.
  - `url`: scheme allowlist (default `https`), exact host allowlist, no
    userinfo.
- **Cwd** is fixed by the owner. The agent cannot choose it.
- **Environment.** The host's own environment, minus a scrub list (Metadesk
  internal variables, `LD_PRELOAD`/`LD_LIBRARY_PATH`, `DYLD_*`), plus the entry's
  literal `env`. **The agent cannot set or override any variable.** An
  environment slot type is out of scope.
- **Limits.** Per-entry `max_instances` (default 1). Per principal: at most 8
  concurrent launches and 10 launches per minute. Per host: at most 32 tracked
  launches.
- **`lifetime`.** `"session"` (default) or `"detached"`. `detached` survives
  session end but is still terminated on revocation and host stop (§4.6).

### 4.5 Elevation is never implied

- **Windows:** `CreateProcessW` with the host's own Limited token (the logon task
  uses `-RunLevel Limited`, see `host-task.ps1`). Never `ShellExecuteEx`, never
  the `runas` verb, never `CreateProcessWithLogonW`/`WithTokenW`. A
  `requireAdministrator` manifest gives `elevation_required`.
- **Linux:** children of the systemd unit inherit `NoNewPrivileges=yes` from
  `metadesk-host.service`, so setuid helpers (`sudo`, `pkexec`) cannot elevate.
  That holds only if the host forks the child itself (§6.2); `systemd-run
  --user` would not inherit it.
- **macOS:** LaunchServices runs the app as the user. Authorization Services
  prompts appear on secure UI that synthetic events cannot drive
  **(unverified)**. The agent sees a stalled app, not elevation.
- No catalogue field can request elevation, another user or another session.

### 4.6 Lifecycle: tracking, revocation, session end and "release everything"

The owner of a launch is the **principal**, not the stream token. Ownership
grants no authority by itself. Every launch, status call or terminate request is
re-checked against the requester's current grant. Termination, as with
`host_release_input()`, needs no grant.

| Trigger | Effect on launches |
|---|---|
| Principal loses `launch` (policy reduction, removal, unreadable or review-only list, local deny) | Refuse new launches immediately. Terminate **all** of that principal's launches, including `detached` ones. |
| `session.kick` or the session ends with `session_end` revoked | Terminate that session's `lifetime:"session"` launches |
| Transport loss or ordinary disconnect of a stream session | Keep for `orphan_grace_s` (default 120 s). If no newly negotiated session from the same principal **with `launch`** appears in time, terminate. An adopting session does not resume a grant: it has its own fresh grant and only gains visibility. This keeps the hardening invariant "never restores a consumed grant" (`docs/plans/hardening-2026-12-17.md` §2.1). |
| MCP HTTP (no session) | Lifetime is until terminate, revocation or host stop |
| MCP stdio exit | Terminate that MCP process's launches |
| Host stop (exit 0) | Terminate everything before exit, within the supervisor's 30 s stop watchdog: about 5 s graceful, then force |
| Host crash | Windows: per-launch job with `KILL_ON_JOB_CLOSE` for `session` entries, so the kernel kills them. Linux: transient scopes are **not** killed by a host crash, so on restart the host stops any `app-metadesk-*.scope` it finds (the per-host prefix is in the unit name). macOS: no kernel tie; leftovers are reported in the next audit log at startup **(unverified that NSRunningApplication can be re-found reliably; may only be best-effort)**. |

Termination is graceful first and then forced after a bounded grace (default 5
s, per-entry `terminate_grace_s`):

- Windows: `WM_CLOSE` to attributed windows, then `TerminateJobObject`.
- Linux: `StopUnit` on the scope (SIGTERM, then SIGKILL).
- macOS: `-[NSRunningApplication terminate]`, then `forceTerminate`.

This differs on purpose from `host-task.ps1`'s refusal to force-kill: that
refusal protects the host. A launched test app belongs to the agent's run.

`handed_off` processes are never tracked or killed. Metadesk did not create them.

### 4.7 Attended mode

- `--attended` changes only admission, so launch rules are the same once a
  session is approved.
- The approval prompt shows `launch` with the §4.1 warning and the catalogue
  entry titles.
- No per-launch confirmation in phase 1. The aim is unattended testing, and a
  per-launch prompt on a VM nobody watches would only add a failure mode. Revisit
  if `launch` is ever offered on personal desktops by default (open question 1).

### 4.8 Audit trail

Each launch request, accepted or refused, and each exit or termination writes one
structured record to the existing managed log channels (`event=launch`, JSON):
journald on Linux, `os_log` on macOS, `%LOCALAPPDATA%\Metadesk\Logs` on Windows
(`docs/host-lifecycle.md`).

- Fields: `launch_id`, `peer`, transport (`stream` / `mcp-nip98` / `mcp-stdio`),
  `entry`, the parameter **names**, values for `enum` and `int` slots, and a
  SHA-256 of `text`, `file` and `url` values (these can contain secrets, so the
  owner can mark slots `"log_value": true`), `pid`, `state`, `exit_code`, and
  the termination trigger.
- The management snapshot also keeps a 64-entry recent ring for the Managers.
- Audit is **never published to relays**: no new event kind, nothing that tells
  observers what runs on the host.

## 5. Threats

| # | Threat | Handling |
|---|---|---|
| T1 | Compromised or over-broad agent key | `launch` is separate and never default. Catalogue limits what runs, per-entry `principals` lists narrow it further, rate and concurrency limits apply, revocation is live and terminates processes, and everything is audited. **Accepted:** a stolen `agent,input,launch` key can do anything the desktop user can do through the UI, and that was already true of `agent,input`. Use per-VM test users. |
| T2 | Relay tampering or replay | Launch requests never cross relays. They arrive on the pinned TLS 1.3 bound stream (one-use token) or as NIP-98 HTTP requests with replay cache, URL, method and payload hash checks (`docs/mcp-auth.md`). Relays carry only the signed, NIP-44-encrypted allowlist. A relay can **delay** a revocation by withholding the newer list; that existing risk is accepted in `docs/access.md`. The local deny and terminate paths need no relay. A relay cannot forge a grant (host-author signature and decryption). |
| T3 | Confused deputy through arguments | No shell. Whole-argument typed slots. Metadesk does the quoting. Leading `-` is refused by default to stop option injection. File slots are canonicalised under roots with link-escape checks. Batch and script targets are refused on Windows. Fixed cwd. No agent-controlled environment, so no `LD_PRELOAD`, `NODE_OPTIONS` or `DYLD_INSERT_LIBRARIES`. |
| T4 | Confused deputy through file associations | The host never opens an agent-supplied path or URL through ShellExecute, `xdg-open`, `gio open` or `open`. The catalogue names the program; the slot is just an argument. |
| T5 | Escape from the catalogue through a launched app (shell, terminal, browser, file manager, IDE, Office macros) | **Consciously accepted and made visible.** Any such entry is equivalent to arbitrary execution for a principal that also has `input`. The validator labels entries whose program basename matches a known-shell, browser or terminal list as `"broad": true`, and the Access page shows "this grant can run arbitrary programs". It is not a boundary, only honesty. |
| T6 | Persistence (the launched app installs autostart, a service or a scheduled task) | Not prevented: the app runs with the user's rights. Tracked termination does not undo it. **Mitigation is operational:** use dedicated test users and revert VM snapshots (§8). It is documented. |
| T7 | Privilege boundaries | The child runs as the host user in the same session. No elevation (§4.5). On macOS LaunchServices keeps the host's Screen Recording and Accessibility grants from passing to the child (§6.3). Inherited handles are closed: on Windows `bInheritHandles=FALSE` (or an empty `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`); on POSIX close-on-exec plus `closefrom(3)` in the child. The bound TLS socket, management socket, signer pipes and credential handles must not leak. Credential-less loopback MCP never gets `launch` (§4.2). |
| T8 | Catalogue tampering | The catalogue is a same-user file. The host-management doc already puts same-user native processes inside the trust boundary. Owner-only file checks stop other local accounts. Optional `sha256` or (Windows) Authenticode publisher pins per entry catch accidental drift; they are optional because apps under test are rebuilt every run. |
| T9 | Resource exhaustion and fork bombs | Instance, concurrency and rate limits. Process tracking through a job object or cgroup scope catches grandchildren. Per-scope `TasksMax` on Linux is cheap to add. |
| T10 | Information disclosure through the catalogue | `metadesk_launch_catalogue` returns ids, titles and slot schemas only. An unknown entry and a hidden entry give the same error. |
| T11 | Launch into a locked or secure desktop, or the wrong session | Refused before spawn (`session_unavailable`), using the same checks as UIA readiness. Windows never uses `WTSQueryUserToken`, which needs SYSTEM, so the host cannot reach another session. |

## 6. Per-platform mechanics

### 6.1 Windows (host in the user's interactive session; SendInput and UIA; no Manager)

- **Where the host runs.** The logon task runs it with the user's InteractiveToken
  at Limited run level (`host-task.ps1`). A process it creates lands in the same
  session and on `winsta0\default`. If the host is in session 0 (SSH, a service),
  `uia_desktop_available()` already returns false. Launch uses the same check
  and refuses; it never "fixes" this by borrowing a token.
- **Starting the process.**
  1. `CreateProcessW` with an explicit application path, the quoted command line,
     the fixed cwd, a Unicode environment block,
     `CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT`,
     and an empty handle list.
  2. Assign the process to a new job object (nested jobs work on Windows 8 and
     later, so this works even if Task Scheduler's own job contains the host).
     Set `KILL_ON_JOB_CLOSE` for `session` entries and attach a completion port
     for `JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO`.
  3. Resume the thread.
- **Limits.**
  - UAC: `ERROR_ELEVATION_REQUIRED` gives `elevation_required`. Even if an
    elevated window existed, UIPI stops a medium-integrity SendInput or UIA host
    from driving it, and the secure desktop is not capturable.
  - Packaged or UWP apps and App Execution Aliases (`WindowsApps\*.exe` reparse
    points) need `IApplicationActivationManager::ActivateApplication` by AUMID,
    which returns a pid but cannot be put into a job before it starts. That is
    phase 3.
  - Single-instance apps (Explorer, many browsers, Office) give `handed_off`.

### 6.2 Linux GNOME/Wayland (portal capture and input; GTK Manager)

- **Where the host runs.** `metadesk-host.service` is a user unit,
  `PartOf`/`Requisite` `graphical-session.target`. Its environment
  (`WAYLAND_DISPLAY`, `DBUS_SESSION_BUS_ADDRESS`, `XDG_*`) comes from the user
  manager, so a child inherits a working session environment.
- **Starting the process.**
  1. `posix_spawn` (or fork and exec) the absolute program with argv, cwd and the
     scrubbed environment, close-on-exec everywhere and `closefrom(3)`. The child
     inherits `no_new_privs`.
  2. Immediately move the pid into a transient scope
     `app-metadesk-<hostprefix>-<launch_id>.scope` via
     `org.freedesktop.systemd1.Manager.StartTransientUnit` with the `PIDs`
     property. This is the same pattern GNOME Shell uses for launched apps
     **(unverified detail)**.

  The scope gives cgroup tracking (grandchildren, daemonising), `StopUnit` and
  `KillUnit` for termination, and D-Bus `UnitRemoved` and `JobRemoved` signals
  for exit, alongside `pidfd`. Without the move, children would sit in the
  host's service cgroup and die with it under the default `KillMode`.
- **Limits.**
  - **Managed capture and input refuse before portal Start**
    (`docs/host-lifecycle.md`). An unattended GNOME host can therefore launch an
    app and read its tree today, but cannot click, type or capture. This is the
    biggest gap for GNOME UI testing; see open question 2.
  - Focus on Wayland: without an XDG activation token a new window may not take
    focus **(unverified)**. Agents should `metadesk_focus` the returned window
    instead of assuming focus.
  - Flatpak apps (`flatpak run <id>` as a fixed-argument entry): the tracked pid
    is bubblewrap's. AT-SPI pids may not match, so attribution is heuristic.
    Where `bwrap` is setuid, `no_new_privs` can stop it starting
    **(unverified)**; distributions with unprivileged user namespaces are not
    affected.
  - A Flatpak-packaged host (none today; only Client and Manager manifests exist
    under `packaging/flatpak/`) must **not** offer launch. Reaching the host
    system would need `flatpak-spawn --host`, which is a sandbox escape.
  - `.desktop`-ID entries (`GDesktopAppInfo` with field codes filled only from
    typed slots) come in phase 3.

### 6.3 macOS (AppKit Manager; launchd; TCC)

- **Where the host runs.** `dev.metadesk.host.plist` is a LaunchAgent limited to
  `Aqua` sessions, launched through `metadesk-host-agent`. SMAppService
  registration and the stable helper TCC identity are still md-wdi3.
- **Starting the process.** `NSWorkspace openApplicationAtURL:configuration:completionHandler:`
  with these settings:
  - `createsNewApplicationInstance = YES`
  - `allowsRunningApplicationSubstitution = NO`
  - `promptsUserIfNeeded = NO`
  - `addsToRecentItems = NO`
  - `activates = YES`
  - `arguments` from the slots
  - `environment` from the entry

  The `NSRunningApplication` it returns gives the pid. Exit comes from
  `isTerminated` KVO or a proc dispatch source.
- **Why not `posix_spawn`.** A process spawned directly by the host gets the host
  as its TCC "responsible process", so it could use the host's Screen Recording
  and Accessibility grants **(widely documented behaviour, unverified here;
  `docs/host-lifecycle.md` notes the converse, that Terminal-launched binaries
  carry Terminal's grants)**. LaunchServices makes the app its own responsible
  process. Phase 2 therefore allows **bundles only** on macOS.
- **Limits.**
  - Gatekeeper and quarantine first-launch dialogs cannot be answered.
    `promptsUserIfNeeded = NO` turns them into `spawn_failed`. Clear quarantine
    when provisioning the VM.
  - The app's own TCC prompts (camera, Documents folder) are system UI that
    synthetic events may not be allowed to click **(unverified)**. Pre-grant on
    the VM.
  - AX node ids already embed the pid (`a11y_axui.m`), so attribution is exact.

## 7. Unattended host start

### 7.1 What is already supported

`docs/host-lifecycle.md` (W17) already defines the contract: a per-user
graphical-session agent, opted in after provisioning, with no pre-login, no
after-logout and no lock bypass. The units ship:

| Platform | Mechanism | State |
|---|---|---|
| Windows | MSI optional `HostLogon` feature installs `host-task.ps1`. `-Action Install` registers `Metadesk Host <SID>`: at logon, InteractiveToken, Limited, restart ×3, exit 78 means don't restart. | Shipped (`Metadesk.wxs`, per-user MSI). Lifecycle fixtures passed; full MSI and product qualification is open (`docs/host-lifecycle.md` "W17 evidence"). |
| Linux | `metadesk-host.service` user unit, `systemctl --user enable --now` | Shipped, not enabled by package scripts |
| macOS | Bundled LaunchAgent for `SMAppService.agent` | Plist shipped. **Registration UX not done (md-wdi3).** |

### 7.2 What is actually missing

1. **A supervised agent-serving host.** `--managed` refuses MCP (`main()` in
   `src/host/main.c`), so every unit above serves video sessions only. Phase 1
   allows `--managed --mcp-http --mcp-allow-host-list` (NIP-98 allowlist
   principals only: no bearer, no credential-less loopback), adds a
   `--mcp-http-bind` to the unit's arguments, and installs it as an optional
   **second** task or unit (`Metadesk Agent Host <SID>`,
   `metadesk-agent-host.service`, `dev.metadesk.agent-host`). Video and agent
   then stay separate processes, as today. Exit 78 rules are unchanged.
2. **A logged-in desktop without a person.** Metadesk must not ship this; it
   belongs to VM provisioning, and the docs should say so plainly:
   - Windows: AutoAdminLogon. Sysinternals Autologon stores the password as an
     LSA secret.
   - GNOME: GDM `AutomaticLoginEnable` / `AutomaticLogin` in `custom.conf`.
   - macOS: automatic login. Impossible with FileVault on.

   Turn off screen lock and screen savers on test VMs. The lifecycle doc already
   promises nothing while locked.

### 7.3 Consent the OS still demands, and how to present it honestly

| Platform | Cannot be automated by Metadesk | Presentation |
|---|---|---|
| Windows | Nothing for SendInput, UIA or DXGI at medium integrity. UAC appears only for elevation, which launch never requests. | Nothing to show. The host state is `waiting`. |
| Linux GNOME | ScreenCast and RemoteDesktop portal dialogs. Managed refuses before Start, giving `needs_interaction` and exit 78. | Manager and logs: "Video and control on this desktop need someone to approve the screen-sharing prompt each time the host starts." No auto-dismiss, no racing (open question 2). |
| macOS | Screen Recording and Accessibility TCC: a person in System Settings, or MDM PPPC for Accessibility only (MDM cannot grant Screen Recording outright) **(unverified for current macOS)**. Login Items approval for SMAppService. Periodic OS privacy reminders. | `host.permissions` already reports preflight state (`docs/host-management.md`). The Manager should link the exact System Settings pane, and say plainly when an OS reminder needs a person. |

### 7.4 Why the 2026-12-22 Windows attempt failed

The structural cause is certain from the code. `tools/win/run-interactive.ps1`
is a **one-shot runner**:

1. It registers a temporary task.
2. It waits until the `.cmd` creates `-DoneFile` or the deadline passes.
3. In its `finally` block it always runs `Stop-ScheduledTask` and
   `Unregister-ScheduledTask`.

Stopping a task terminates the task's processes, so anything the `.cmd` left
running is torn down when the helper returns. It cannot leave a host console
running by design.

The `WinError 5` is most likely this: the trial's Python launcher tried to detach
the host with `CREATE_BREAKAWAY_FROM_JOB` (Python reports `CreateProcess` errors
as `WinError`). `CreateProcess` fails with `ERROR_ACCESS_DENIED` when the
enclosing job, here Task Scheduler's, does not allow breakaway. That cause is
**inferred, not verified**: the trial's launcher script is not in the repository
and I did not inspect the task's job limits.

The supported route is `host-task.ps1 -Action Install` plus
`Start-ScheduledTask`, which runs the host as the task's own long-lived action.
`run-interactive.ps1` should stay a test-cell runner. Its header should say it
is not for long-lived processes (phase 0).

## 8. The testing use case end to end

| Step | Today | With this design | Still missing |
|---|---|---|---|
| 1. Provision VM image: install Metadesk, bind the host account, allowlist the agent npub with `agent,input,launch`, write the catalogue, enable the agent-host unit, autologon, no lock | Account binding and allowlist exist (`metadesk-host account`, `access add`). No `launch` and no agent-host unit. | Phase 1 adds the bit, the catalogue and the unit | A **provisioning recipe** (docs plus a script per platform). Check whether host-account provisioning can run without prompts from a provisioning script on each platform (not verified; `docs/accounts.md` covers NIP-55L/NIP-46/local key). |
| 2. Boot; the host comes up | Unit starts at logon | Agent host reaches `waiting` | The agent has no readiness signal except trying. Hardening's **private presence** (plan §E) answers "is it up" for allowlisted clients; MCP HTTP needs a reachable `--mcp-public-url`. |
| 3. Agent connects | `mcp-proxy` signs NIP-98 to the host URL | Same | Network reachability to the VM's MCP port (LAN or routed). There is no MCP-over-FIPS. A client-side MCP bridge over the bound stream is phase 2. |
| 4. Launch the app under test | Impossible | `metadesk_launch(entry, params)` gives the pid and window node ids | — |
| 5. Drive it | Nine actions, held input (`8129a78`), read tools | Same, targeting returned ids | GNOME unattended input (open question 2); macOS TCC pre-grants |
| 6. Collect results | Screenshots, tree reads | Plus `exit_code` and `launch_exit` | **Artifact retrieval** (logs, JUnit XML, crash dumps) uses the separately granted `files-read` feature over an owner-configured export root, not `launch`: see [host file roots: retrieving test artifacts](../host-file-roots.md#retrieving-test-artifacts-from-launched-apps) (md-186e). Optional bounded stdout and stderr tail capture per entry is phase 3. |
| 7. Clean up | Manual | `metadesk_terminate`, session end or revocation | Persistence and filesystem changes need a **VM snapshot revert**. Metadesk will not undo them. |

## 9. Phasing

| Phase | Content | Size (rough) | Ships in |
|---|---|---|---|
| **0. Documentation and operations** | Docs page: unattended test VMs per platform (autologon, no lock, which units, which consents). Header note in `run-interactive.ps1`. Document the 12-22 failure. | S (1–2 days) | Release after alpha.6 |
| **1. Windows MCP launch** | `MD_CAP_LAUNCH` across every parser (session, nostr `cap_names`, managed_store, management masks, CLI). Catalogue loader and validator, with a `metadesk-host launch-catalogue check FILE` subcommand. MCP tools and resource with narrowed principal rules. `--managed --mcp-http --mcp-allow-host-list` plus the second Windows task. Windows spawn, job object, exit tracking and termination triggers. `pid` on UIA window nodes. Audit records. Management `launches`, `launch_supported` and `launch.terminate`. | M–L (about 2.5–4k lines with tests; 2–3 weeks) | Release after alpha.6, labelled experimental, **if** the Windows interactive E2E below passes; otherwise the release after that |
| **2. macOS and Linux, stream sessions, Managers** | LaunchServices backend (bundles only). Linux spawn plus transient scope (agent-only unattended unless open question 2 is resolved). `launch` and `terminate` control messages on the bound stream, plus a client-side MCP bridge. Access-page bit with warning, Launches list with Terminate. Attended prompt text. AX and AT-SPI `pid`. | L (3–5 weeks) | Later |
| **3. Breadth** | Windows AUMID and App Execution Alias entries. `.desktop`-ID entries. Output-tail capture. `launch.reload`. Per-entry hash and publisher pins in the UI. (Artifact retrieval is no longer launch work: it is `files-read`, md-186e.) | M each | Later |

**Phase 1 test strategy** (no sleeps; readiness by kernel or a11y events, failure-only deadlines):

- Unit tables:
  - catalogue parser: each slot type's accept and reject sets, leading dash,
    `..`, junction and symlink escape, ADS, UNC and device paths, refused
    extensions;
  - Windows argv quoting round-trip through `CommandLineToArgvW`;
  - the 64-entry `cap_names` table, with unknown and out-of-order tokens
    giving zero;
  - session request and grant parsing with `launch`;
  - an old-vocabulary reader denies a principal whose grant contains `launch`.
- MCP gating, mirroring the md-5km tests:
  - `agent`-only and `agent,input` principals see no launch tools and get
    `isError` naming `launch`;
  - adding the bit enables launch on the next request, and removing it refuses
    the next call **and terminates the running fixture**;
  - static npub, bearer and credential-less loopback never get launch;
  - `list_changed` fires exactly once per change.
- Process lifecycle with `tools/e2e/windows-fixture.cpp` plus small fixture
  modes:
  - exits immediately with code N;
  - never shows a window (gives `timeout`);
  - spawns a grandchild (job kill gets both);
  - hands off to an existing instance (gives `handed_off`, not killed);
  - requires admin (gives `elevation_required`);
  - idempotent `launch_id`.
- Windows interactive E2E: run through `host-task.ps1`, **not**
  `run-interactive.ps1`, with an MCP agent through `mcp-proxy` on a private relay
  and the full step-4-to-7 walk. A session-0 cell over SSH must report
  `session_unavailable`.
- Review gates: a diff-scoped **Nostr Protocol Review** (AGENTS.md). Expected
  result: no new relay traffic, only a new grant token. A code review focused on
  §5.

## 10. Open questions for the owner

1. **Should `launch` be available on personal desktops, or only on hosts marked
   as dedicated test machines?**
   *Recommendation:* no separate mode. Catalogue presence is already an explicit
   local opt-in, and the Access page warning carries the risk. Revisit if
   per-launch confirmation is wanted for personal machines.
2. **GNOME unattended control.** Allow an explicit, default-off
   `--portal-restore-unattended` for managed hosts on dedicated VMs? It would use
   saved ScreenCast and RemoteDesktop restore tokens, accepting that an invalid
   token shows a dialog nobody answers, which the host would report as
   `needs_interaction` after a failure deadline.
   *Recommendation:* yes, for test VMs only. Without it, unattended GNOME testing
   is launch-and-read only. Check first whether the target GNOME version honours
   RemoteDesktop restore tokens **(unverified)**.
3. **Lifetime on transport loss.** Choose between terminating immediately,
   after a grace period, or never.
   *Recommendation:* 120 s grace with adoption only by a freshly granted session
   of the same principal. Immediate termination would kill test apps on every
   network blip, now that the hardening work reconnects in about 6 s.
4. **Bearer-token MCP principals and `launch`.**
   *Recommendation:* exclude in phase 1, so all remote launch authority is
   revocable through the allowlist. A CI that wants bearer convenience can use
   stdio on the VM.
5. **Artifact retrieval.** Is getting test outputs (files) off the host in
   scope for Metadesk?
   *Recommendation:* not now. Use VM tooling (shared folders, SSH). Treat it as a
   future separate `files` capability with its own design, never as a side
   effect of `launch`.
   *Update (2026-12-25):* that separate capability now exists. The agent
   capabilities plan added `files-read` export roots, and md-186e's write-up,
   [host file roots: retrieving test artifacts](../host-file-roots.md#retrieving-test-artifacts-from-launched-apps), describes how a catalogue entry names the output location and how
   the agent collects it.
6. **First platform.**
   *Recommendation:* Windows first, because it is the owner's VM case and has no
   OS consent barrier. macOS needs md-wdi3 first, and GNOME needs question 2.

## Owner decisions (2026-12-22)

These override the recommendations above where they differ.

1. No separate test-host mode: having a catalogue is the opt-in, with a warning on the Access page. Accepted.
2. Off-by-default unattended portal restore on GNOME test VMs. Accepted; first verify GNOME honours saved tokens.
3. Launched apps are kept 120 s after a network drop. Accepted.
4. Bearer-token MCP clients do not get `launch` in the first phase. Accepted.
5. Getting test output files off the host is out of scope here and is filed as a future research spike (`md-186e`). Resolved outside launch by the `files-read` feature; see [host file roots: retrieving test artifacts](../host-file-roots.md#retrieving-test-artifacts-from-launched-apps).
6. **Changed:** the first implementation covers all supported platforms (Windows, Linux GNOME, macOS), not Windows first. The Windows-only phasing above is superseded; macOS work depends on `md-wdi3`.

Work is tracked as `md-uf86.1`–`md-uf86.10`. Not part of `v0.1.0-alpha.6`.
