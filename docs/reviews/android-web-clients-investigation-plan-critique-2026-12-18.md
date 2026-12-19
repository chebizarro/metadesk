# Critique: Android client/host and nsite web client investigation plan

Date: 2026-12-18
Plan: `docs/plans/android-web-clients-investigation-2026-12-18.md`
Baseline: `prompt-exports/oracle-plan-2026-12-18-221829-deep-plan-android-fi-5045.md`, from `## Generated Plan` onward

## Context and scope

This critique checks the plan against the generated baseline and against spot-checks of the code at the seams the plan relies on. Scope is fixed: the plan is an investigation (spikes, criteria, recommendation), and it is not judged as a build plan. Appendix A's deliberate changes were reviewed. All of them are accepted: the sibling `$SPIKE`, the relay discipline based on `AGENTS.md`, the Android signer probe, the two S1 questions, the expanded signaling description, S0 step 4, the results-file naming, beads tracking and the open questions. Nothing here argues for reverting them.

Code that was spot-checked: `src/core/session.{h,c}`, `src/core/packet.h`, `src/core/stream.h`, `src/core/encode.c`, `docs/stream-binding.md`, `README.md`, bead `md-y6s4`, and nostrc's `CMakeLists.txt`, `fipsd/CMakeLists.txt`, `libgo/CMakeLists.txt` and `fipsd/include/fips/node.h`.

**Fidelity to the baseline.** The plan keeps everything in the baseline that bears on implementation. It keeps every step, threshold, negative case, candidate row, gate criterion and recommendation form, and in most places it is more specific. The one real weakening is finding 16. The rest of the findings are problems that the baseline and the plan both have.

Severity key: **blocking**: the spike cannot produce a valid result as written. **should-fix**: the result would be ambiguous, mis-scoped or contradicted by code. **nit**: low cost to fix, low risk if left.

## Findings

### 1. Candidate D's build command cannot work as written, and the 6 h budget assumes it does (blocking)

**Applies to:** §4.3, the candidate D row and "Verification commands → C"; §10, row S1.

The plan runs `cmake -S "$NOSTRC/fipsd" ... -DCMAKE_TOOLCHAIN_FILE=android.toolchain.cmake`. The nostrc tree rules this out in three ways:

- **`fipsd` cannot be configured on its own.** `fipsd/CMakeLists.txt:4` calls `declare_component_version`, and `fipsd_lib` links `nostr`, `nostr_nip17_core`, `nostr_nip59_core`, `nostr_nip44_core` and `nip40` (around lines 205-206). All of these are defined by the nostrc root build. The root adds `fipsd` only `if(TARGET go_fiber)` (`CMakeLists.txt:299-305`).
- **An Android configure hits a hard error.** `libfipsnode` is "fipsd_lib plus src/embed/" (`fipsd/CMakeLists.txt:106-108`), and `fipsd_lib` always compiles the TUN sources. For `CMAKE_SYSTEM_NAME=Android` the platform `if/elseif` chain ends in `message(FATAL_ERROR "fipsd TUN requires Linux, macOS, FreeBSD or Windows")` (`fipsd/CMakeLists.txt:209-222`).
- **The fiber runtime falls back to a backend Android probably cannot build.** `libgo/CMakeLists.txt:550-570` picks assembly context backends only for `Darwin` and `Linux`. `Android` falls through to `context_portable.c`, which uses `makecontext`/`swapcontext`. Bionic does not provide these functions as far as I know; S1 should confirm this.

The candidate therefore needs source changes to a nostrc clone before it can produce any node at all. Examples are treating Android like Linux for TUN and fiber context selection, or adding a no-TUN build of `libfipsnode`. The plan does not say whether patching a scratch nostrc clone is allowed. §2.2 forbids changes only to metadesk's own trees.

The node also needs Android builds of libsodium, libsecp256k1 and OpenSSL 3, all found through pkg-config (`fipsd/CMakeLists.txt:6`, `libfips-core/CMakeLists.txt:7-10`). The "headless session slice" adds a much larger closure on top: libnostr, nsync, libwebsockets, jansson, cJSON and curl.

