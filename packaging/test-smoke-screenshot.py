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


def noise_png(width, height, seed=1):
    """A high-entropy RGB PNG, as an installed host encodes the test pattern."""
    random_bytes = random.Random(seed).randbytes
    pixels = b"".join(b"\0" + random_bytes(width * 3) for _ in range(height))
    idat = zlib.compress(pixels, 1)
    # libpng splits IDAT into 8 KiB chunks; keep the framing overhead realistic.
    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            b"".join(chunk(b"IDAT", idat[i:i + 8192]) for i in range(0, len(idat), 8192)) +
            chunk(b"IEND", b""))


def text(metadata, error=False):
    result = {"content": [{"type": "text", "text": json.dumps(metadata)}]}
    if error:
        result["isError"] = True
    return result


class FakeHost:
    """MCP screenshot surface of a host showing full-screen noise at a given size."""

    def __init__(self, width, height, pending_polls=1):
        self.width, self.height, self.geometry = width, height, "7"
        self.pending_polls = pending_polls
        self.ops, self.requests = {}, []

    def __call__(self, method, params=None, notification=False):
        if method != "tools/call":
            return TOOLS if method == "tools/list" else {}
        name, args = params["name"], params["arguments"]
        if name == "metadesk_screenshot":
            self.requests.append(args)
            region = args.get("region", [0, 0, self.width, self.height])
            x, y, w, h = region
            if ("region" in args and args.get("geometry") != self.geometry) or \
                    x + w > self.width or y + h > self.height:
                return text({"state": "ready", "code": "invalid_args"}, error=True)
            handle = f"{len(self.ops):032x}"
            self.ops[handle] = [region, self.pending_polls]
            return text({"state": "pending", "handle": handle, "retry_after_ms": 100})
        op = self.ops[args["handle"]]
        if op[1]:
            op[1] -= 1
            return text({"state": "pending", "handle": args["handle"], "retry_after_ms": 100})
        region = op[0]
        source = {"width": self.width, "height": self.height, "geometry": self.geometry}
        # Noise does not compress: skip encoding what must exceed the cap.
        if smoke["raw_size"](*region[2:]) > smoke["PNG_CAP"]:
            return text({**source, "state": "ready", "code": "too_large"}, error=True)
        png = noise_png(*region[2:], seed=sum(region))
        if len(png) > smoke["PNG_CAP"]:
            return text({**source, "state": "ready", "code": "too_large"}, error=True)
        result = text({**source, "state": "ready", "region": region})
        result["content"].append({"type": "image", "mimeType": "image/png",
                                  "data": base64.b64encode(png).decode()})
        return result


