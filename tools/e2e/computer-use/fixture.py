"""Loopback-only fixture app server and independent outcome checks."""
import json
import math
import threading
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any
from uuid import uuid4

HTML = Path(__file__).with_name("fixtures.html").read_bytes()
OUTCOMES = {
    "open-app": ["notes-opened"],
    "fill-form": ["form-submitted"],
    "drag-file": ["file-archived"],
    "navigate-menu": ["actions-opened", "view-opened", "compact-selected"],
    "scroll-and-click": ["item-visible", "item-activated"],
}
FILE_CONTENT = "Metadesk fixture note\n"


class Evidence:
    def __init__(self, task: str, work: Path):
        self.task, self.work = task, work
        self.nonce = uuid4().hex
        seed = bytes.fromhex(self.nonce)
        self.colors = [tuple(seed[:3]), tuple(seed[3:6])]
        self.focus = None
        self.events: dict[str, dict[str, Any]] = {}
        self.condition = threading.Condition()
        if task == "drag-file":
            (work / "inbox").mkdir()
            (work / "archive").mkdir()
            (work / "inbox/note.txt").write_text(FILE_CONTENT, encoding="utf-8")

    def submit(self, body):
        if not isinstance(body, dict) or not isinstance(body.get("event"), str):
            return False
        event = body["event"]
        with self.condition:
            if event == "focus":
                target = body.get("target")
                if target not in ("away", "fixture", "name", "reference"):
                    return False
                self.focus = target
                self.condition.notify_all()
                return True
            allowed = ["ready", *OUTCOMES[self.task]]
            if len(self.events) >= len(allowed) or event != allowed[len(self.events)]:
                return False
            if event == "ready" and not (
                type(body.get("width")) is int and type(body.get("height")) is int
                and 1 <= body["width"] <= 16384 and 1 <= body["height"] <= 16384
                and type(body.get("scale")) in (int, float) and 0 < body["scale"] <= 8
                and math.isfinite(body["scale"])
            ):
                return False
            if event == "form-submitted" and (body.get("name"), body.get("reference")) != ("Ada", "MD42"):
                return False
            if event == "file-archived":
                if body.get("file") != "note.txt":
                    return False
                (self.work / "inbox/note.txt").rename(self.work / "archive/note.txt")
            self.events[event] = body
            self.condition.notify_all()
            return True

    def wait(self, event, timeout):
        with self.condition:
            if not self.condition.wait_for(lambda: event in self.events, timeout=timeout):
                raise TimeoutError(f"Fixture did not report {event}")
            return self.events[event]

    def wait_focus(self, target, timeout):
        with self.condition:
            if not self.condition.wait_for(lambda: self.focus == target, timeout):
                raise TimeoutError(f"Fixture did not focus {target}")

    def require_focus(self, target=None):
        with self.condition:
            if self.focus in (None, "away") or (target is not None and self.focus != target):
                raise RuntimeError("Fixture lost focus or the wrong field is focused")

    def success(self):
        with self.condition:
            if OUTCOMES[self.task][-1] not in self.events:
                return False
            if self.task == "drag-file":
                return not (self.work / "inbox/note.txt").exists() and (
                    self.work / "archive/note.txt").read_text(encoding="utf-8") == FILE_CONTENT
            return True


@contextmanager
def fixture_server(evidence):
    prefix = "/" + evidence.nonce + "/"

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            if self.path != prefix + evidence.task:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Security-Policy",
                             "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'")
            self.send_header("Content-Length", str(len(HTML)))
            self.end_headers()
            self.wfile.write(HTML)

        def do_POST(self):
            if self.path != prefix + "event":
                self.send_error(404)
                return
            try:
                size = int(self.headers.get("Content-Length", "0"))
                if not 1 <= size <= 4096:
                    raise ValueError("invalid event size")
                self.connection.settimeout(3)
                body = json.loads(self.rfile.read(size))
                accepted = evidence.submit(body)
            except (OSError, ValueError):
                accepted = False
            self.send_response(204 if accepted else 400)
            self.send_header("Content-Length", "0")
            self.end_headers()

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield f"http://127.0.0.1:{server.server_port}{prefix}{evidence.task}"
        finally:
            server.shutdown()
            thread.join()
