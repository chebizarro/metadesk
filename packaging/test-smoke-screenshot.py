#!/usr/bin/env python3
"""Protocol and result checks for the installed screenshot probe."""
import base64
import json
import random
import runpy
import struct
import unittest
import zlib
from pathlib import Path

smoke = runpy.run_path(str(Path(__file__).with_name("smoke-screenshot.py")))
TOOLS = {"tools": [{"name": name} for name in (
    "metadesk_screenshot", "metadesk_screenshot_get", "metadesk_capability_cancel")]}


def chunk(kind, data):
    return (struct.pack(">I", len(data)) + kind + data
            + struct.pack(">I", zlib.crc32(kind + data)))


class InstalledScreenshotProbeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        width, height = 1310, 1320
        random_bytes = random.Random(1).randbytes
        pixels = b"".join(b"\0" + random_bytes(width * 3) for _ in range(height))
        cls.png = (b"\x89PNG\r\n\x1a\n" +
                   chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
                   chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))

    def result(self, png):
        return {"content": [
            {"text": '{"state":"ready","region":[0,0,1310,1320]}'},
            {"type": "image", "mimeType": "image/png",
             "data": base64.b64encode(png).decode()},
        ]}

    def test_collects_pending_handle_once_ready(self):
        started = {"content": [{"text": '{"state":"pending","handle":"test","retry_after_ms":100}'}]}
        pending = {"content": [{"text": '{"state":"pending","handle":"test","retry_after_ms":250}'}]}
        calls, waits = [], []

        def request(method, params=None, notification=False):
            if method != "tools/call":
                return TOOLS if method == "tools/list" else {}
            calls.append(params)
            return started if len(calls) == 1 else pending if len(calls) < 3 else self.result(self.png)

        self.assertEqual(smoke["capture"](request, wait=waits.append, clock=lambda: 0.0), len(self.png))
        self.assertEqual(calls, [
            {"name": "metadesk_screenshot", "arguments": {}},
            *[{"name": "metadesk_screenshot_get", "arguments": {"handle": "test"}}] * 2,
        ])
        # Each get waits for the host's latest retry_after_ms first.
        self.assertEqual(waits, [0.1, 0.25])

    def test_pending_past_deadline_fails(self):
        pending = {"content": [{"text": '{"state":"pending","handle":"test","retry_after_ms":2000}'}]}
        now, gets = [0.0], []

        def request(method, params=None, notification=False):
            if method != "tools/call":
                return TOOLS if method == "tools/list" else {}
            gets.append(params["name"])
            return pending

        def wait(seconds):
            now[0] += seconds

        with self.assertRaisesRegex(RuntimeError, "did not become ready"):
            smoke["capture"](request, wait=wait, clock=lambda: now[0])
        # 2 s, 2 s, then the last 1 s of the 5 s deadline: no spin of requests.
        self.assertEqual(gets.count("metadesk_screenshot_get"), 3)
        self.assertEqual(now[0], 5.0)

    def test_missing_tools_fail_before_capture(self):
        def request(method, params=None, notification=False):
            self.assertNotEqual(method, "tools/call")
            return {"tools": []}

        with self.assertRaisesRegex(RuntimeError, "not advertised"):
            smoke["capture"](request)

    def test_rejects_small_oversized_and_truncated_png(self):
        for png, error in ((self.png[:20], "near-cap"),
                           (self.png + bytes(200_000), "near-cap"),
                           (self.png[:-1], "terminator")):
            with self.subTest(error=error), self.assertRaisesRegex(RuntimeError, error):
                smoke["check_image"](self.result(png))


if __name__ == "__main__":
    unittest.main()