**Correction:**

- Configure from the nostrc root and turn off unrelated targets, for example `-DBUILD_RELAYD=OFF -DFIPSD_BUILD_GATEWAY=OFF -DFIPSD_ENABLE_BLE=OFF`, after checking those option names.
- State explicitly that patches to the scratch nostrc clone are allowed, that each one is recorded as an upstream dependency, and that none is pushed.
- Split D into **D1: node only** (6 h) and **D2: session slice**. D2 gets its own budget, or it is declared `NOT RUN` unless D1 passes with time left.

The plan already says to record a node-only success separately. This correction puts that into the budget.

### 2. The Android session layer has no owner, so S1 candidates A to C and S2 rely on a capability that only candidate D proves (blocking)

**Applies to:** §3.2 (Dependency stack); §4.3 ("Stream provider"; rows A to C, "To reuse `MdStream`"); §4.4 probes 1, 2 and 5; §10, rows S1 and S2.

Every Android cell has to run the session contract:

- NIP-17 and NIP-59 unwrap and seal;
- `session_request` and `session_accept` parsing, including the strict typing in `session.c:444-666`;
- a TLS 1.3 client with a pin, or a server with a certificate whose hash goes in `tls_cert_sha256`;
- `SESSION_INFO` binding with one-time consumption of the token (`stream.h:181-185`);
- v1 framing.

The plan describes A to C as "reusing `MdStream`" and points S2 probe 5 at "the existing `signer_nip46` C path, if the session slice builds". Both assume the C core runs on Android. The only place that build is attempted is candidate D's stretch goal.

The other option, re-implementing the contract in Kotlin, is never named. It would put a second implementation of the security contract in scope, and that implementation would need the full set of negative cases. S2 also starts "on an authorized local test route", and on the Android host side that route needs a TLS server that issues `session_accept` and enforces the binding. The plan says nothing about who builds it.

**Correction:** add a plan-level decision in §2.2 that chooses one of these:

- **(a)** A headless NDK C session/stream slice is a **shared prerequisite** with its own small spike and budget. It comes after S0 and before the S1 session cells and S2 probes 2 and 5. Candidate D then only adds the `libfipsnode` node.
- **(b)** A Kotlin implementation of the session contract that must pass the S0 negative cases against the C host and C client before any Android result counts.

This decision changes the order of work and the hours. It also decides whether Amber, a Kotlin-side NIP-55 signer, has to cross JNI.

### 3. The 30 s establishment threshold starts later than the existing protocol deadlines (should-fix)

**Applies to:** §4.1, Measurement contract, row "Establishment"; §7, rows S1 and S4.

The plan counts 30 s from "the acknowledged request publish". The current contract has two clocks of its own:

- the host reserves the token for **30 s after it publishes acceptance**;
- the client must finish pinned TLS **within 30 s of `issued_at`** (`docs/stream-binding.md:12-20`).

`issued_at` comes before the publish acknowledgment. An attempt can therefore meet the plan's threshold and still break the contract. The host then rejects the attempt, or the result is ambiguous. CGNAT rendezvous, TURN-assisted ICE and Android consent (finding 4) are exactly the paths likely to land near this limit.

**Correction:**

- Start the establishment clock at `issued_at`.
- Record accept-to-bind time separately and compare it with the host's 30 s token reservation.
- State that a candidate which needs more time than the existing deadlines is reporting a **contract-change dependency**, not a threshold miss to tune away. §2.2 already forbids hidden prerequisites, so this follows from it.

### 4. Android hosting needs a person at the phone, and the plan never asks whether that is acceptable "full parity" (should-fix)

**Applies to:** §4.4 probes 2 and 4; §4.7 G2; §8 (missing question).

Before it mints a token, the host finishes "listener/capture/backend startup" (`docs/stream-binding.md:11-14`). On Android 14 and later, each `MediaProjection` needs a fresh consent from the user; a consent cannot be reused. As a result:

