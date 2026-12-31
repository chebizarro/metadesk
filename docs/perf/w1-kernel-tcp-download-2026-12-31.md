# Concurrent A/V downloads over delayed kernel TCP (md-1ujr.50)

ARM64 Ubuntu VM, archive of `798e92e` with the direct route fixture. The direct route uses one pinned TLS connection, not the application relay. For each profile, ran the unprivileged fixture inside a fresh `sudo -n unshare -n` namespace, with only its own loopback interface enabled. Added `tc qdisc add dev lo root netem delay ${d}ms limit 10000` inside that namespace for nonzero `d`; no shared interface was modified. Run `MD_ROUTE_DOWNLOAD_DIRECT_TCP=$d ./build/test_host_binding --audio-av-route` for `d=0,25,75` (one-way milliseconds). The env value controls the expected startup/tail in-flight accounting and throughput floor; it does not itself apply latency. `ss -tin state established` sampled during transfer at about 3 seconds.

| Netem delay one way | Host kernel SRTT, ms | Host app RTT EWMA, ms | Download MiB/s | Audio capture→playout p95, ms | A/V skew p95, ms | Starved / anchors | Gate |
|---|---:|---:|---:|---:|---:|---:|---|
| 0 | 0.083 | 0 | 2.140 | 113.4 | 45.7 | 0 / 1 | pass |
| 25 | 50.535 | 50 | 0.996 | 107.9 | 18.3 | 0 / 3 | fail: extra playout anchors |
| 75 | 150.874 | 152 | 0.385 | 192.0 | 57.2 | 0 / 1 | pass |

All transferred the full 1 MiB concurrently with A/V. The initial 25 ms run had one anchor; the 25 ms rerun above had three and remains a failure. The initial 75 ms run completed at 0.388 MiB/s but failed audio block accounting because the fixture initially treated the external route as undelayed. The final fixture uses the same startup/tail accounting as the corresponding application-shaped profile and retains the starvation, reset, latency, and skew checks.

A separate 75 ms `strace -f -e trace=ioctl` run confirmed successful host-side `SIOCOUTQNSD` calls and passed at 0.387 MiB/s. The trace is path evidence, not a throughput baseline (instrumentation adds overhead). Linux download progress was measured at actual kernel RTT; repeatable reset-free A/V at 50 ms was not established. Darwin's `TCP_CONNECTION_INFO` branch was **not run** on a delayed kernel link: the shared Mac requires a password for elevated shaping, and the direct fixture currently keeps the endpoints in the same network namespace on one machine. A separately reachable Mac host endpoint or authorized isolated Darwin shaper is needed before qualifying that branch.
