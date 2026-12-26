#!/usr/bin/env python3
"""Exercise an installed metadesk-host and mcp-proxy on a dedicated test desktop."""

import argparse
import base64
import json
import queue
import struct
import subprocess
import threading
import time
from pathlib import Path


PNG_CAP = 5 * 1024 * 1024        # MD_MCP_PNG_MAX
NEAR_CAP_FLOOR = 5_100_000       # a near-cap PNG must exceed this
# Raw high-entropy RGB plus one filter byte per row; PNG/zlib framing adds a
# few KiB, landing the PNG inside (NEAR_CAP_FLOOR, PNG_CAP].
NEAR_CAP_RAW = 5_160_000
FRAMING_MARGIN = 16 * 1024
REGION_RAW_MAX = 1024 * 1024     # the region case stays well below the cap


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def raw_size(width, height):
    """Uncompressed PNG scanlines of an RGB region: the high-entropy PNG size."""
    return (3 * width + 1) * height


def plan(width, height):
    """Region and near-cap requests derived from the host-reported capture
    geometry. The region is centred, at most half of each dimension and
    REGION_RAW_MAX of scanlines. The near-cap case spans the full width and
    is None when the display is too small to hold it."""
    w = max(1, width // 2)
    h = max(1, min(height // 2, REGION_RAW_MAX // (3 * w + 1)))
    region = [(width - w) // 2, (height - h) // 2, w, h]

    rows = NEAR_CAP_RAW // (3 * width + 1)
    near = [0, (height - rows) // 2, width, rows] if 0 < rows <= height else None
    return region, near


def full_frame_outcome(width, height):
    """Expected full-frame result for a high-entropy screen of this size."""
    raw = raw_size(width, height)
    if raw > PNG_CAP:
        return "too_large"
    return "ready" if raw + FRAMING_MARGIN <= PNG_CAP else None  # None: either


def check_image(result, region=None, near_cap=False):
    metadata, image = result["content"]
    reported = json.loads(metadata["text"])["region"]
    require(region is None or reported == region,
            f"host reported region {reported}, requested {region}")
    require(image["type"] == "image" and image["mimeType"] == "image/png",
            "expected an MCP PNG image")
    png = base64.b64decode(image["data"], validate=True)
    require(len(png) <= PNG_CAP, f"PNG over the {PNG_CAP}-byte cap: {len(png)} bytes")
    require(not near_cap or len(png) > NEAR_CAP_FLOOR,
            f"PNG outside near-cap range: {len(png)} bytes")
    require(png.startswith(b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR")
            and png.endswith(b"\x00\x00\x00\x00IEND\xaeB`\x82"),
            "missing PNG header or complete terminator")
    width, height = struct.unpack_from(">II", png, 16)
    require([width, height] == reported[2:], "PNG dimensions do not match the reported region")
    return len(png)


def capture(request, wait=time.sleep, log=print):
    request("initialize", {"protocolVersion": "2025-03-26", "capabilities": {},
                           "clientInfo": {"name": "installed-screenshot-smoke", "version": "1"}})
    request("notifications/initialized", notification=True)
    tools = {tool["name"] for tool in request("tools/list")["tools"]}
    require({"metadesk_screenshot", "metadesk_screenshot_get",
             "metadesk_capability_cancel"} <= tools, "screenshot tools are not advertised")

    def tool(name, arguments):
        result = request("tools/call", {"name": name, "arguments": arguments})
        return json.loads(result["content"][0]["text"]), result

    def shoot(arguments):
        started, _ = tool("metadesk_screenshot", arguments)
        require(started.get("state") == "pending",
                f"screenshot did not start: {started.get('code')}")
        deadline = time.monotonic() + 5
        while True:
            metadata, result = tool("metadesk_screenshot_get", {"handle": started["handle"]})
            if metadata.get("state") != "pending" or result.get("isError"):
                return metadata, result
            require(time.monotonic() < deadline, "screenshot did not become ready")
            # Follow the operation's own backoff, not an assumed encode time.
            wait(metadata["retry_after_ms"] / 1000)

    # The full frame is the geometry probe: ready and too_large replies both
    # report the capture source's width, height and geometry generation.
    metadata, result = shoot({})
    width, height, geometry = metadata.get("width"), metadata.get("height"), metadata.get("geometry")
    require(isinstance(width, int) and isinstance(height, int) and width > 0 and height > 0
            and isinstance(geometry, str), f"host reported no capture geometry: {metadata.get('code')}")
    expected = full_frame_outcome(width, height)
    if result.get("isError"):
        require(metadata.get("code") == "too_large" and expected != "ready",
                f"full frame {width}x{height} failed: {metadata.get('code')}")
        log(f"PASS: full frame {width}x{height} is over the PNG cap and reports its geometry")
    else:
        require(expected != "too_large",
                f"full frame {width}x{height} fit the cap: the screen is not showing "
                "a high-entropy pattern")
        size = check_image(result, [0, 0, width, height])
        log(f"PASS: full frame {width}x{height} returned a {size}-byte PNG")

    region, near = plan(width, height)
    sizes = {}
    for name, rect in (("region", region), ("near-cap", near)):
        if rect is None:
            log(f"SKIP: near-cap case: a {width}x{height} display holds at most "
                f"{raw_size(width, height)} bytes of RGB scanlines; a near-cap PNG needs "
                f"{NEAR_CAP_RAW}")
            continue
        metadata, result = shoot({"geometry": geometry, "region": rect})
        require(not result.get("isError"), f"{name} {rect} failed: {metadata.get('code')}")
        sizes[name] = check_image(result, rect, near_cap=name == "near-cap")
        log(f"PASS: {name} {rect} returned a {sizes[name]}-byte PNG")
    return sizes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("installed_host", type=Path)
    parser.add_argument("url", help="signed MCP URL of the installed host on the test desktop")
    parser.add_argument("key_file", type=Path, help="disposable, live-granted NIP-98 test key")
    args = parser.parse_args()
    # Use a reader thread rather than POSIX select(): Windows pipes are not sockets.
    with subprocess.Popen([str(args.installed_host.resolve(strict=True)), "mcp-proxy",
                           "--key-file", str(args.key_file.resolve(strict=True)), "--no-sse",
                           args.url], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proxy:
        lines = queue.Queue()

        def read():
            # A cap-sized base64 response plus JSON metadata fits below 8 MiB.
            while line := proxy.stdout.readline(8 * 1024 * 1024):
                lines.put(line)
            lines.put(None)

        reader = threading.Thread(target=read, daemon=True)
        reader.start()
        ident = 0

        def request(method, params=None, notification=False):
            nonlocal ident
            message = {"jsonrpc": "2.0", "method": method, "params": params or {}}
            if not notification:
                ident += 1
                message["id"] = ident
            proxy.stdin.write((json.dumps(message) + "\n").encode())
            proxy.stdin.flush()
            if notification:
                return None
            try:
                line = lines.get(timeout=15)
            except queue.Empty:
                raise RuntimeError(f"{method}: proxy response deadline exceeded") from None
            require(line is not None and line.endswith(b"\n"), f"{method}: truncated proxy response")
            reply = json.loads(line)
            require(reply.get("id") == ident, f"{method}: wrong response ID")
            if "result" not in reply:
                error = reply.get("error", {})
                raise RuntimeError(f"{method}: RPC failed (code {error.get('code')})")
            return reply["result"]

        try:
            sizes = capture(request)
            proxy.stdin.close()
            require(proxy.wait(timeout=5) == 0, "mcp-proxy did not exit cleanly")
        finally:
            if proxy.poll() is None:
                proxy.kill()
            reader.join(timeout=5)
    print("PASS: installed mcp-proxy returned screenshots sized to the host's display"
          + ("" if "near-cap" in sizes else " (near-cap case skipped)"))


if __name__ == "__main__":
    main()
