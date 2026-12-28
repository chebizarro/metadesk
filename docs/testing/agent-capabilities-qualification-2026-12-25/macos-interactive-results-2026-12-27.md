# macOS hand-run results, 2026-12-27 (md-72z1.42)

The owner and the orchestrator ran [the checklist](macos-interactive-plan.md) against the
`app-int` build (identifier `metadesk-host-55554944766d19c56b2533c69879ee932908e42d`, DMG
`fed6fce264e9…`) on macOS 27 with a 1920×1080 display. The owner answered the prompts and
made the clicks. The orchestrator ran the shell steps and checked each step with
screenshots taken through the host under test's own MCP screenshot tool, using the
checklist's agent key.

Steps 22–35 and 41 were deferred. Most of 22–35 run a feature stream, and md-ky28 cuts
those streams. Step 41 changes the wallpaper, color profile and Dock.

## Results

| Step | Verdict | Note |
|---|---|---|
| 1 Variables | PASS | |
| 2 Build identity | PASS | 149 OK, SIGNATURES-OK, identifier and DMG hash as listed |
| 3 No stale privacy entries | PASS (Screen Recording), OPEN (Accessibility) | A stale **Metadesk** entry is listed under Device Control and Data Access (macOS 27's name for the Accessibility list); not removed yet |
| 4 Relay and signers | PASS | |
| 5 Accounts, access, files, policies | PASS | |
| 6 Host launcher | PASS | |
| 7 Screen Recording prompt | PASS | Prompt named "Metadesk Host"; System Settings lists the host as **Metadesk**, not `metadesk-host` (md-bvuw) |
| 8 Audio and MCP without Accessibility | PASS | All six features ready and armed; not listed under System Audio Recording Only |
| 9 Client CLI before any grant | PASS | exit 4, nothing written |
| 10 Manager connects | PASS | "Running in a Terminal session." |
| 11 Host permissions | PASS | Screen Recording: Allowed; Accessibility: Not allowed |
| 12 Host Features rows | PASS | All six rows `ready · Armed` with Stop (the checklist expected three unarmed; step 8 already showed all armed) |
| 13 Grant the client (Manager) | FAIL (warning only) | Grants applied; no "This grant runs arbitrary commands as you." on the shell checkbox (md-amq6) |
| 14 Grant the agent with the CLI | PASS | All four outputs as listed; the Manager shows the agent's features |
| 15 Import Hosts open panel | BLOCKED | Needs a client account in the Manager, which the checklist doesn't set up; the menu item silently does nothing (md-n44v) |
| 16 Start the viewer | PASS | Mirror effect, about 45 fps, no prompt |
| 17 Overlay | PASS | All items present; "…" renders as "?" (md-w6rj); Phase reads "Streaming" |
| 18 Live system audio | FAIL | Unmute drops the viewer session, which reconnects muted (md-ky28) |
| 19 Terminal confirmation | PASS | |
| 20 Terminal session | PASS | Output `bizarro`, `/Users/bizarro`, `/dev/ttys018`; the shell is a login shell with the account's real home, not the host's private HOME; Manager row present |
| 21 Shell child's privacy attribution | PASS | No prompt, rc=0, real windows in the image |
| 22–35 | DEFERRED | Need md-ky28 fixed; terminal paste and latency also block typing (md-z9jj) |
| 36 CLI successful transfers | PASS | Run with the viewer closed (the host serves one session: "host is busy") |
| 37 Existing names | PASS | exit 3 twice, files unchanged |
| 38 Refused or unreadable | PASS | exits 4, 6, 6 |
| 39 MCP without Accessibility | PASS | Tool list matches the grants exactly; read sha256 matches; screenshot 1920×1080; WAV 48 kHz stereo; `metadesk_find` unknown |
| 40 Revoke with the CLI | PASS | Files tools gone, read denied, screenshot tools kept |
| 41 smoke-screenshot.py | DEFERRED | Changes the owner's display settings |
| 42–44 Cleanup | PARTIAL | Processes stopped; scratch folder and privacy grants kept for the deferred steps |

## Metadesk as the test driver

A second host was tried as a computer-use driver: a renamed, re-signed copy
(`metadesk-driver`, identifier `dev.metadesk.qual-driver`) run as its own launchd job.

- Its screenshots worked. The single-instance lock then refused the host under test
  ("another capability-enabled host is running in this desktop session"), as designed. So the
  driver ran input-only, and screenshots came from the host under test.
- Driving was not practical. Clicks and focus were refused on SwiftUI controls (md-m5um),
  each action returned the whole desktop tree (md-t18t), and apps launched after the driver
  started were invisible to it (md-2keg).
- Feature grants for a standalone MCP HTTP host failed with "allowlist not loaded" (md-l3n0).
  MCP capture over HTTP alone also needs `--capture-unattended`, which is by design.
- Driver startup logs are noisy (md-eltx).

## Checklist corrections

These are folded into [the checklist](macos-interactive-plan.md), which also
has a section on [resuming at step 22](macos-interactive-plan.md#resuming-at-step-22):

1. **Steps 3 and 7:**
   - On macOS 27 the Accessibility app list is **Privacy & Security → Device Control and
     Data Access**.
   - The host appears as **Metadesk** (prompt "Metadesk Host"), not `metadesk-host`.
2. **Step 12:** all six rows are armed.
3. **Step 15:** add a client account to the Manager first.
4. **Step 20:** expect the account's real home, not `home-host`.
5. **Part F:** quit the viewer first; the host serves one session.
6. **Step 4 (relay fixture):**
   - Its history is in memory. After a restart, re-run the `access add` commands and
     restart the hosts so they reconnect to their signers.
   - Remove stale `signer.sock` files before restarting.
7. **Step 21:** the pane can't paste, so put the command in a short script for the owner
   to run.
