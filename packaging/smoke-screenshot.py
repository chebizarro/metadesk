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


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def check_image(result):
    metadata, image = result["content"]
    require(image["type"] == "image" and image["mimeType"] == "image/png",
            "expected an MCP PNG image")
    png = base64.b64decode(image["data"], validate=True)
    require(5_100_000 < len(png) <= 5 * 1024 * 1024,
            f"PNG outside near-cap range: {len(png)} bytes")
    require(png.startswith(b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR")
            and png.endswith(b"\x00\x00\x00\x00IEND\xaeB`\x82"),
            "missing PNG header or complete terminator")
    width, height = struct.unpack_from(">II", png, 16)
    require([width, height] == json.loads(metadata["text"])["region"][2:],
            "PNG dimensions do not match the reported region")
    return len(png)


def capture(request, wait=time.sleep, clock=time.monotonic):
    request("initialize", {"protocolVersion": "2025-03-26", "capabilities": {},
                           "clientInfo": {"name": "installed-screenshot-smoke", "version": "1"}})
    request("notifications/initialized", notification=True)
    tools = {tool["name"] for tool in request("tools/list")["tools"]}
    require({"metadesk_screenshot", "metadesk_screenshot_get",
             "metadesk_capability_cancel"} <= tools, "screenshot tools are not advertised")

    def tool(name, arguments):
        result = request("tools/call", {"name": name, "arguments": arguments})
        metadata = json.loads(result["content"][0]["text"])
        require(not result.get("isError"), f"{name} failed: {metadata.get('code')}")
        return metadata, result

    metadata, _ = tool("metadesk_screenshot", {})
    require(metadata["state"] == "pending", "screenshot did not start")
    handle = metadata["handle"]
    deadline = clock() + 5
    # Follow actual operation state, not an assumed encoder completion time,
    # at the pace the host asks for: each get is a signed NIP-98 request.
    while (remaining := deadline - clock()) > 0:
        retry = metadata.get("retry_after_ms", 100)
        require(isinstance(retry, int) and retry >= 0, "invalid retry_after_ms")
        wait(min(retry / 1000, remaining))
        metadata, result = tool("metadesk_screenshot_get", {"handle": handle})
        if metadata["state"] == "ready":
            return check_image(result)
        require(metadata["state"] == "pending", "unexpected screenshot state")
    raise RuntimeError("screenshot did not become ready")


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
            size = capture(request)
            proxy.stdin.close()
            require(proxy.wait(timeout=5) == 0, "mcp-proxy did not exit cleanly")
        finally:
            if proxy.poll() is None:
                proxy.kill()
            reader.join(timeout=5)
    print(f"PASS: installed mcp-proxy returned a {size}-byte PNG from the host")


if __name__ == "__main__":
    main()
