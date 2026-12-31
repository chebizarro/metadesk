"""No browser, desktop, container, credentials, or vendor API required."""
import base64
import json
import os
import subprocess
import struct
from copy import deepcopy
import zlib
import sys
import tempfile
import unittest
from pathlib import Path

from eval import HERE, TASKS, AdapterError, Mcp, child, empty_report, replay
from fixture import OUTCOMES, Evidence
from png_marker import check_markers

VIEWPORT = {"width": 1, "height": 1, "scale": 1}
PNG = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aN6kAAAAASUVORK5CYII="


HYBRID_VIEWPORT = {"width": 800, "height": 600, "scale": 1}


def png_chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


HYBRID_PNG = base64.b64encode(
    b"\x89PNG\r\n\x1a\n"
    + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 800, 600, 8, 2, 0, 0, 0))
    + png_chunk(b"IDAT", zlib.compress(bytes((800 * 3 + 1) * 600)))
    + png_chunk(b"IEND", b"")
).decode("ascii")


def text_block(**meta):
    return {"type": "text", "text": json.dumps(meta)}


def observation_result(meta):
    return {"content": [
        text_block(state="ready", effect="none", injection="none", width=800, height=600,
                   scale={"x": 1, "y": 1}, fresh=False, coordinate_reference=True, **meta),
        {"type": "image", "mimeType": "image/png", "data": HYBRID_PNG},
    ]}


def replay_canned(*args):
    replay(*args, check_frame=lambda *_: None)


def result(frame, *, width=1, injected=True):
    meta = dict(state="ready", effect="unverified" if injected else "none",
                injection="submitted" if injected else "none", screenshot_id=f"frame-{frame}",
                width=width, height=1, scale={"x": 1, "y": 1}, fresh=injected,
                coordinate_reference=True)
    return {"content": [
        {"type": "text", "text": json.dumps(meta)},
        {"type": "image", "mimeType": "image/png", "data": PNG},
    ]}