- every incoming session needs someone at the phone to tap the system dialog;
- that tap happens inside the request's expiry and token window.

A second gap is the **idle state**. Neither document covers a host waiting for kind 1059 requests while the app is backgrounded or the device is in Doze. S2's lifecycle probes cover only an active session. Holding a relay subscription open needs a foreground service whose type allows it, or the host misses requests.

**Correction:**

- Add owner question 8: "Is an attended-only Android host, where consent is given on the device for each session, acceptable as full parity?"
- Add these S2 cells:
  - a request arriving during idle or Doze is received within the threshold;
  - consent given within the window;
  - consent declined, which must produce an explicit `session_reject` (`session.c:666-725`) rather than silence;
  - consent timeout.

The answer to question 8 decides whether G2 can ever return an unconditional result.

### 5. The Android signer probe only tests the client role (should-fix)

**Applies to:** §4.4 probe 5; §7, row S2.

Probe 5 frames the signer around sealing the client's request. An Android **host** has more to do through the signer for every request:

- unwrap the gift wrap (NIP-44 decryption of both the wrap and the seal);
- seal the accept;
- refresh the allowlist (kind 30000, `md_nostr_refresh_allowlist`, `src/core/nostr.h`).

With Amber or NIP-46 each of these can mean a prompt or a network round trip, and the time falls inside the window from finding 3. Some may not be possible at all from a background service.

**Correction:** run probe 5 in both roles. Record per-operation latency and prompt behavior, and record whether host-role signing works without the activity in the foreground.

### 6. The time budgets cannot cover the matrix the plan requires, and the plan does not say how to triage (should-fix)

**Applies to:** §4.1 Networks and Measurement contract; §4.2 (6 h); §4.3 per-candidate budgets of 4 to 6 h; §4.6 W1 (6 h); §10.

For one S1 candidate the plan requires:

- 2 roles × 3 network cells × 5 fresh attempts = **30 sessions**;
- about 10 negative cases;
- the relay-fault injections;
- lifecycle injections;
- provenance checks and an Android cross-build.

That does not fit in 4 to 6 h. It fits even less when one cell needs a confirmed CGNAT link. S0 has the same problem: it must reach all three cells and also produce the fixtures in 6 h.

Because only `PASS` counts, the likely result is a matrix full of `NOT RUN` and a G1 that cannot select anything. The plan says budget exhaustion "is an evidence gap", but it never says **which cells to run first**.

**Correction:**

- Define a screening tier for every candidate: LAN cell, both roles, the binding negatives.
- Run the full matrix only for at most two finalists.
- Mark unscreened cells `NOT RUN` with the reason "screened out".
- State in G1 that a recommendation scoped to the LAN is "proceed only under stated constraints".

### 7. "The observed desktop High profile" is true only for VideoToolbox (should-fix)

**Applies to:** §3.2 Encoder; §4.4 probe 1; §4.5 step 2.

`encode.c:226-229` sets `profile=high` only for `h264_videotoolbox`. The other encoders keep their own defaults:

- the runtime OpenH264 path (`encode.c:304-306`), which is the required fallback;
- NVENC, QSV, VAAPI, AMF and MF.

OpenH264 normally produces Constrained Baseline. A Linux control host will therefore not produce High. A WebCodecs codec string or MediaCodec configuration built on the assumption of High will then be tested against the wrong stream.

**Correction:**

- S0 records the encoder name (`md_encoder_name`, `encode.c:598`) and the profile and level read from the SPS for each control host.
- S2 and S3 test every profile that the reference hosts actually emit: at least Constrained Baseline (OpenH264) and High (VideoToolbox).
- The codec string comes from the fixture's SPS.

### 8. The media thresholds do not define what the Android source should send (should-fix)

**Applies to:** §4.1 media table; §4.4 probe 2.

The plan says "1280×720 driven at 30 fps". Android projection is portrait at the device's native size and refresh rate. A `VirtualDisplay` also produces frames only when the screen content changes.

**Correction:**

