# Review: `metadesk_computer` items 1–4 (scaled capture, pixel tool, hybrid observe, local safety)

Date: 2026-12-31 · Branch: `cu/review-items1-4` · Diff: `git diff 1c3f25b..HEAD` (66 files, +7.6k)
Mode: report-only, static review. Nothing was built or run.

## Context / scope

The requirements come from `docs/investigations/agent-computer-use-backend-spike-2026-12-31.md`, and the contract from
`docs/AGENT_API.md` (`metadesk_computer`) and `docs/computer-use.md`. I read these files in full:

- `src/host/host_computer.c`, `host_screenshot.c`, `screenshot_service.c`, `capture_owner.c` (diff)
- `src/core/mcp_computer_schema.c`, `mcp_computer_observe.c`, `mcp_context.c` / `mcp_tools.c` /
  `mcp_stdio.c` / `mcp_http.c` / `mcp_server.c` / `mcp_bridge.c` (diff)
- `src/host/local_computer.c`, `local_computer_macos.m`, `main.c` (diff), and the input backends (diff)
- `tools/computer-adapters/python/metadesk_computer/__init__.py`. The TypeScript adapter was spot-checked
  only for parity.

Out of scope: `image_delivery: resource_link` (`mcp_resources.c` and the image-delivery path), which another
agent is working on. `tools/e2e/computer-use/` was checked only to confirm its isolation gate.

Severity labels: **High** = a real risk on a live desktop or a broken vendor flow. **Medium** = a functional
failure or safety gap with a bounded blast radius. **Low** = an edge case or hardening item.
Verdict: **Confirmed** means the code path was traced end to end. **Plausible** means it depends on platform or
vendor behaviour that I could not verify without running it.

## Summary

The core is in good shape. The things I checked most carefully held up:

- **Inverse mapping.** `host_screenshot_to_frame` implements exactly `floor((p+0.5)·src/dst)`. The integer form
  equals the documented real-number form for odd extents too.
- **Downscaler.** Its weights sum to `sw·sh`, so the box filter is exact.
- **`normalized_1000`.** 0 maps to 0 and 999 maps to `extent−1`.
- **Coordinate pipeline on HiDPI.** Coordinates go from delivered px to frame px to global points through
  `md_input_set_bounds`. The marks scale from global points straight to delivered px, with no lossy intermediate.
- **Every agent edge goes through the guarded vtable in local mode.** Releases bypass the guard on purpose.
  `key_repeat` is not exposed. Legacy a11y tools receive `input = NULL` under `--local`.
- **Lock order is acyclic.** The orders are `native_mu → c->mu`, `native_mu → l->mu`, `l->mu → c->mu`
  (`on_loss`) and `ctx->mu → c->mu` (publish/destroy). `ctx->mu → l->mu` happens only after `c->mu` is released
  in `interrupt()`.
- **One-shot `destroy_job` runs before transport completion.** A fast follow-up request is therefore not
  refused as `busy`.
- **Parser.** Strict as designed: variant masks are disjoint, duplicate keys are rejected, integers must be
  exact, and UTF-8 is validated.

I found no memory-safety defect on the reviewed paths. The findings below are mostly about safety-UX
granularity, takeover semantics, and how the adapters diverge from the vendor contracts.

## Findings (most severe first)

### 1. High: local confirmation is approved blind, and global shortcuts escape the per-app allowlist
*Confirmed.* Files: `src/host/local_computer.c:180-192`, `src/host/local_computer_macos.m:192-216`,
`src/host/local_computer.c:289-304`.

**Problem.** `local_computer_begin` passes only `a->action` and `target.app` to `display()`. The prompt reads
"Send keys in com.apple.TextEdit? ⌃⌥⌘L to allow once". It never shows the key chord, the `repeat` count or the
`type` text. For keys, the policy only checks that the **focused app** is allowlisted (`inspect(l, false, …)`,
then `guarded_key → permits(false)`). macOS handles many chords in the WindowServer or a system agent, not in
the focused app.

**Failure scenario.** TextEdit is allowlisted and focused. The agent (or a prompt injection in on-screen content)
sends `{"action":"key","keys":["lsuper","space"]}` and then a `type`. The first prompt says "Send keys in
TextEdit?", the user approves, and Spotlight opens. The next `type` is denied, because the focused app is now
Spotlight, so this particular chain stops. But single-shot chords still land in one approval:

