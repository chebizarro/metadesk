# Wave 4 Windows and Linux qualification

Base: `110b0b5`. Both VMs were shared; no reboot, dependency install, or change to the logged-in desktop was made.

## md-1ujr.8 — DXGI sparse readback: inconclusive

Reviewed `origin/perf/dxgi-dirty` at `354b2a2`. It reads final pixels at move destinations (not old move sources), bounds the number and area of copy commands, seeds the canvas with a full image when switching from mapped staging, and retains full-copy handling for scaled, rotated and overlapping outputs. Its Session 0 harness rebuilt and passed on Windows ARM64, including synthetic layout, pointer and scaler checks; Session 0 has no attached duplication output.

The active console was already running `metadesk-host` in session 1. I did not repaint or take over that desktop, so no new interactive A/B or capture-to-present sample was collected. The earlier 1024×768 run (three interleaved pairs/workload, guest load 5–59%) measured small-patch CPU ms/frame 19.899 → 16.927 and capture-acquire p50 46.137 → 41.943 ms; whole-screen CPU ms/frame 9.731 → 12.931 and acquire p50 46.137 → 46.137 ms. Those are prior bead results with overlapping per-run ranges, not new measurements or presentation latency. The candidate was not cherry-picked. Acceptance still needs an exclusive console slot and interleaved host and viewer `MD_PERF_REPORT` runs for both workloads.
