# Audit group E: W4 audio (md-72z1.20 to .25)

Branch `audit/agent-capabilities` @ 41df953 (worktree `rp-worktree-audit-agent-capabilities-f188e008-889fe8e0`). Static review plus macOS test runs (`build-audit`, `--no-rebuild`). All paths below are relative to the worktree.

| bead | verdict | one-line reason |
|---|---|---|
| md-72z1.20 (W4.1) | COMPLETE | Ring, normalization, swr/speex resampler, libopus, WAV and Ogg Opus are implemented, wired into MCP (`metadesk_audio_record[_get]`), and covered by real vectors (32,622 checks pass). |
| md-72z1.21 (W4.2) | GAPS | The PipeWire backend is real, but no live record/play or sink-replacement run is recorded (opt-in test, no driver, not registered). It also never starts in a stream-only host, so live play to the viewer can't happen there. |
| md-72z1.22 (W4.3) | DEFERRED-TRACKED | SCK audio on the existing SCStream with no microphone is implemented and tested. Installed-host TCC verification remains and is tracked in md-72z1.37 ("macOS TCC prompts"). |
| md-72z1.23 (W4.4) | GAPS | The event-driven WASAPI loopback code is real, but "qualified" rests only on injected-packet and synthetic-notification unit tests. No live ARM64 endpoint run, and it's untracked. It also never starts in a stream-only host. |
| md-72z1.24 (W4.5) | GAPS | The jitter buffer, PLC, video_clock join and audio-led playout are wired. The p95 ≤250 ms / ≤100 ms criterion is met only by a deterministic simulation, not on a real local route (untracked). Live audio can't be armed on stream-only Linux/Windows hosts, and on macOS only if `audio-record` is also enabled. |
| md-72z1.25 (W4.6) | DEFERRED-TRACKED | Closures, notices, source pins, smoke-audio.py and `--check-audio` landed for every artifact. Per-artifact installed checks (except .deb), the SBOM regeneration and the W2.3 screenshot-smoke remainder are all in md-72z1.37. |

## Tests run (macOS, all pass)

`host audio PCM, Opus and clip service` (PASSED 32,622 checks), `client deterministic audio and A/V playout` (304 checks; prints "Simulated p95 capture→playout: 86.0 ms; p95 absolute A/V skew: 0.0 ms"), `ScreenCaptureKit PCM and lifecycle` (74 checks), `ScreenCaptureKit live audio (TCC preflight)` (exit 0, so real system PCM was received under the *test binary's* TCC identity, not a skip), `Host audio capability probe` (`audio: ogg-opus swresample speexdsp`), `Installed audio smoke dependency checks`, `PipeWire sink capture state machine`, `host_binding` (includes `test_audio_live_stream`), `FFmpeg Windows patch wiring (fixtures)`, `Windows MSI packaging authoring`, `Release embedded mesh packaging`, `Flatpak file-transfer sandbox`.
Not runnable on macOS: `WASAPI packet PCM` (Windows-only, registered at meson.build:1066-1069) and the PipeWire live path (Linux-only; `MD_HAVE_AUDIO_PIPEWIRE`, meson.build:1075-1084, 1494-1498).

Commit messages for all six beads are one-liners. Beads .20 to .24 have no notes or comments. The close reasons for .20, .21, .22 and .24 are just "Merged into feature/agent-capabilities", so they make no false claims, but they also give no evidence of the live qualification the acceptance criteria require.

---

## md-72z1.20 (W4.1): Common PCM/codec/clip service: COMPLETE

Merge 373a9a3 (d7c160f, 8884e96, 61d6d6c). Files: `src/host/host_audio.{h,c}`, `audio_clip.{h,c}`, `audio_resampler.{h,c}`, `audio_pcm.h`, `mcp_audio.{h,c}`, `tests/test_host_audio.c`, `tests/bench_audio_resampler.c`.

Evidence against plan §2.6 and the acceptance criteria:
- **Ring:** 8-slot bounded ring copied under a short mutex (`host_audio.c:519-553`). On overrun it drops the oldest slot and aborts an affected recording (`:529-536`).
- **Normalization:** interleaved/planar, F32/S16, mono duplicated, only MONO and FL_FR accepted, unknown mappings rejected (`:105-143`). Non-finite and out-of-range samples are clamped (`:119-122`, `:179`).
- **Resampler:** behind an internal interface with swr default and speex fallback (`audio_resampler.c`). Passthrough at 48 kHz.
- **Live Opus:** 960-sample blocks at 96 kbit/s by default; discontinuity resets the encoder and sets a flag (`host_audio.c:217-250`).
- **Clips:** duration is rounded up to 20 ms (`:607`); recording starts at admission time, skipping any pre-call prefix (`:252-280`); the clip aborts on gap, format change or timestamp drift above half a sample (`:150-158`).
- **WAV and Ogg:** WAV is s16le stereo with a 44-byte header (`audio_clip.c:53-72`). Ogg has OpusHead/OpusTags on their own pages, pre-skip from `OPUS_GET_LOOKAHEAD`, granule = decoded samples, and a final EOS granule of N+pre-skip with padding drain (`audio_clip.c:73-106`). The 512 KiB cap is enforced by `append`.
- **Acceptance vectors in `tests/test_host_audio.c`:**
  - Layout: mono F32 and planar stereo S16 (`:154-206`).
  - Resample: 44.1→48 kHz frequency, RMS and DC checks for both backends (`:297-331`).
  - Discontinuity: time jump, flag, rate change, unknown mapping (`:445-476`); overflow (`:351-398`).
  - WAV count: 120 ms and 10,000 ms exact sizes (`wav_check`).
  - Ogg: pre-skip, granules, EOS, decoded energy (`:231-295`).
  - MCP lease/record path (`test_mcp_record`), local Stop (`test_local_stop`), independent source (`test_independent_source`).
- **Wiring:** `host_audio_init_slot` is in HostServices; MCP tools are registered via `host_mcp_audio_register` (`src/host/main.c:2717`); readiness goes through `host_mcp_ready` / `commit_ready` (`main.c:2654-2667`).
- **No stubs or TODOs.** Tests use a real capture owner with an inert video backend and condition-variable barriers, not sleeps.

Nits (not gaps):
- Owner decision 4's benchmark gate: `bench_audio_resampler` exists (meson.build:1087-1091, not built by default). It measures speed only (speex q6 against swr defaults, so quality isn't matched). No results are recorded anywhere; the only record is the comment `audio_resampler.c:14` "Both measured ARM64 targets favor SWR".