- `ctrl+super+q` locks the screen
- `super+alt+esc` opens Force Quit
- `super+shift+5` opens screen capture
- `super+tab` with `repeat` switches apps
- `super+q` quits the allowlisted app

`type` text likewise goes into an allowlisted terminal without the user ever seeing it.

**Suggested fix.**
- Put the canonical key list, `repeat`, and a truncated or escaped preview of `type` text (with a byte count)
  into the confirmation string.
- Add a host-side denylist of system-global chords that applies even when the app is allowed. At minimum:
  any `super`+`tab`/`space`/`q`/`esc`/`h`/`m`, `ctrl+super+q`, `super+shift+3/4/5`, and `ctrl+arrow` for spaces.
  Alternatively, require a modifier-free chord unless an explicit `--local-allow-chords` flag is set.
- A related point: after an approved `left_mouse_down`, later `mouse_move` calls are not confirmed. They are
  pid-pinned, but they still drag. The prompt "Press mouse button" should say that it authorizes a drag within
  the app.

### 2. High (adapter): Anthropic `left_mouse_down` is rejected when it has no coordinate
*Plausible; vendor behaviour inferred from the reference implementation.* Files:
`tools/computer-adapters/python/metadesk_computer/__init__.py:95-97`, `tools/computer-adapters/typescript/index.ts:90-91`.

**Problem.** Anthropic's `computer_20250124`/`computer_20251124` defines `left_mouse_down`/`left_mouse_up` as
taking no coordinate. The reference tool raises `coordinate is not accepted for left_mouse_down`, and models
emit `mouse_move → left_mouse_down → mouse_move → left_mouse_up`. The adapter sends `left_mouse_down` through
`_ground(action, shot, args.get("coordinate"))`, which raises "Expected a pair of coordinates" when the field is
absent. The MCP schema also requires `coordinate`/`target_id` for `left_mouse_down`.

**Failure scenario.** A Claude computer-use loop on stdio emits `{"action":"left_mouse_down"}` after a
`mouse_move`. The adapter returns `is_error`, marks the rest of the batch unexecuted, and the model cannot make
fine-grained drags at all.

**Suggested fix.** Choose one:
- (a) In the adapter, remember the last successful `mouse_move` coordinate for the current observation and
  supply it. Error only if there is none.
- (b) Allow a coordinate-less `left_mouse_down` variant in the schema that presses at the last injected position
  of the current reference. `Observation.last` already exists. In local mode, inspect at NaN (the current cursor).

Option (a) needs no contract change. Add a contract fixture with no coordinate either way.

### 3. Medium: stream-mode viewer activity does not create a takeover lease; it only yields held edges
*Confirmed.* Files: `src/host/main.c:3013-3016`, `src/host/host_computer.c:245-259`.

**Problem.** `host_computer_yield_input` returns immediately unless the agent holds an edge (`!have_edges`).
Even when it acts, it releases edges and interrupts the current job only. Nothing stops the **next**
`metadesk_computer` call. The spike (§Safety, lines 159 and 195) requires suspending agent input while the human
moves the mouse or types (a "takeover lease"). The local profile has this as pause and resume. `--with-stream
--mcp-computer` does not.

**Failure scenario.** A remote viewer with input permission grabs the mouse to correct something. Between the
viewer's packets, the agent's next `left_click`/`type` is admitted at once, because `inject` only refuses while
the viewer is *currently holding* a button or key (line 465). The two interleave, and clicks land under the
human's cursor.

**Suggested fix.** Record `c->viewer_activity_ms` on every permitted viewer input packet, not only when the agent
holds edges. Refuse new agent injections with `busy` (or a new `taken_over` code) until a quiet period passes
(for example 2–5 s). Optionally require an explicit resume. Keep the existing edge release.

### 4. Medium: local `type` re-inspects the app for every scalar and cannot finish long text inside the budget
*Plausible; depends on AX latency.* Files: `src/host/local_computer.c:306-320`, `src/host/host_computer.c:890-893`.

**Problem.** `guarded_type` calls `permits()` before each UTF-8 scalar. Each call runs `ready()` (four
permission preflights, `IsSecureEventInputEnabled`, a full `CGWindowListCopyWindowInfo`) and `inspect()` (an AX
focused-element query with a 150 ms timeout, plus `NSRunningApplication`). The one-shot budget is
`2000 + 400 + 5000` ms, and that includes however long the human takes to confirm.

