#!/usr/bin/env python3
"""Print per-case medians and after-minus-before deltas."""
import argparse
import json
from pathlib import Path
from statistics import median


def metrics(sample):
    values = {k: sample[k] for k in ("wire_fps", "rtt_max_ms", "terminal_echo_p95_ms")
              if sample[k] is not None}
    for role in ("host", "viewer"):
        report = sample[role]
        values[f"{role}.cpu_percent"] = 100 * report["cpu_ns"] / report["wall_ns"]
        for k in ("wall_ns", "cpu_ns"):
            values[f"{role}.{k}"] = report[k]
        stages = report["stages"]
        frames = stages["video_send" if role == "host" else "present"]["count"]
        if frames:
            values[f"{role}.cpu_ms_per_frame"] = report["cpu_ns"] / frames / 1e6
        for stage, hist in stages.items():
            if not hist["count"] and stage != "audio_missing_block":
                continue
            if stage == "audio_missing_block" and role != "viewer":
                continue
            for key, value in hist.items():
                if stage != "audio_missing_block" or key == "count":
                    values[f"{role}.{stage}.{key}"] = value
        if role == "viewer" and stages["frame_interval"]["count"]:
            h = stages["frame_interval"]
            values["viewer.frame_jitter_ns"] = h["p95_ns"] - h["p50_ns"]
    return values


def medians(*reports):
    cases = {}
    for report in reports:
        for case, runs in report["cases"].items():
            for run in runs:
                series = cases.setdefault(case, {})
                for key, value in metrics(run).items():
                    series.setdefault(key, []).append(value)
    return {case: {key: median(values) for key, values in series.items()}
            for case, series in cases.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", nargs="+", type=Path)
    parser.add_argument("--after", nargs="+", type=Path, required=True)
    args = parser.parse_args()
    before, after = (medians(*(json.loads(p.read_text()) for p in paths))
                     for paths in (args.before, args.after))
    print("case / metric                                     before           after           delta")
    for case in sorted(before.keys() | after.keys()):
        a, b = before.get(case, {}), after.get(case, {})
        print(case)
        for key in sorted(a.keys() | b.keys()):
            row = [a.get(key), b.get(key), b[key] - a[key] if key in a and key in b else None]
            print(f"  {key:44s}" + "".join(f"{v:16.3f}" if v is not None else f"{'n/a':>16s}" for v in row))


if __name__ == "__main__":
    main()
