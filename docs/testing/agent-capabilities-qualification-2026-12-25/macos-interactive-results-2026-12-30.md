# macOS hand-run re-check, 2026-12-28 to 2026-12-30 (md-72z1.42)

Re-run of the [macOS interactive checklist](macos-interactive-plan.md) after the
11 fixes from the [2026-12-27 run](macos-interactive-results-2026-12-27.md) and
the four follow-ups (md-8ypy, md-h3sy, md-rdn7, md-t758).

- **Build under test:** `app-int` rebuilt from `feature/agent-capabilities` at
  `3c40962` with `packaging/macos/build-app.sh` (`MD_DMG=1`). Host identifier
  `metadesk-host-55554944e4d04591784b37058d01db65d6b554ab`, ad-hoc signed, DMG
  SHA-256 `245fce45b921…`.
- **Manager re-check:** steps 12, 13, 22 and 23 were repeated with a Manager
  built from `3c40962` plus `fix/manager-access-features` (md-6gwl), against
  the same host binary.
- The person at the Mac answered prompts and used the GUI; the build agent ran
  the commands and read screenshots from the host under test (`metadesk_screenshot`
  over the co-host MCP endpoint). No screenshots of the real desktop are kept.

## Results

| Step | Check | Verdict | Notes |
|---|---|---|---|
| 1 | Variables | PASS | `WT` now points at a `3c40962` worktree; tools still from `qual-out/tools` |
| 2 | Build identity | PASS | 149 files OK, signatures OK, new identifier recorded above |
| 3 | No stale privacy entries | PASS | Old Metadesk entries removed from both lists |
| 4 | Relay and signers | PASS | `nip5f-crypto` rebuilt against the new frameworks |
| 5 | Accounts, access, policies | PASS | Allowlist republished (`access add`, exit 0) |
| 6 | Host launcher | PASS | Unchanged |
| 7 | Screen Recording prompt | PASS | Prompt appeared for the new binary; Metadesk enabled |
| 8 | Audio and MCP without Accessibility | PASS | Six features ready and armed; allowlist loaded; AX tools omitted |
| 9 | CLI before grant | PASS | exit 4, nothing written |
| 10 | Manager connects | PASS | "Running in a Terminal session" |
| 11 | Host permissions | PASS | Screen Recording Allowed, Accessibility Not allowed |
| 12 | Host Features rows | FAIL → PASS | `3c40962` Manager: rows missing (md-6gwl). Fixed Manager: six armed rows on This Computer and Access |
| 13 | Client grants in the Manager | FAIL → PASS | `3c40962`: warning and confirmation shown (md-amq6 fixed), but Save closed silently and nothing reached the host (md-6gwl). Fixed Manager: save applied (allowlist v3) |
| 14 | Agent grants with the CLI | PASS | Rows as documented; shell without the flag exit 2; Manager row updated live |
| 15 | Manager open panel | PASS | Client account set up first; address book synced; panel opened; Cancel imported nothing. Import Hosts… stays enabled (intended) |
| 16 | Viewer video | PASS | |
| 17 | Overlay controls | PASS | All controls present; "…" renders (md-w6rj fixed) |
| 18 | Live system audio | PASS | Unmuted over 90 s with sounds every 15 s; no session drop (md-ky28 fixed); row added and removed |
| 19 | Terminal confirmation | PASS | |
| 20 | Terminal session | PASS | Real home, `/dev/ttys…`; typing responsive (md-z9jj fixed) |
| 21 | Shell child's attribution | PASS | Command pasted with Cmd+V; no prompt; `rc=0`; real windows captured |
| 22 | Stop one terminal | PASS | First via `access stop shell <op>`, then via the fixed Manager's Stop. Viewer says "Host terminal failed" (accepted; md-o8wy note) |
| 23 | Stop the shell feature | PARTIAL | Host disarms shell and ends the terminal, but the viewer keeps **Open terminal…** and a new request hangs on "Starting…" (md-o8wy) |
| 24 | Send file… (open panel) | PASS | `cmp` SAME |
| 25 | Send onto an existing name | PASS | Refusal names "report (1).txt" |
| 26 | Cancel Send file… | PASS | "No file chosen" |
| 27 | Receive file… (save panel) | PASS | `cmp` SAME |
| 28 | Receive onto an existing name | PASS | Refused after Replace; the person then saved under a new name by choice |
| 29 | Cancel Receive file… | PASS | |
| 30 | Typed-path Send | PASS | Repeat refused |
| 31 | Typed-path Receive | PASS | Repeat refused; `~/tilde-hello.txt` saved in the viewer's home |
| 32 | Drag-and-drop upload | PASS | First attempt used the stale Root ID `out` and got `(not_found)` (md-q16v) |
| 33 | Files row and Stop | PASS (host) | Row appeared; host stop via `access stop files-read <op>`, nothing written. Viewer reports `(not_found)` (md-q16v). The Manager click was not timed: a 60 MiB loopback transfer finishes too fast for a person |
| 34 | Screenshot save and Cancel | PASS | 1920x1080 PNG; Cancel wrote nothing |
| 35 | Export root lost while running | PASS | Receive failed; row still `ready` (no runtime readiness callback). After moving the folder back the root stayed `unavailable` until a host restart (md-n841) |
| 36 | CLI transfers exit 0 | PASS | After a host restart (md-n841) |
| 37 | CLI existing names exit 3 | PASS | |
| 38 | CLI refused or unreadable | PASS | 4, 6, 6; nothing new written |
| 39 | MCP without Accessibility | PASS | Tool list exactly the granted set; sha256 match; screenshot 1920x1080 `ready`; audio WAV 48 kHz stereo with real audio. The first `audio_record` after a host restart failed `source_lost` (md-5s6i) |
| 40 | CLI revoke | PASS | Files tools gone, open `denied`, screenshot tools kept |
| 41 | `smoke-screenshot.py` | PASS | Third attempt, with desktop widgets off: near-cap 5,165,281 bytes; final PASS, exit 0. Earlier attempts had windows or widgets on screen (near-cap 4,909,178 bytes) |
| 42 | Everything stopped | PASS | Fixture counters recorded |
| 43 | Privacy grants revoked | PASS | `tccutil` resets plus manual removal |
| 44 | Scratch folder removed | PASS | |

## Installed (managed) host

The bundled LaunchAgent runs `metadesk-host-agent --managed`. The same binary was
run as a private launchd job with `--managed` and a private home:

- Start and stop are clean on the worker-thread host (md-m5um): lifecycle
  `starting → waiting → stopping → exited`, exit code 0, stopped in 0.2–0.7 s.
- Delivered video: about 56–57 fps of a 60 fps cap, every frame displayed
  (md-rdn7 fixed; it was about 35 fps).
- Without `--relay`, the managed host used its saved default relay
  (`wss://relay.sharegap.net`), not the private fixture. Checklists that run a
  managed host must pass `--relay`.

## New bugs

- md-6gwl (P1, fixed and merged): Manager Host Features missing, Edit Access saved nothing.
- md-o8wy (P2): viewer keeps offering Open terminal after shell is disabled; request hangs.
- md-n841 (P2): export root stays unavailable after the folder returns; row still ready.
- md-5s6i (P2): first `metadesk_audio_record` after a host restart can fail `source_lost`.
- md-q16v (P3): viewer says `not_found` for a read-only root and for a host-side stop.
- md-g91o (P3): Manager lost its host connection once after an Access save.

## Still open in md-72z1.42

The hardware runbook and the Windows hardware items.