- For the Android-to-desktop direction, specify a scaled target, for example a long edge of 1280 in the device's orientation.
- Require the fixture app to animate continuously at 30 fps or more, so that "driven at 30 fps" has a source.
- Report the source frame rate next to the displayed frame rate.

### 9. md-y6s4 is open, and network cells (b) and (c) may have no working control (should-fix)

**Applies to:** §4.1 Reference environments; §4.2 step 2; §4.3 Pass; §8 Q3; §9 risk table.

Bead `md-y6s4` is P1 and was started today. It states that "relay-rendezvous traversal between two real machines has not yet been seen to succeed in this setup". Two problems follow:

- If the fix lands during the investigation, the S0 controls and S1's "md-y6s4 per case" columns stop being comparable.
- If the desktop control fails cell (b), every candidate cell in (b) and (c) has no baseline.

**Correction:**

- Freeze the metadesk commit for the whole investigation, or rerun S0 when the fix lands and record both runs.
- State that candidate cells whose desktop control is not `PASS` become `BLOCKED (baseline)`.
- Say up front that, in that case, G1 and G3 can only make recommendations scoped to the LAN.

This is the most likely real outcome, and the plan should not discover it at the gate.

### 10. The legacy behavior described in §5 conflicts with how hosts actually parse `stream_tls` (should-fix)

**Applies to:** §5, bullets "New signaling is described, not specified" and "Legacy behavior"; §4.2 step 4.

`session.c:481-485` rejects the whole request when `stream_tls` is present with any value other than `"tls13-sha256"`. A request without `stream_tls` is refused before a token is reserved (`docs/stream-binding.md:17-19`). Ignored requests are logged and get no answer (`docs/stream-binding.md:95-97`).

If a W3 or W2 path declares itself through a new `stream_tls` value, a legacy host therefore **fails closed but silently**: the client sees a timeout, not an explicit refusal. §5 promises the explicit refusal.

**Correction:** record in §5 that "explicit failure" toward legacy hosts needs one of the following, and that the choice is part of the signaling note each web candidate must produce:

- the client knows the host's capabilities before sending, for example from a host advert;
- a specific client-side timeout message.

Also fix the S0 step 4 reference, as described in finding 12.

### 11. Candidate B: a shared node means shared identity and shared ports, and the negative cases miss both (should-fix)

**Applies to:** §4.3 row B; §4.1 Negative cases.

With a shared node, every app with `USE_NODE` speaks as the same node npub.

The host admits streams by the client's `fips_node`, so it cannot tell metadesk apart from another app on the same phone. The TLS pin and the token still hold, but "wrong peer" is no longer a meaningful check at the mesh layer.

In the host role, another local app can ask to listen on metadesk's port first, or race metadesk for it.

**Correction:** add these B-specific negatives:

- another app holds or races metadesk's listen port, which must produce an explicit error, not a hang;
- a connection from a co-resident app through the same node is rejected at the TLS or binding stage.

Record that mesh-level admission gives no isolation between apps.

### 12. Line references the plan gets wrong (should-fix)

**Applies to:** §4.2 step 4; §10, row S0, "Done when".

- **`session.c:156-270`.** That range holds `md_session_consume_binding` and helper parsers. The JSON parsers are `md_session_request_from_json` (`session.c:444`) and `md_session_accept_from_json` (`session.c:588`). Reject parsing (`:696`) and cancel parsing (`:727`) also bear on how unknown fields and refusals are handled.
- **The signaling description in §3.1 lists only the request and accept messages.** `session_reject` and `session_cancel` exist and are the explicit-failure and cancellation channels that findings 4 and 10 need. Add them.

### 13. The merge-base command needs the pinned commit in each clone, and the wrong history is checked for candidate B (should-fix)

**Applies to:** §4.3 Verification commands → Provenance; §5, "FIPS interop baseline".

`git merge-base <sha> 6e44e88b...` fails in a fork clone that does not contain that commit. Fetch it first from `jmcorgan/fips`.

