# Embedded FIPS dependencies (md-1ujr.10)

`nostrig task get --json --task-id` reported both `nostrc-1po9l` (embedded Nagle) and `nostrc-1old4` (pending bytes) open. In the dispatched macOS dependency cache (`~/Library/Caches/metadesk-md-72z1.37-macos/deps/sources/nostrc`), `fipsd/include/fips/node.h` exposes stream connect/listen/accept but no NODELAY, pending-byte query, or PCB accessor. `fipsd/src/ustack/stack.c` has only a temporary Nagle bypass around retransmission, not a stream default. The returned socket is a bridge descriptor: changing its options does not configure the hidden lwIP PCB.

No workaround or adoption was made. A feature-enabled build with the new APIs and two embedded FIPS peers is required for end-to-end measurement; the configured W4 build reports embedded FIPS disabled.