## md-72z1.21 (W4.2): PipeWire sink capture: GAPS

Merge c9bceb0 (dbc693a). Files: `src/host/audio_pipewire.c`, `audio_pipewire_state.h`, `tests/test_audio_pipewire_state.c`, plus additions to `tests/test_host_audio.c`.

Implemented correctly:
- `stream.capture.sink=true`, explicit `target.object` = sink serial, `node.dont-fallback`, `dont-move`, `follow-default-target=false`, no restore (`audio_pipewire.c:162-184`).
- F32/48k/FL-FR format check (`:71-85`). Opening and closing follow demand (`on_wake` → `audio_pw_update`).
- Terminal failure on sink removal, on a foreign link, on metadata/default change when resolved from `"default"`, and on core error (`:192-277`, `:291-300`).
- Discontinuity and timestamp handling, with `SPA_CHUNK_FLAG_EMPTY` delivered as silence (`:92-138`).
- The state machine unit test is registered (meson.build:2112).

Gaps:
1. **"Live record/play; sink replacement stops cleanly" is not evidenced.**
   - The only live check is the opt-in `test_host_audio --live-pipewire SINK WAV` (`tests/test_host_audio.c:832-881`, `:885`). It needs an external driver to start playback and remove the sink.
   - No driver is committed (`git grep 'live-pipewire'` matches only the test). It isn't registered in meson, and no bead note or comment records a run.
   - The registered test (`test_audio_pipewire_state.c`) only exercises a 3-callback fake.
   - Not tracked in any open bead (md-72z1.37 covers only the device-free `smoke-audio.py`).
   - Fix (S-M): commit a driver (null sink → `pw-play` tone → `--live-pipewire` → remove sink), register it as an opt-in/skip-77 test, run it on the Linux VM and record results.