**Failure scenario.** The agent types 600 characters into an allowlisted editor. The user takes 2 s to confirm,
leaving about 5 s, so each character needs under 8 ms of checks plus native typing. Once `operation_current`
fails on the deadline, typing stops partway through. The result is `possibly_partial` with half a sentence
typed, and it happens every time for longer text.

**Suggested fix.** Check `ready()`/`inspect()` once per chunk (for example every 32 scalars, or at most every
50 ms), keeping the per-scalar `admitted()` epoch check, which is cheap and catches pause and stop. Alternatively,
start the deadline after confirmation, or extend the budget by the time spent confirming.

### 5. Medium: on Wayland with XWayland, uinput `cursor_position` reports a stale XWayland pointer as `native`
*Plausible.* Files: `src/core/input_uinput.c:350-358, 515-532`.

**Problem.** `uinput_dev_create` keeps the consumer's X connection whenever `$DISPLAY` connects. Under a Wayland
session, that is XWayland. `xcb_query_pointer` on the XWayland root returns the last position XWayland saw,
which only updates over X11 surfaces. The docs promise `source:"last_injected"` on Wayland.

**Failure scenario.** A GNOME Wayland session uses the uinput backend. `cursor_position` returns
`source:"native"` with a coordinate frozen wherever the pointer last crossed an X11 window. Agents that verify
the hover position act on wrong data.

**Suggested fix.** Do not retain `pointer->x11` when `XDG_SESSION_TYPE=wayland` or `WAYLAND_DISPLAY` is set.
Leave `cursor_position` NULL so the code falls back to `last_injected`.

### 6. Medium: the one-shot budget does not count the `find_image` wait
*Confirmed.* Files: `src/host/host_computer.c:324-339, 753, 890-894`.

**Problem.** `find_image` can block for up to `CAPTURE_MS` (2 s) waiting on a pending publication, meaning the
caller's previous reply has not yet been acknowledged. The capture then gets another `CAPTURE_MS`. The budget is
`CAPTURE_MS + FRESH + [CONFIRM] + duration`. The worst case for local `hold_key` is 2000 + 5000 + 5000 + 400 +
2000 = 14.4 s, against a budget of 12.4 s.

**Failure scenario.** A fast stdio client pipelines a `hold_key` (5 s) right after a screenshot whose write ack
is late. Once the user confirms, the operation reaches its deadline. The key is released through the interrupt,
but the reply is `timeout` with no injection metadata, even though the key was physically held.

**Suggested fix.** Give `find_image` its own short bound (for example 500 ms) and include it in the budget.
Alternatively, measure the input deadline from the end of `find_image`. Keep the total under the 13 s cap.

### 7. Low: an observation failure after a successful `left_mouse_down` silently releases the button
*Confirmed.* File: `src/host/host_computer.c:790`.

**Problem.** If `inject` succeeds for `left_mouse_down` but the post-action screenshot fails, `code` is the
observation error, and `interrupt(job)` sets `release_pending`. The button is released. The reply still says
`injection:"submitted"` with an `observation_code`, which matches the documented meaning of "input happened",
not "the button is still held".

**Failure scenario.** Capture briefly hits `source_lost` or `timeout`. The agent sees "submitted", continues
with `mouse_move` calls expecting a drag, and nothing is held.

**Suggested fix.** Either keep the hold when only the observation failed (the publication/`button_tag` path
already handles delivery failure), or add `"held": false` to the metadata and document it.

### 8. Low: `release_failed` is sticky and permanently disables the tool
*Confirmed.* File: `src/host/host_computer.c:152, 881-888`.

**Problem.** One failed `release_edges` sets `release_failed`. After that, every call returns `unavailable`, and
nothing clears the flag: only a future `release_pending` would retry, and nothing triggers one. This fails
closed, but there is no recovery and no diagnostic.

**Suggested fix.** On the next `host_computer_call`, retry the release (set `release_pending` when
`release_failed` is set) and log once. Or document that the host must be restarted.

### 9. Low: trackpad gestures do not pause the local profile
*Plausible.* File: `src/host/local_computer_macos.m:283-289`.

**Problem.** The tap mask has no gesture, magnify, rotate or swipe events, so Mission Control or space-switch
swipes and pinch-zoom do not count as physical activity.

