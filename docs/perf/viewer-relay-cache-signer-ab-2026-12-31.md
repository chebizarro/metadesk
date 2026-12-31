# Viewer relay cache and signer setup (md-1ujr.22, md-1ujr.32)

macOS arm64, synthetic 720p60 motion, VideoToolbox, SDL dummy display/audio, private relays and loopback TCP/TLS. Each A/B is three interleaved pairs. The [paired samples](viewer-relay-cache-signer-ab-2026-12-31.json) retain uptime, load (one-minute load 95–152), and individual observations. This does not qualify a hardware display or a high-latency remote signer.

## Relay metadata: 24 historical NIP-17 wraps

Both arms use the real viewer with signed kind-10002/10050 lists and 24 valid stored gift wraps addressed to the viewer. An untimed viewer launch populates the warm cache; its publication is removed from history and its RPCs are excluded. The setup-only workload runs through first frame and audio/PTY startup. The steady-state correctness guard is unchanged. An earlier warm run of the 13-second steady-state workload failed the existing terminal echo guard (p95 above 250 ms); it is excluded, not counted as a passing pair.

| Metric | Cold | Warm |
|---|---:|---:|
| Viewer entry → REQ registered, ms | 40.17 [34.24–56.54] | 42.23 [34.79–48.07] |
| Viewer entry → request prepare, ms | 90.02 [89.84–133.33] | 99.36 [84.39–100.45] |
| **Viewer entry → first present, ms** | **270.43 [234.36–334.17]** | **270.60 [225.97–371.15]** |
| Viewer / host completed signer RPCs per run | 12 / 23 | 12 / 23 |

No first-frame speedup or RPC reduction was resolved with prompt loopback EOSE. A separate private-relay regression test withholds metadata/EOSE on warm restart, checks session exchange on cached routes, and exercises AUTH, operational inbox CLOSED, and private snapshot permissions. These are configured loopback relays, not automatically discovered private hints: existing admission cannot dial an unapproved loopback hint.

Reproduce using `MD_PERF_RELAY_CACHE=cold` or `warm`, `MD_PERF_CASE=720p-motion`, distinct `MD_PERF_LABEL`s, and `meson test -C build --benchmark --no-rebuild -j1 'stream performance'`.

## Signer process-launch waterfall

Same binary and workload, prompt EOSE, no seeded inbox or metadata, 13 seconds of steady-state traffic. Select `MD_PERF_SIGNER=spawn` (one worker per RPC) or `persistent` (one per fixture connection, now the default). No production signer code changed. Both arms completed 12 viewer / 23 host RPCs in every run. Values are median [min–max] ms; intervals overlap.

| Interval | Spawn per RPC | Persistent |
|---|---:|---:|
| Viewer entry → request prepare | 116.00 [102.13–116.07] | 114.24 [100.67–155.02] |
| Request prepare → publish | 212.49 [193.50–225.14] | 7.00 [4.72–11.96] |
| Host live DM receive → validated unwrap | 249.57 [231.68–252.40] | 5.66 [2.68–11.32] |
| Host validated unwrap → accept prepare | 15.36 [7.72–28.70] | 230.22 [220.56–434.93] |
| Accept prepare → publish | 290.65 [227.11–317.23] | 2.88 [1.55–5.40] |
| Accept publish → OK | 2.54 [0.96–3.21] | 2.44 [1.11–3.13] |
| Accept publish → viewer validated accept | 233.44 [217.11–388.88] | 8.66 [2.58–10.42] |
| Viewer TCP connect | 0.19 [0.18–0.44] | 0.16 [0.12–0.43] |
| Viewer TCP connected → TLS ready | 2.11 [2.07–3.68] | 2.18 [2.00–2.48] |
| Host TCP/TLS ready → bind | 76.54 [76.20–95.24] | 1.35 [1.02–2.83] |
| Host bind → first encoded keyframe | 69.45 [67.91–72.38] | 82.76 [76.20–86.82] |
| **Viewer entry → first present** | **1289.05 [1155.73–1477.48]** | **457.74 [456.18–716.04]** |

The faster request reaches the host earlier and exposes work previously overlapped with signing, including encoder preparation. The difference is a fixture effect, not a production crypto optimization.

| Audit `sign_event` service time | Spawn per RPC | Persistent |
|---|---:|---:|
| REQUEST | 44.94 [37.34–51.47] | 0.47 [0.19–0.78] |
| ACCEPT | 39.74 [36.71–54.66] | 0.20 [0.17–1.58] |
| CONNECT | 37.23 [36.66–46.92] | 0.44 [0.30–1.50] |

Service time excludes the paired signer identity check and caller lock queueing. CONNECT is synchronous before bind; TCP/TLS-ready through bind falls from 76.54 to 1.35 ms. In the prefilled-inbox traces, REQUEST signing starts 63–165 ms before accept preparation and finishes during that overlap. ACCEPT starts after publish OK, CONNECT after host TLS-ready and before bind. Process-per-RPC traces retain durations, not absolute RPC timestamps: Python and C used different clock origins in those runs.

Production audit scheduling and grant/bind checks were left unchanged. Persistent local signing does not show a material remaining audit bottleneck, and a background task alone would still contend on the same signer lock or could reorder records at cancellation. Follow-up md-1ujr.41 covers qualification with a high-latency signer and ordered off-path signing. Windows still uses cold discovery (md-1ujr.40).

## Nostr protocol review of this diff

- No new polling or timer close. The cache refresh uses tight per-coordinate REQs with `limit: 1`, stays subscribed through EOSE and relies on pool recovery. Cold planning may stop waiting without closing the refresh. Unavailable cache storage retains the old bounded, timeout-close fallback (category B).
- CLOSED reasons remain visible; configured AUTH-required recovery goes through the pool's AUTH and re-REQ. No discovery AUTH for hints. Operational publish still observes OK. Separate discovery and operational connections can incur separate AUTH RPCs; the normal-EOSE counts do not measure that case.
- Verified events converge by timestamp then lowest ID on ties; duplicate and older events do not replace winners. Disk merge rereads under the writer lock. Reuse verifies author, signature and timestamp and re-runs URL provenance/DNS admission. The snapshot does not register raw URLs from disk or reroute in-flight sessions.
- The protocol test uses AUTH and session exchange barriers, not sleeps; a silent relay is not treated as EOSE. Setup measurements are distinct from the steady-state guard.