2. **The PipeWire source never starts for a stream-only viewer host, so live "play" to the viewer is unreachable there.**
   - `host_audio_pipewire_start` is called only at `src/host/main.c:2912` (MCP-only mode, stdio or management) and `main.c:4351`, which sits inside `if (with_stream) {` (`main.c:4327`) and is further gated on `mcp_stdio || management`.
   - Meanwhile the stream-only host still offers `audio-live` to viewers (`main.c:3858-3863`), so the viewer gets a grant whose START always returns `{"error":"unavailable"}` (`main.c:1701-1715`).
   - Nobody documented or approved this deviation. The §2.9 indicator rule is applied separately for co-host at `main.c:4304-4307`.
   - Fix (S): start the backend in stream-only mode when management/local Stop exists (mirroring the co-host rule), or stop offering `audio-live` there and document it. Add a host test.

## md-72z1.22 (W4.3): ScreenCaptureKit audio: DEFERRED-TRACKED

Merge 07c21fa (3a6cc01). Files: `src/core/capture_screencapturekit.m`, `capture_sck_audio.h`, `host_audio.c:691-753`, `tests/test_capture_sck.m`, `docs/AGENT_API.md`.

Implemented:
- Audio is enabled on the **existing** SCStream via `addStreamOutput:type:Audio` plus `updateConfiguration`, with no second stream (`sck_update`).
- `excludesCurrentProcessAudio=YES`, 48 kHz/2 ch requested, `captureMicrophone=NO` on macOS 15+ (`sck_stream_config`).
- The real `AudioStreamBasicDescription` and channel layout are inspected; PCM is copied before the callback returns (`md_sck_audio_deliver` → `host_audio_push`).
- Demand-driven on/off (`sck_audio_wake`). An audio failure removes the output and keeps video (`sck_audio_fail`, retry without audio).
- Prior-authorization check only, no prompt (`md_sck_audio_available`, `sck_start` returns `MD_CAPTURE_INTERACTION_REQUIRED`).
- Tests: PCM layouts, demand gating, an audio failure that preserves geometry and video, and `config.captureMicrophone` false (`test_capture_sck.m:250-361`). The live test received real system PCM on this Mac (exit 0).
- Docs tell users to grant TCC to the installed host identity (`docs/AGENT_API.md:298-315`).

Remaining:
- **Installed-host TCC identity verified:** not done here. Only the test binary's identity was exercised. This is environment-blocked (signed installed app) and tracked in **md-72z1.37** ("macOS TCC prompts and native file dialogs"; installed audio smoke on the pinned macOS 13.0 release build).

Cross-reference (counted under W4.5): `host_audio_prepare_sck` arms SCK audio only when `audio-record` is enabled (`host_audio.c:742`), so a macOS `audio-live`-only policy never gets a source.

## md-72z1.23 (W4.4): WASAPI endpoint loopback: GAPS

Merges 4ed1b18 (38d169d, 53e7bd0, d954546). Files: `src/host/audio_wasapi.cpp`, `audio_wasapi.h`, `audio_wasapi_host.c`, `audio_wasapi_notice.h`, `tests/test_audio_wasapi.cpp`, `capability_policy.c`, `docs/access.md`.

Implemented:
- Event-driven shared-mode loopback (`AUDCLNT_STREAMFLAGS_LOOPBACK | EVENTCALLBACK`) on a named render endpoint or `"default"`, with the endpoint pinned once (`audio_wasapi.cpp:91-105`, `:228-276`).
- `GetMixFormat` is parsed, accepting only mono/FL-FR float or s16 with a matching channel mask (`:38-58`).
- SILENT buffers become zero PCM. Discontinuity and timestamp errors mark gaps; a startup discontinuity is skipped (`:60-82`).
- The stream opens and closes on demand (`capture_loop`).
- Stops on device removal, state change, default change, session lock/logoff/disconnect; requires an unlocked session at start (`audio_wasapi_notice.h`, `SessionNotice`).
- No microphone and no process-loopback header. Docs disclose the endpoint-wide scope (`docs/access.md:125-130`).
- The unit test is registered for Windows (meson.build:1066-1069). The close reason honestly says only unit tests ran and the product build did not.

Gaps:
1. **"ARM64 silent-buffer, loss and endpoint-change behavior qualified" is only unit-level.**
   - `tests/test_audio_wasapi.cpp` feeds hand-built flag combinations into `audio_wasapi_packet` and calls `EndpointNotice` methods directly.
   - No real `IAudioClient` loopback was run on an ARM64 endpoint: no real silent buffers, device disable/removal, default change or lock.
   - Untracked: md-72z1.37 lists only the device-free MSI smoke.
   - Fix (M): run a live qualification on the ARM64 VM (play a tone → record a clip → disable the endpoint / switch default / lock → confirm INTERRUPTED and unavailable) and record it. If the VM has no render device, file it in md-72z1.37.
