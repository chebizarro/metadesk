#!/usr/bin/env python3
"""Run the busy-stream fixture serially and save all process reports."""
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys

sys.dont_write_bytecode = True
from viewer_stream_session import run

CASES = {
    "720p-motion": ("1280x720", False),
    "1080p-motion": ("1920x1080", False),
    "1440p-motion": ("2560x1440", False),
    "1080p-static": ("1920x1080", True),
}


def main():
    binaries = list(map(os.path.abspath, sys.argv[1:4]))
    label = os.environ.get("MD_PERF_LABEL", "local")
    if not re.fullmatch(r"[a-zA-Z0-9_-]+", label):
        raise ValueError("MD_PERF_LABEL must contain only letters, digits, hyphens or underscores")
    repeats = int(os.environ.get("MD_PERF_RUNS", "1"))
    if repeats < 1:
        raise ValueError("MD_PERF_RUNS must be positive")
    report = {"platform": platform.platform(), "processor": platform.machine(),
              "uptime_before": subprocess.check_output(["uptime"], text=True).strip(), "cases": {}}
    only_case = os.environ.get("MD_PERF_CASE")
    latency_failures = []
    if only_case is not None and only_case not in CASES:
        raise ValueError(f"MD_PERF_CASE must be one of: {', '.join(CASES)}")
    for name, case in CASES.items():
        if only_case is not None and name != only_case:
            continue
        samples = report["cases"][name] = []
        for i in range(repeats):
            print(f"=== {name} ({i + 1}/{repeats}) ===", flush=True)
            load = os.getloadavg()
            sample = dict(run(*binaries, case=case), load_before=load,
                          load_after=os.getloadavg())
            samples.append(sample)
            if name == "720p-motion":
                latency = sample["viewer"]["stages"]["capture_to_present"]
                # Allow the histogram bucket ending at 64 Mi ns (~67 ms).
                if latency["count"] < 100 or not 0 < latency["p95_ns"] <= 67_108_864:
                    latency_failures.append(latency)
    report["uptime_after"] = subprocess.check_output(["uptime"], text=True).strip()
    from perf_compare import medians
    report["medians"] = medians(report)
    output = Path(f"perf-{label}.json").resolve()
    output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    print(f"Performance report: {output}")
    if latency_failures:
        raise SystemExit(f"720p motion capture-to-present latency guard: {latency_failures}")


if __name__ == "__main__":
    main()