class InstalledScreenshotProbeTest(unittest.TestCase):
    def run_probe(self, width, height):
        host, waits, log = FakeHost(width, height), [], []
        sizes = smoke["capture"](host, wait=waits.append, log=log.append)
        # Every pending reply is followed by the host's own retry_after_ms.
        self.assertEqual(waits, [0.1] * len(host.requests))
        return host, sizes, log

    def test_geometries_derive_full_region_and_near_cap_cases(self):
        for width, height, full in ((1310, 1320, "ready"), (2560, 1440, "too_large"),
                                    (1920, 1080, "too_large"), (3024, 1964, "too_large"),
                                    (5120, 2880, "too_large")):
            with self.subTest(display=f"{width}x{height}"):
                host, sizes, log = self.run_probe(width, height)
                self.assertEqual(smoke["full_frame_outcome"](width, height) or full, full)
                region, near = smoke["plan"](width, height)
                self.assertEqual(host.requests, [
                    {}, {"geometry": "7", "region": region}, {"geometry": "7", "region": near}])
                x, y, w, h = region
                self.assertEqual((w, x, y), (width // 2, (width - w) // 2, (height - h) // 2))
                self.assertTrue(0 < h <= height // 2)
                self.assertLessEqual(smoke["raw_size"](w, h), smoke["REGION_RAW_MAX"])
                self.assertEqual((near[0], near[2]), (0, width))
                self.assertTrue(0 <= near[1] and near[1] + near[3] <= height)
                self.assertTrue(smoke["NEAR_CAP_FLOOR"] < sizes["near-cap"] <= smoke["PNG_CAP"],
                                sizes)
                self.assertTrue(log[0].startswith(f"PASS: full frame {width}x{height}"), log)
                self.assertIn("over the PNG cap" if full == "too_large" else "-byte PNG", log[0])

    def test_small_display_skips_only_near_cap(self):
        # 1512x982 is a MacBook's default logical display at 1:1 capture.
        for width, height in ((1512, 982), (800, 600), (7680, 100), (1, 1)):
            with self.subTest(display=f"{width}x{height}"):
                host, sizes, log = self.run_probe(width, height)
                region, near = smoke["plan"](width, height)
                self.assertIsNone(near)
                self.assertEqual(host.requests, [{}, {"geometry": "7", "region": region}])
                self.assertEqual(set(sizes), {"region"})
                self.assertTrue(any(line.startswith("SKIP: near-cap case: a "
                                                    f"{width}x{height} display") for line in log), log)

    def test_near_cap_floor_and_cap_hold_at_every_width(self):
        for width in (64, 640, 1310, 1311, 3840, 7680):
            rows = smoke["plan"](width, 100_000)[1][3]
            raw = smoke["raw_size"](width, rows)
            self.assertTrue(smoke["NEAR_CAP_FLOOR"] < raw <= smoke["NEAR_CAP_RAW"], (width, raw))
            self.assertLess(raw + smoke["FRAMING_MARGIN"], smoke["PNG_CAP"])

    def test_low_entropy_full_frame_over_cap_size_is_rejected(self):
        host = FakeHost(2560, 1440)
        real = host.__call__

        def compressible(method, params=None, notification=False):
            result = real(method, params, notification)
            if (params or {}).get("arguments") == {"handle": f"{0:032x}"} and result.get("isError"):
                ready = text({"width": 2560, "height": 1440, "geometry": "7", "state": "ready",
                              "region": [0, 0, 2560, 1440]})
                ready["content"].append({"type": "image", "mimeType": "image/png",
                                         "data": base64.b64encode(noise_png(4, 4)).decode()})
                return ready
            return result

        with self.assertRaisesRegex(RuntimeError, "not showing a high-entropy pattern"):

            smoke["capture"](compressible, wait=lambda s: None, log=lambda line: None)

    def test_missing_geometry_fails(self):
        def request(method, params=None, notification=False):
            if method != "tools/call":
                return TOOLS if method == "tools/list" else {}
            if params["name"] == "metadesk_screenshot":
                return text({"state": "pending", "handle": "0" * 32, "retry_after_ms": 100})
            return text({"state": "ready", "code": "unavailable"}, error=True)

        with self.assertRaisesRegex(RuntimeError, "no capture geometry: unavailable"):
            smoke["capture"](request, wait=lambda s: None, log=lambda line: None)

    def test_missing_tools_fail_before_capture(self):
        def request(method, params=None, notification=False):
            self.assertNotEqual(method, "tools/call")
            return {"tools": []}

        with self.assertRaisesRegex(RuntimeError, "not advertised"):
            smoke["capture"](request)

    def test_rejects_small_oversized_truncated_and_mismatched_png(self):
        region = [0, 0, 1310, 1320]
        png = noise_png(1310, 1320)

        def result(data, reported=region):
            return {"content": [{"text": json.dumps({"state": "ready", "region": reported})},
                                {"type": "image", "mimeType": "image/png",
                                 "data": base64.b64encode(data).decode()}]}

        self.assertEqual(smoke["check_image"](result(png), region, near_cap=True), len(png))
        for data, reported, near, error in (
                (noise_png(64, 64), [0, 0, 64, 64], True, "near-cap"),
                (png + bytes(200_000), region, False, "over the"),
                (png[:-1], region, False, "terminator"),
                (png, [0, 0, 1310, 1319], False, "requested"),
                (noise_png(64, 64), [0, 0, 64, 65], False, "dimensions")):
            with self.subTest(error=error), self.assertRaisesRegex(RuntimeError, error):
                smoke["check_image"](result(data, reported),
                                     region if error == "requested" else reported, near_cap=near)


if __name__ == "__main__":
    unittest.main()