2. **Same stream-only wiring hole as W4.2:** `host_audio_wasapi_start` is called only at `main.c:2915` and `main.c:4354` (inside `if (with_stream)` with `mcp_stdio || management`). Fix (S), shared with the W4.2 fix.

Nit: on Windows, `audio_source` silently defaults to `"default"` when omitted (`capability_policy.c:197-200`). The plan says "a locally named render endpoint". Enabling audio in the policy is still explicit local enablement (owner decision 3), and the behavior is documented.

## md-72z1.24 (W4.5): SDL playback + A/V scheduling: GAPS

Merge 41cfa27 (29b24c1, 6ca7af4, c22501f). Files: `src/client/audio_playback.{h,c}`, `src/client/main.c`, `ui.{h,cpp}`, `src/host/main.c` (writer lane, sink, video_clock), `src/core/encode.{c,h}`, `tests/test_audio_playback.c`, `tests/test_host_binding.c`.

Implemented against §2.6 (Live, A/V timing):
- **Viewer controls:** starts muted, SDL audio opened only on Unmute (`client_audio_start`), 48 kHz stereo requested with `SDL_AudioStream` conversion to the obtained format (`audio_playback.c:37-51`).
- **Jitter buffer:** 60 ms target (`JITTER`=3 blocks), 4 slots; late blocks dropped; up to 3 PLC blocks then reset (`:85-151`).
- **Clearing:** buffers clear on reset, revocation, grant loss, Mute, disconnect and writer stop (`client_audio_stop`, `client_stop_writer`, the grant handler at `main.c:3264-3266`).
- **video_clock:** STATE is emitted from the writer commit point immediately before the video packet, with sequence+1 pairing, as two sends that close the stream on failure (`src/host/main.c:421-460`). The client joins by sequence, discards stamps on decode failure, and invalidates on revision change.
- **Audio-led playout:** holds early video at most 60 ms and drops video more than 100 ms late after decode, so reference frames are still fed (`md_audio_video_schedule`, `on_decoded`).
- **render.c:** not modified, which matches the plan ("render.c keeps ownership of SDL video"). Audio closes its own device before SDL shutdown.
- **Host wire path test:** `test_audio_live_stream` (`tests/test_host_binding.c` +96) covers START, credit, DATA timestamp, video_clock pairing and local Stop.

Gaps:
1. **p95 latency ≤250 ms / p95 A/V skew ≤100 ms "on a clean local route" is not measured.**
   - `tests/test_audio_playback.c` is a closed-loop simulation. Arrival times are generated (`t == base + arrived*20 + 26 + (arrived*7)%17`), video readiness is assumed (`capture + 40 ms`), and the SDL device is disabled (`md_audio_playback_create(false)`).
   - Its printed "Simulated p95 … 86.0 ms / 0.0 ms" says nothing about the real host→stream→client→SDL path.
   - §5 requires a synthetic click/flash fixture through the real path, recorded distributions, and no growth under congestion. None exists, and it's untracked (not in md-72z1.37).
   - Fix (M): a real local-route harness (host with a fixture audio/video source → client → measure SDL-queued audio vs. presented frames), recording p95 and a congestion run.
2. **Live audio isn't armed on the main viewer configuration.**
   - **Linux/Windows stream-only host:** the backends never start (W4.2 gap 2 / W4.4 gap 2: `main.c:4327-4355`, `2912-2915`), yet `audio-live` is offered (`main.c:3858-3863`).
   - **macOS:** `host_audio_prepare_sck` requires `MD_FEATURE_AUDIO_RECORD` (`host_audio.c:742`), so a policy enabling only `audio-live` never arms SCK audio, and every viewer START returns `unavailable` (`main.c:1712-1715`). W4.3 wrote this gate in the record-only phase and W4.5 didn't widen it.
   - The only end-to-end test injects PCM into a fixture source (`test_audio_live_stream`), so this is invisible to the suite.
   - Fix (S): accept `AUDIO_LIVE | AUDIO_RECORD` in `host_audio_prepare_sck`, start PipeWire/WASAPI for stream-only hosts that have a local Stop (or stop offering the feature), and add a host-level test per mode.