class ReplayTests(unittest.TestCase):
    def test_tasks_and_independent_outcomes(self):
        self.assertEqual(TASKS.keys(), OUTCOMES.keys())
        for name, task in TASKS.items():
            with self.subTest(task=name), tempfile.TemporaryDirectory() as root:
                evidence = Evidence(name, Path(root))
                self.assertTrue(evidence.submit({"event": "ready", **VIEWPORT}))
                self.assertFalse(evidence.success(), "readiness is not success")
                evidence.submit({"event": "focus", "target": "fixture"})
                self.assertEqual(task["outcome"], OUTCOMES[name][-1])
                self.assertEqual([s["event"] for s in task["trace"] if "event" in s], OUTCOMES[name])
                report = empty_report(name, "pixel", 1)
                requests = []

                def computer(args):
                    requests.append(args)
                    n = len(requests)
                    if n > 1:
                        step = task["trace"][n - 2]
                        self.assertEqual(args["action"], step["action"])
                        self.assertIs(args["screenshot_after"], True)
                        if "coordinate" in step or "path" in step:
                            self.assertEqual(args["coordinate_space"], "normalized_1000")
                            self.assertEqual(args["screenshot_id"], f"frame-{n - 1}")
                        if "focus_after" in step:
                            evidence.submit({"event": "focus", "target": step["focus_after"]})
                        if "event" in step:
                            self.assertTrue(evidence.submit(dict(event=step["event"], name="Ada",
                                                                 reference="MD42", file="note.txt")))
                    return result(n, injected=n > 1)

                replay_canned(computer, evidence, VIEWPORT, task, report, 0)
                steps = len(task["trace"])
                self.assertEqual(requests[0], {"action": "screenshot", "max_long_edge": 1280})
                self.assertEqual(report["steps"], steps)
                self.assertEqual(report["mcp_calls"], steps + 1)
                self.assertEqual(report["images"], steps + 1)
                self.assertEqual(report["image_tokens_estimated"], steps + 1)
                self.assertEqual(report["image_bytes"], (steps + 1) * len(base64.b64decode(PNG)))
                self.assertEqual(report["image_base64_bytes"], (steps + 1) * len(PNG))
                self.assertTrue(report["success"])

    def test_cannot_claim_fixture_success_early_or_with_wrong_form(self):
        with tempfile.TemporaryDirectory() as root:
            evidence = Evidence("fill-form", Path(root))
            self.assertFalse(evidence.submit({"event": "form-submitted", "name": "Ada", "reference": "MD42"}))
            evidence.submit({"event": "ready", **VIEWPORT})
            self.assertFalse(evidence.submit({"event": "form-submitted", "name": "Ada", "reference": "wrong"}))
            self.assertFalse(evidence.success())

    def test_host_refusal_aborts_trace(self):
        name = "fill-form"
        with tempfile.TemporaryDirectory() as root:
            report = empty_report(name, "pixel", 1)
            def computer(args):
                if args["action"] == "screenshot":
                    return result(1, injected=False)
                return {"isError": True, "content": [{"type": "text", "text": '{"code":"refused","message":"stop"}'}]}
            with self.assertRaises(AdapterError) as caught:
                evidence = Evidence(name, Path(root))
                evidence.submit({"event": "focus", "target": "fixture"})
                replay_canned(computer, evidence, VIEWPORT, TASKS[name], report, 0)
            self.assertEqual(caught.exception.code, "refused")
            self.assertEqual(report["steps"], 1)
            self.assertEqual(report["mcp_calls"], 2)
            self.assertFalse(report["success"])

    def test_without_fixture_evidence_injection_does_not_pass(self):
        name = "open-app"
        with tempfile.TemporaryDirectory() as root:
            report = empty_report(name, "pixel", 1)
            with self.assertRaisesRegex(TimeoutError, "notes-opened"):
                evidence = Evidence(name, Path(root))
                evidence.submit({"event": "focus", "target": "fixture"})
                replay_canned(lambda _: result(1), evidence, VIEWPORT, TASKS[name], report, 0)
            self.assertFalse(report["success"])

    def test_rejects_wrong_viewport_before_input(self):
        name = "open-app"
        with tempfile.TemporaryDirectory() as root:
            report = empty_report(name, "pixel", 1)
            with self.assertRaisesRegex(AdapterError, "does not cover"):
                replay_canned(lambda _: result(1), Evidence(name, Path(root)), {**VIEWPORT, "width": 4},
                       TASKS[name], report, 0)
            self.assertEqual(report["steps"], 0)

    def test_rejects_image_metadata_mismatch(self):
        name = "open-app"
        with tempfile.TemporaryDirectory() as root:
            report = empty_report(name, "pixel", 1)
            with self.assertRaisesRegex(AdapterError, "dimensions differ") as caught:
                replay_canned(lambda _: result(1, width=2), Evidence(name, Path(root)), VIEWPORT, TASKS[name], report, 0)
            self.assertEqual(caught.exception.injection, "submitted")

    def test_wrong_focus_blocks_input(self):
        name = "open-app"
        with tempfile.TemporaryDirectory() as root:
            report = empty_report(name, "pixel", 1)
            evidence = Evidence(name, Path(root))
            evidence.submit({"event": "focus", "target": "away"})
            with self.assertRaisesRegex(RuntimeError, "lost focus"):
                replay_canned(lambda _: result(1), evidence, VIEWPORT, TASKS[name], report, 0)
            self.assertEqual(report["mcp_calls"], 1)
            self.assertEqual(report["steps"], 0)

    def test_visual_markers(self):
        colors = [(20, 180, 160), (220, 65, 100)]
        # Two pixels in an RGB row with a Sub filter.
        row = bytes([1, *colors[0], *((b - a) % 256 for a, b in zip(*colors))])
        png = (b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 1, 8, 2, 0, 0, 0))
               + png_chunk(b"IDAT", zlib.compress(row)) + png_chunk(b"IEND", b""))
        check_markers(png, 2, 1, colors)
        with self.assertRaisesRegex(ValueError, "marker missing"):
            check_markers(png, 2, 1, list(reversed(colors)))

    def test_hybrid_recorded_traces(self):
        fixtures = json.loads((HERE / "hybrid-observations.json").read_text())
        self.assertEqual(fixtures.keys(), TASKS.keys())
        for name, task in TASKS.items():
            with self.subTest(name=name), tempfile.TemporaryDirectory() as root:
                trace = task["hybrid_trace"]
                records = fixtures[name]
                self.assertEqual(len(trace), len(task["trace"]))
                self.assertEqual(len(records), len(trace) + 1)
                evidence = Evidence(name, Path(root))
                evidence.submit({"event": "ready", **HYBRID_VIEWPORT})
                evidence.submit({"event": "focus", "target": "fixture"})
                report = empty_report(name, "hybrid", 1)
                calls = []

                def computer(args):
                    calls.append(args)
                    n, input_step = divmod(len(calls) - 1, 2)
                    if not input_step:
                        self.assertEqual(args, {"action": "observe", "max_long_edge": 1280})
                        return observation_result(records[n])
                    step = trace[n]
                    expected = {k: v for k, v in step.items() if k not in
                                ("target_name", "event", "focus_after", "focus_before")}
                    expected["screenshot_after"] = False
                    if "target_name" in step:
                        # Wire IDs are observation-local, and the record changes
                        # mark number between frames.
                        expected["target_id"] = records[n]["marks"][-1]["id"]
                        expected["screenshot_id"] = records[n]["screenshot_id"]
                    if "start_coordinate" in step:
                        expected["coordinate_space"] = "normalized_1000"
                    self.assertEqual(args, expected)
                    if "focus_after" in step:
                        self.assertTrue(evidence.submit({"event": "focus", "target": step["focus_after"]}))
                    if "event" in step:
                        self.assertTrue(evidence.submit(dict(event=step["event"], name="Ada",
                                                             reference="MD42", file="note.txt")))
                    return {"content": [text_block(state="ready", effect="unverified", injection="submitted")]}

                replay_canned(computer, evidence, HYBRID_VIEWPORT, task, report, 0)
                self.assertTrue(report["success"])
                self.assertEqual(report["steps"], len(trace))
                self.assertEqual(report["mcp_calls"], len(trace) * 2 + 1)
                self.assertEqual(report["images"], len(trace) + 1)
                self.assertEqual(report["observations"], len(records))
                self.assertEqual(report["marks_seen"], sum(len(r["marks"]) for r in records))

    def test_hybrid_requires_unique_mark_in_complete_observation(self):
        fixtures = json.loads((HERE / "hybrid-observations.json").read_text())
        for code in ("mark_missing", "mark_ambiguous", "a11y_unavailable", "marks_truncated"):
            with self.subTest(code=code), tempfile.TemporaryDirectory() as root:
                record = deepcopy(fixtures["open-app"][0])
                if code == "mark_missing":
                    record["marks"].pop()
                if code == "mark_ambiguous":
                    record["marks"].append({**record["marks"][-1], "id": "3"})
                if code == "a11y_unavailable":
                    record.update(a11y_status="unavailable", marks=[])
                if code == "marks_truncated":
                    record["marks_truncated"] = True
                evidence = Evidence("open-app", Path(root))
                evidence.submit({"event": "focus", "target": "fixture"})
                report = empty_report("open-app", "hybrid", 1)
                calls = []
                def computer(args):
                    calls.append(args["action"])
                    return observation_result(record)
                with self.assertRaises(AdapterError) as caught:
                    replay_canned(computer, evidence, HYBRID_VIEWPORT, TASKS["open-app"], report, 0)
                self.assertEqual(caught.exception.code, code)
                self.assertEqual(calls, ["observe"])
                self.assertFalse(report["success"])

    def test_hybrid_stale_or_moved_target_never_retries(self):
        fixtures = json.loads((HERE / "hybrid-observations.json").read_text())
        for code in ("stale_target", "stale_geometry"):
            with self.subTest(code=code), tempfile.TemporaryDirectory() as root:
                record = fixtures["navigate-menu"][0]
                evidence = Evidence("navigate-menu", Path(root))
                evidence.submit({"event": "focus", "target": "fixture"})
                report = empty_report("navigate-menu", "hybrid", 1)
                calls = []
                def computer(args):
                    calls.append(args)
                    return observation_result(record) if len(calls) == 1 else {
                        "isError": True, "content": [text_block(code=code, message="Refused")]}
                with self.assertRaises(AdapterError) as caught:
                    replay_canned(computer, evidence, HYBRID_VIEWPORT, TASKS["navigate-menu"], report, 0)
                self.assertEqual(caught.exception.code, code)
                self.assertEqual(calls, [{"action": "observe", "max_long_edge": 1280},
                                        {"action": "left_click", "screenshot_id": record["screenshot_id"],
                                         "target_id": "2", "screenshot_after": False}])
                self.assertEqual(report["steps"], 1)
                self.assertFalse(report["success"])

    def test_live_hybrid_has_same_isolation_gate(self):
        env = os.environ.copy()
        env.pop("MD_COMPUTER_EVAL_ISOLATED", None)
        proc = subprocess.run([sys.executable, str(HERE / "eval.py"), "--mode", "hybrid"],
                              check=False, capture_output=True, timeout=5, env=env)
        self.assertEqual(proc.returncode, 77)
        self.assertIn(b"disposable desktop", proc.stderr)

    def test_stdio_rpc(self):
        peer = """
import json, sys
for line in sys.stdin:
    req = json.loads(line)
    if req["method"] == "notifications/initialized":
        continue
    results = {"initialize": {"capabilities": {"tools": {}}},
               "tools/list": {"tools": [{"name": "metadesk_computer"}]},
               "tools/call": req["params"]}
    print(json.dumps({"jsonrpc": "2.0", "id": req["id"], "result": results[req["method"]]}), flush=True)
"""
        with child([sys.executable, "-u", "-c", peer], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            mcp = Mcp(proc, 3)
            mcp.initialize()
            r = mcp.computer({"action": "screenshot"})
            self.assertEqual(r, {"name": "metadesk_computer", "arguments": {"action": "screenshot"}})


def run():
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(ReplayTests)
    return 0 if unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful() else 1
