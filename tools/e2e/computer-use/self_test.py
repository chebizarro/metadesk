"""No browser, desktop, container, credentials, or vendor API required."""
import base64
import json
import subprocess
import struct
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
        def chunk(kind, body):
            return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
        colors = [(20, 180, 160), (220, 65, 100)]
        # Two pixels in an RGB row with a Sub filter.
        row = bytes([1, *colors[0], *((b - a) % 256 for a, b in zip(*colors))])
        png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 1, 8, 2, 0, 0, 0))
               + chunk(b"IDAT", zlib.compress(row)) + chunk(b"IEND", b""))
        check_markers(png, 2, 1, colors)
        with self.assertRaisesRegex(ValueError, "marker missing"):
            check_markers(png, 2, 1, list(reversed(colors)))

    def test_hybrid_is_explicitly_pending(self):
        proc = subprocess.run([sys.executable, str(HERE / "eval.py"), "--mode", "hybrid"],
                              check=False, capture_output=True, timeout=5)
        self.assertEqual(proc.returncode, 77)
        self.assertEqual(json.loads(proc.stdout)["status"], "pending")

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