## md-72z1.25 (W4.6): Audio dependencies + installed qualification: DEFERRED-TRACKED

Merge 27a11dc (cf70922).

Landed and verified statically:
- **Debian:** build deps plus a dpkg control check for `libopus0`, `libogg0`, `libswresample*`, `libspeexdsp1` (`packaging/linux/debian/build-deb.sh`, `build-packages.txt`).
- **RPM / AUR / Linux build:** RPM `BuildRequires` pkgconfig opus/ogg/libswresample/speexdsp. AUR depends on opus/libogg/speexdsp, with ffmpeg supplying swresample. Native FFmpeg libs must resolve to distro dirs (`produce.py`). `build.sh` sets audio enabled for native and disabled for OCI, matching the plan's OCI row.
- **macOS:** pinned opus 1.6.1, libogg 1.3.6, speexdsp 1.2.1 (`deps.lock.json`, `build-deps.py`). The private FFmpeg is built with `--enable-swresample`, checked fail-closed in `config.h`, and the H.264 encoder inventory is unchanged (`build-minimal-lgpl.sh`). `build-app.sh` runs `smoke-audio.py` on the bundled host.
- **Windows:** `runtime-licenses.json` entries. `stage.py` allows `swresample-*` and forces it to resolve privately. `build-arm64.sh` requires opus/ogg/speexdsp and runs `smoke-audio.py` on the staged exe.
- **Flatpak:** Opus module for the client only, `--socket=pulseaudio` with the documented wider permission (`finish-args.md`), no host resamplers.
- **AppImage:** fails closed without libopus (`assemble.py`).
- **Notices and source offers:** `THIRD_PARTY_NOTICES.md` rows, `reviewed-source-pins.json`, `source_offers.py` (host-only libs only on Metadesk.app).
- **Smoke:** `packaging/smoke-audio.py` (closure check plus `--check-audio`) with a unit test (`test-smoke-audio.py`, meson.build:2001-2002). `metadesk-host --check-audio` (`src/host/main.c:4745-4789`) is registered as `Host audio capability probe` and passes. `release/linux.sh` runs the smoke inside the .deb and .rpm containers.

Remaining (all environment- or release-blocked, all tracked in **md-72z1.37**):
- Installed audio smoke on RPM, AUR, Flatpak, AppImage, the pinned macOS 13.0 release build and the Windows MSI.
- Release SBOM generation (the "SBOMs regenerated" half of the acceptance).
- The carried W2.3 remainder: `smoke-screenshot.py` on each installed artifact.

The close reason's claims (macOS suite, .deb smoke, CLANGARM64 compile, follow-up bead) are consistent with the code. `smoke-audio.py` is explicitly documented as not qualifying live audio (`packaging/README.md:187-195`), and the live-audio qualification gaps are counted under W4.2, W4.4 and W4.5 above.

---

## GAP list (all untracked)

1. **W4.2:** no recorded live PipeWire record/play or sink-replacement run. The opt-in `--live-pipewire` test has no committed driver and isn't registered (`tests/test_host_audio.c:832-885`). Size S-M.
2. **W4.2 / W4.4 / W4.5:** PipeWire and WASAPI never start in a stream-only host (`src/host/main.c:2912-2915`, `4327-4355`), although `audio-live` is offered (`main.c:3858-3863`). Live viewer audio always returns `unavailable` there. Size S.
3. **W4.5 (macOS):** `host_audio_prepare_sck` gates on `MD_FEATURE_AUDIO_RECORD` only (`src/host/host_audio.c:742`), so an `audio-live`-only policy never arms SCK audio. Size S (one mask plus a test).
4. **W4.4:** WASAPI "ARM64 silent-buffer, loss, endpoint-change qualified" rests only on injected-flag and synthetic-notification unit tests (`tests/test_audio_wasapi.cpp`). No live endpoint run. Size M (or move into md-72z1.37 if the VM has no render device).
5. **W4.5:** the p95 latency/skew acceptance is met only by a deterministic simulation (`tests/test_audio_playback.c:33-65`). There is no real local-route click/flash measurement or congestion run as §5 requires. Size M.

Nit (not a gap): the W4.1 resampler benchmark has no recorded results and compares speed only, not matched quality (`audio_resampler.c:14`, `tests/bench_audio_resampler.c`).
