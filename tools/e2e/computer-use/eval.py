#!/usr/bin/env python3
"""Opt-in stdio MCP replay against an isolated fixture desktop."""
import argparse
import base64
import json
import os
import platform
import queue
import signal
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from contextlib import contextmanager
from pathlib import Path

sys.dont_write_bytecode = True
from fixture import Evidence, fixture_server
from png_marker import check_markers

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "computer-adapters/python"))
from metadesk_computer import AdapterError, parse_result
from metadesk_computer.result import parse_marks

TASKS = json.loads((HERE / "tasks.json").read_text(encoding="utf-8"))
class Cancelled(BaseException):
    """Unwind context managers on timeout or SIGTERM."""


def cancel(signum, _):
    raise Cancelled(signal.Signals(signum).name)


MCP_MAX = 8 * 1024 * 1024 + 1
POINTERS = {"left_click", "right_click", "middle_click", "double_click", "triple_click",
            "mouse_move", "scroll", "left_click_drag", "left_mouse_down"}


@contextmanager
def child(argv, *, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL):
    # A fresh browser profile is not enough to guarantee its renderer children
    # exit if the browser is interrupted. Own the POSIX process group too.
    posix = os.name == "posix"
    proc = subprocess.Popen(argv, stdin=stdin, stdout=stdout, start_new_session=posix)
    try:
        yield proc
    finally:
        if proc.stdin:
            try:
                proc.stdin.close()  # MCP EOF: let the host revoke/release first.
            except OSError:
                pass
        try:
            if proc.stdin:
                proc.wait(timeout=3)
            else:
                proc.terminate()
                proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        finally:
            if posix:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            if proc.stdout:
                proc.stdout.close()


class Mcp:
    def __init__(self, proc, timeout):
        self.proc, self.timeout = proc, timeout
        self.seq = 0
        self.replies = queue.Queue(maxsize=32)
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        try:
            while line := self.proc.stdout.readline(MCP_MAX):
                if len(line) >= MCP_MAX:
                    raise ValueError("Oversized MCP response")
                value = json.loads(line)
                if not isinstance(value, dict):
                    raise ValueError("Invalid MCP response")
                # Ignore notifications, not replies for unrecognized requests.
                if "id" in value:
                    self.replies.put_nowait(value)
        except (OSError, ValueError, queue.Full):
            pass
        finally:
            try:
                self.replies.put_nowait(None)
            except queue.Full:
                pass

    def send(self, method, params=None, *, request=True):
        msg = {"jsonrpc": "2.0", "method": method, "params": params or {}}
        if request:
            self.seq += 1
            msg["id"] = self.seq
        self.proc.stdin.write(json.dumps(msg).encode("utf-8") + b"\n")
        self.proc.stdin.flush()
        if not request:
            return None
        try:
            reply = self.replies.get(timeout=self.timeout)
        except queue.Empty as exc:
            raise TimeoutError(f"MCP {method} timed out; not retried") from exc
        if reply is None:
            raise RuntimeError("MCP stdio closed or invalid")
        if reply.get("id") != msg["id"] or reply.get("jsonrpc") != "2.0" or "result" not in reply:
            raise RuntimeError(f"MCP {method} failed or returned an uncorrelated response")
        return reply["result"]

    def initialize(self):
        result = self.send("initialize", {
            "protocolVersion": "2025-03-26",
            "capabilities": {},
            "clientInfo": {"name": "metadesk-computer-replay", "version": "1"},
        })
        if not isinstance(result.get("capabilities", {}).get("tools"), dict):
            raise RuntimeError("MCP server did not negotiate tools")
        self.send("notifications/initialized", request=False)
        if not any(t.get("name") == "metadesk_computer" for t in self.send("tools/list")["tools"]):
            raise RuntimeError("metadesk_computer unavailable: check host opt-in and grants")

    def computer(self, arguments):
        return self.send("tools/call", {"name": "metadesk_computer", "arguments": arguments})