Candidates B and C reach Rust FIPS through Cargo git dependencies: `feat/usb-transport` and `fr34aky/fips@android-hooks`. The merge-base for them has to be computed against the revision resolved in their `Cargo.lock`, not against the app repository's own history.

### 14. The W3 host-side WebRTC stack is not named (should-fix)

**Applies to:** §4.6 row W3.

W3 needs a WebRTC implementation inside, or next to, the C `metadesk-host` that supports DTLS fingerprint enforcement and data channels. Typical options are libdatachannel or a WebRTC stack built on libwebsockets. It also needs a way past `MdStream`'s TLS layer, because `md_stream_accept_binding` runs on a TLS stream.

The library choice decides whether 8 h is realistic, and it decides the "descriptor versus byte adapter" answer the row asks for.

**Correction:** name the candidate library, or require the first hour of W3 to pick one and record why.

### 15. Android 16 Advanced Protection on the API 36 device can change the accessibility result (should-fix)

**Applies to:** §4.4 probe 3 and probe 4 (policy review); §4.1 Reference environments.

Android 16 Advanced Protection mode restricts accessibility services that do not declare themselves accessibility tools. This is an external claim that the spike should verify. If it holds, an API 36 result depends on device state.

**Correction:**

- Record Advanced Protection status and the `isAccessibilityTool` declaration for the fixture service.
- Test at least one API 36 cell with Advanced Protection enabled, labeled as a constraint.

### 16. W1 lost a word that limited which TLS library it may use (nit)

**Applies to:** §4.6 row W1.

The baseline said "a single-threaded **established** TLS implementation". The plan drops "established". Without that word, the row allows a hand-written TLS 1.3 client in JavaScript to count as the path that carries the pin.

**Correction:** restore "established", optionally with an example such as a WASM build of a maintained library.

### 17. Variables and the nostrc commit are never defined (nit)

**Applies to:** §2.2 Workspace; §4.3 commands.

- `$NOSTRC` and `$ANDROID_NDK_HOME` are used but never defined next to `$SPIKE`.
- The nostrc commit under test is never pinned. `README.md:73` sets a minimum of `6f7a8d025`.

Define both variables in §2.2 and require S0 to record the nostrc commit.

### 18. The results file cannot be named after a date nobody knows yet (nit)

**Applies to:** §2.2 Results record; §6.1; §10, row G.

The record is "started in S0" but named after its completion date. Either start it under a working name and rename it in G, or name it after the start date. The existing investigation's convention allows either.

## Questions that would change the design or the order of work

1. **Android session layer.** Should it be an NDK C slice that every candidate shares, or a Kotlin re-implementation (finding 2)? The answer decides whether a new prerequisite spike goes between S0 and S1 and S2, and where the hours go.
2. **Attended host.** Is an Android host that needs a person at the phone to give consent for each session acceptable as "full parity" (finding 4)? If it is not, G2 cannot pass on Android 14 or later, and S2 should check that before spending its budget elsewhere.
3. **Patching nostrc.** May the investigation patch a scratch nostrc clone (TUN gate, fiber context) to get candidate D running (finding 1)? If it may not, D is `BLOCKED` at configure, and its 6 h should go to A to C or to the shared slice.
4. **No working control.** If the desktop control cannot pass network cells (b) and (c) because of `md-y6s4` (finding 9), is a recommendation scoped to the LAN still useful to the owner? Or should the investigation wait until `md-y6s4` closes? That would change when S1 and S4 begin.
5. **Triage.** Which cells are mandatory for screening, and which only for finalists (finding 6)? Without an answer, the hours cannot cover the matrix, and the order in which `NOT RUN` cells pile up is arbitrary.

## Recommendations

Before S0 starts:

- Resolve findings 1 and 2 and questions 1 to 3. Of everything in this critique, only these would change which spikes exist and in what order.
- Make the small corrections the plan's own claims need: findings 3, 7, 10, 12 and 13.

During the spikes, add the cells in findings 4, 5, 8, 11, 14 and 15 to S1, S2 and S4 within their existing budgets. Make the triage rule from finding 6 explicit at the same time.