**Failure scenario.** The user swipes to another space mid-run. The agent keeps driving. The per-edge app checks
still apply, so it can only act on allowlisted apps, but this does not meet the "physical activity pauses" claim
in the docs.

**Suggested fix.** Add `NSEventMaskGesture`-class event types (29–32) where the tap accepts them, or narrow the
documentation.

### 10. Low (adapter): smaller divergences from the vendor contracts
*Plausible.* Files: `python/metadesk_computer/__init__.py:104-110, 121-123, 145-163`.

- **Anthropic `scroll` with `text` modifiers** is rejected ("Unsupported action fields"). The vendor allows
  modifier-held scrolling. Since the MCP has no modified scroll, map it to an explicit refusal message instead of
  a generic field error.
- **Anthropic `type` over 1,023 bytes** fails. The reference implementations chunk long text. The adapter could
  split it into several `type` commands. Each needs its own local confirmation, so document that.
- **OpenAI `keys: null`.** If the GA SDK serializes an absent `keys` as `null` (pydantic `model_dump()` without
  `exclude_none`), `click`/`double_click` raise in `_modifiers(None)`, and `drag`/`scroll` raise because
  `None != []`. TypeScript's `emptyKeys(null)` behaves the same. Treat `None`/`null` as empty in both adapters.
- **Gemini `type_text_at`** defaults to `clear_before_typing: true`, so the adapter refuses the common call. This
  is documented, but in practice it makes Gemini typing unusable. Consider an opt-in `clear_strategy`
  (select-all plus delete) that the caller sets.

## Items checked and found correct (no action)

- **Scaled capture.** `encode()` rejects an edge or id outside the contract. The scale is never above 1. Per-axis
  `scale_x/y` match the integer mapping. `capture()` zeroes the scaled metadata on every failure path.
- **Zoom.** `zoom_region` scales the half-open delivered-pixel box outwards into source pixels. The zoom is never
  published (`coordinate_reference:false`), so it cannot replace the reference.
- **Geometry races.** `operation_current` rechecks the capture generation, the lease deadline and input
  readiness before *every* edge through `REQUIRE_INJECTION`. `current_image_locked` is re-verified under
  `native_mu` before the first pointer edge, and again after local confirmation.
- **Held input.** Releases happen on error (`finish:` → `release_edges`), on interrupt or disconnect
  (`md_mcp_caller_disconnect` → `host_computer_revoke(caller)` → cleanup thread), on button expiry (30 s), on
  undelivered `left_mouse_down` replies (`destroy_publication` + `button_tag`), on viewer takeover while edges are
  held, and on local pause or stop (`on_loss`). `hold_key` swaps edges correctly around the unlocked wait.
- **Authorization.** HTTP requires live NIP-98 with `agent|input` caps plus the `screenshot` feature
  (`caller_authority` → `live_features(pubkey, required_caps|AGENT)`). Bearer and static-npub callers are
  rejected by `authorized()`. `left_mouse_down`/`hold_key` are refused for non-stdio callers. Publication waits
  for the transport write and re-runs `authorized()` in `md_mcp_reply_delivered`.
- **Local gate coverage.** Pixel, hybrid and semantic paths all reach `local_computer_begin`/`can_submit`. The
  semantic AX press is re-verified at the confirmed point (`permits(true, …)`). The agent's own injected events
  (`kCGEventSourceUnixProcessID == getpid()`) can neither approve nor resume.
- **C safety.** All the `strcpy`s into `ComputerJob` are bounded by parser limits (ID ≤ 128, text ≤ 1023,
  mark ≤ 2 digits). `md_mcp_computer_mark` bounds-checks against `count`. Publication allocation failures go
  through `interrupt` or `destroy_publication`.

## Recommendations (priority order)

1. Show the exact keys and text in local confirmations, and add a system-chord denylist (finding 1).
2. Fix Anthropic `left_mouse_down` without a coordinate, and add a fixture for it (finding 2).
3. Add a viewer takeover lease to stream mode (finding 3).
4. Batch the local per-scalar inspection and fix the budget accounting (findings 4 and 6).
5. Disable XWayland cursor queries on Wayland (finding 5).
6. Low items as convenient. Add regression tests for findings 2, 3, 6 and 7 in `tests/test_mcp_computer.c`,
   `tests/test_local_computer.c` and `tools/computer-adapters/tests/contracts.json`.