def image_metrics(shot, data):
    png = base64.b64decode(data, validate=True)
    if not png.startswith(b"\x89PNG\r\n\x1a\n") or png[12:16] != b"IHDR":
        raise ValueError("Screenshot was not PNG")
    dims = int.from_bytes(png[16:20], "big"), int.from_bytes(png[20:24], "big")
    if dims != (shot.width, shot.height):
        raise ValueError("PNG and MCP screenshot dimensions differ")
    # Reproducible workload proxy, not a provider's billing/token count.
    return png, len(data), ((shot.width + 31) // 32) * ((shot.height + 31) // 32)


def require_fullscreen(viewport, shot, meta):
    # Browser viewport covers the captured output; otherwise a normalized
    # trace could target something outside the fixture.
    extents = ((viewport["width"], shot.width, "x"), (viewport["height"], shot.height, "y"))
    if any(abs(css * viewport["scale"] * meta["scale"][axis] - delivered) > 1
           for css, delivered, axis in extents):
        raise RuntimeError("Fixture viewport does not cover the captured output")


def replay(computer, evidence, viewport, task, report, timeout, *, check_frame=check_markers):
    hybrid = report["mode"] == "hybrid"

    def invoke(args, *, image=True):
        report["mcp_calls"] += 1
        meta, shot, data = parse_result(computer(args), expect_image=image)
        if not image:
            return None, (), False
        try:
            png, encoded, tokens = image_metrics(shot, data)
            report["images"] += 1
            report["image_bytes"] += len(png)
            report["image_base64_bytes"] += encoded
            report["image_tokens_estimated"] += tokens
            require_fullscreen(viewport, shot, meta)
            check_frame(png, shot.width, shot.height, evidence.colors)
        except (ValueError, RuntimeError, zlib.error) as exc:
            raise AdapterError(str(exc), injection=meta["injection"]) from exc
        if not hybrid:
            return shot, (), False
        status, truncated, marks = parse_marks(meta, shot)
        report["observations"] += 1
        report["marks_seen"] += len(marks)
        report["truncated_observations"] += int(truncated)
        if status != "ok":
            raise AdapterError("Hybrid replay requires accessibility marks", code="a11y_unavailable")
        return shot, marks, truncated

    def snapshot():
        return invoke({"action": "observe" if hybrid else "screenshot", "max_long_edge": 1280})

    shot, marks, truncated = snapshot()
    for step in task["hybrid_trace" if hybrid else "trace"]:
        evidence.require_focus(step.get("focus_before"))
        args = {k: v for k, v in step.items()
                if k not in ("event", "focus_before", "focus_after", "target_name")}
        if args["action"] in POINTERS:
            args["screenshot_id"] = shot.screenshot_id
            if hybrid:
                # Names are fixture selectors, not wire IDs. Never reuse an
                # ID from another observation or use the box as a fallback.
                if truncated:
                    raise AdapterError("Cannot establish target uniqueness in truncated observation",
                                       code="marks_truncated")
                matches = [mark for mark in marks if mark.name == step["target_name"]]
                if len(matches) != 1:
                    raise AdapterError("Expected exactly one mark named " + step["target_name"],
                                       code="mark_ambiguous" if matches else "mark_missing")
                args["target_id"] = matches[0].id
                if "start_coordinate" in args:
                    args["coordinate_space"] = "normalized_1000"
            else:
                args["coordinate_space"] = "normalized_1000"
        args["screenshot_after"] = not hybrid
        if not hybrid:
            args["max_long_edge"] = 1280
        report["steps"] += 1
        shot, marks, truncated = invoke(args, image=not hybrid)
        if "event" in step:
            evidence.wait(step["event"], timeout)
        if "focus_after" in step:
            evidence.wait_focus(step["focus_after"], timeout)
        if hybrid:
            shot, marks, truncated = snapshot()

    evidence.wait(task["outcome"], timeout)
    report["success"] = evidence.success()
    if not report["success"]:
        raise RuntimeError("Fixture outcome did not match")


def empty_report(task, mode, trial):
    return dict(task=task, trial=trial, mode=mode, os=platform.system(), driver="recorded-mcp-stdio",
                success=False, steps=0, mcp_calls=0, images=0, image_bytes=0, image_base64_bytes=0,
                observations=0, marks_seen=0, truncated_observations=0,
                image_tokens_estimated=0, image_token_estimator="ceil(width/32)*ceil(height/32)")


def live_trial(args, name, trial):
    report = empty_report(name, args.mode, trial)
    start = time.monotonic()
    try:
        with tempfile.TemporaryDirectory(prefix="md-cu-eval-") as root:
            work = Path(root)
            evidence = Evidence(name, work)
            policy = work / "policy.json"
            fd = os.open(policy, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(fd, "w", encoding="utf-8") as out:
                json.dump({"v": 1, "enabled": ["screenshot"]}, out)
            host = [args.host, "--mcp", "--mcp-computer", "--capability-policy", str(policy), *args.host_arg]
            with fixture_server(evidence) as url, child([
                args.browser, "--kiosk", "--no-first-run", "--no-default-browser-check",
                "--disable-background-networking", "--disable-component-update",
                *(["--force-renderer-accessibility"] if args.mode == "hybrid" else []),
                f"--user-data-dir={work / 'browser'}", *args.browser_arg, url,
            ]):
                viewport = evidence.wait("ready", args.timeout)
                evidence.wait_focus("fixture", args.timeout)
                with child(host, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
                    mcp = Mcp(proc, args.timeout)
                    mcp.initialize()
                    replay(mcp.computer, evidence, viewport, TASKS[name], report, args.timeout)
    except (AdapterError, OSError, RuntimeError, ValueError, KeyError) as exc:
        report["error"] = str(exc)
        report["success"] = False
        if isinstance(exc, AdapterError):
            report.update(code=exc.code, injection=exc.injection)
    except Cancelled as exc:
        report.update(error="Replay cancelled: " + str(exc), status="cancelled")
        print(json.dumps(report), flush=True)
        raise
    report["elapsed_ms"] = round((time.monotonic() - start) * 1000)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--mode", choices=("pixel", "hybrid"), default="pixel")
    parser.add_argument("--host")
    parser.add_argument("--browser", default=os.environ.get("MD_COMPUTER_EVAL_BROWSER"))
    parser.add_argument("--host-arg", action="append", default=[])
    parser.add_argument("--browser-arg", action="append", default=[])
    parser.add_argument("--task", choices=TASKS, action="append", help="Defaults to all five tasks")
    parser.add_argument("--trials", type=int, default=1)
    parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--deadline", type=int, default=540, help="Whole-run deadline in seconds")
    args = parser.parse_args()
    if args.self_test:
        import self_test
        return self_test.run()
    if os.environ.get("MD_COMPUTER_EVAL_ISOLATED") != "1":
        print("NOT RUN: set MD_COMPUTER_EVAL_ISOLATED=1 only in a disposable desktop session", file=sys.stderr)
        return 77
    if os.name != "posix":
        print("NOT RUN: live process-group cleanup is only implemented for POSIX", file=sys.stderr)
        return 77
    if not args.host or not args.browser:
        parser.error("live replay needs --host and a Chromium executable (--browser or MD_COMPUTER_EVAL_BROWSER)")
    if not 1 <= args.trials <= 100 or not 0 < args.timeout <= 120:
        parser.error("trials must be 1–100; timeout must be in (0,120] seconds")
    if args.deadline <= 0:
        parser.error("deadline must be positive")
    signal.signal(signal.SIGTERM, cancel)
    signal.signal(signal.SIGINT, cancel)
    signal.signal(signal.SIGALRM, cancel)
    signal.alarm(args.deadline)
    total = passed = 0
    for trial in range(1, args.trials + 1):
        for name in args.task or TASKS:
            result = live_trial(args, name, trial)
            print(json.dumps(result), flush=True)
            total += 1
            passed += result["success"]
    print(json.dumps({"kind": "summary", "mode": args.mode, "runs": total,
                      "successes": passed, "success_rate": passed / total}), flush=True)
    return 0 if total == passed else 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Cancelled:
        raise SystemExit(1)
