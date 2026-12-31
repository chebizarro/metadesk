#!/usr/bin/env python3
"""Routed bridge against private loopback relays; boundaries are protocol frames."""
import json
import os
from pathlib import Path
import tempfile
import socket
import subprocess
import sys
import threading

from account_startup_fixture import Peer, Relay


class RoutesPeer(Peer):
    def handle(self):
        try:
            super().handle()
        finally:
            self.server.disconnected.set()

    def dispatch(self, msg):
        relay = self.server
        relay.frames.append(msg)
        if msg[0] == "REQ" and any({10002, 10050}.intersection(f.get("kinds", [])) for f in msg[2:]):
            if relay.silent_metadata:
                if relay.role == "bootstrap" and not getattr(self, "authenticated", False):
                    self.send(["AUTH", "relay-cache-warm"])
                    self.send(["CLOSED", msg[1], "auth-required: cache fixture"])
                return
        if msg[0] == "AUTH" and relay.silent_metadata:
            assert msg[1]["kind"] == 22242
            assert ["relay", relay.url] in msg[1]["tags"]
            assert ["challenge", "relay-cache-warm"] in msg[1]["tags"]
            self.authenticated = True
            self.send(["OK", msg[1]["id"], True, ""])
            relay.auth_done.set()
            return
        if msg[0] == "REQ" and relay.role == "silent":
            return  # Upgraded socket, but neither EOSE, CLOSED nor a disconnect.
        if msg[0] == "REQ" and relay.role != "out" and any(1059 in f.get("kinds", []) for f in msg[2:]):
            self.send(["CLOSED", msg[1], "restricted: fixture inbox refusal"])
            return
        if msg[0] == "EVENT" and relay.role == "out":
            if relay.auth_gate:
                assert relay.auth_gate.wait(5), "cache refresh did not authenticate"
            # Observe physical retirement while the bridge is still alive
            # and awaiting this EVENT's OK, not after process teardown.
            relay.compacted = all(done.wait(5) for done in relay.retired)
        super().dispatch(msg)


class RoutesRelay(Relay):
    def __init__(self, role):
        super().__init__()
        self.RequestHandlerClass = RoutesPeer
        self.role = role
        self.frames = []
        self.disconnected = threading.Event()
        self.retired = []
        self.compacted = False
        self.silent_metadata = False
        self.auth_done = threading.Event()
        self.auth_gate = None

    @property
    def url(self):
        return f"ws://127.0.0.1:{self.server_address[1]}"


def run(binary, silent, fallback=False):
    roles = ["bootstrap", "silent", "inbox", "out", "store"]
    relays = [RoutesRelay(role) for role in roles]
    threads = []
    with socket.socket() as closed_port:
        # Reserve the address until the other fixture listeners are ready.
        closed_port.bind(("127.0.0.1", 0))
        try:
            urls = [relay.url for relay in relays]
            if not fallback:
                relays[3].retired = [relays[i].disconnected for i in ([0, 1] if silent else [0])]
            if not silent:
                urls[1] = f"ws://127.0.0.1:{closed_port.getsockname()[1]}"
            # A private URL on the same server is not approved if its scheme
            # or path is different from the operator-configured URL.
            inbox = urls[2].replace("ws://", "wss://") + "/unapproved" if fallback else urls[2]
            result = subprocess.run([binary, "events", inbox, *urls[3:]], check=True,
                                    capture_output=True, text=True, timeout=10)
            for line in result.stdout.splitlines():
                event = json.loads(line)
                relays[0].events[event["id"]] = event
            assert len(relays[0].events) == 3
            own = json.loads(result.stdout.splitlines()[0])["pubkey"]
            for relay in relays:
                thread = threading.Thread(target=relay.serve_forever)
                thread.start()
                threads.append(thread)
            if not silent:
                # Darwin can drop SYNs to a bound-only socket instead of
                # refusing them. Release the port and check the actual TCP
                # outcome to keep this distinct from the silent relay case.
                refused_address = closed_port.getsockname()
                closed_port.close()
                with socket.socket() as probe:
                    # Winsock can take about two seconds to report refusal
                    # even on loopback. A pending connect is not a refusal.
                    probe.settimeout(5 if sys.platform == "win32" else 1)
                    try:
                        probe.connect(refused_address)
                    except ConnectionRefusedError:
                        pass
                    else:
                        raise AssertionError(f"fixture port accepted a connection: {refused_address}")
            result = subprocess.run([binary, *urls, *(["fallback"] if fallback else [])],
                                    capture_output=True, text=True, timeout=35)
            assert result.returncode == 0, (result.stdout, result.stderr)
            assert ("relay-list discovery incomplete" in result.stderr) == silent, result.stderr
            assert relays[3].compacted, result.stderr
            assert ("local DM relay list has no usable targets" in result.stderr) == fallback, result.stderr
            for i, relay in enumerate(relays):
                reqs = [f for frame in relay.frames if frame[0] == "REQ" for f in frame[2:]]
                # Our own inbox, plus the relay that carries our request.
                expected_inbox = i != 1 if fallback else i in (2, 3)
                # The C test waits for one terminal response in fallback mode;
                # other relays may not process their REQs before shutdown.
                if not fallback or i == 1:
                    assert any(f.get("kinds") == [1059] and f.get("#p") == [own] for f in reqs) == expected_inbox, relay.frames
                events = [frame[1]["kind"] for frame in relay.frames if frame[0] == "EVENT"]
                assert events == {3: [1059, 1059], 4: [1]}.get(i, []), events
            if silent:
                assert any(frame[0] == "REQ" for frame in relays[1].frames), relays[1].frames
            own_authors = {e["pubkey"] for e in relays[0].events.values()}
            assert any(frame[0] == "REQ" and {f["authors"][0] for f in frame[2:]} == own_authors
                       for frame in relays[0].frames)
        finally:
            for relay, thread in zip(relays, threads):
                relay.shutdown()
                thread.join()
            for relay in relays:
                relay.server_close()


def cache_runs(binary):
    relays = [RoutesRelay(role) for role in ("bootstrap", "other", "inbox", "out", "store")]
    threads = [threading.Thread(target=relay.serve_forever) for relay in relays]
    for thread in threads:
        thread.start()
    try:
        urls = [relay.url for relay in relays]
        result = subprocess.run([binary, "events", *urls[2:]], check=True,
                                capture_output=True, text=True, timeout=10)
        for line in result.stdout.splitlines():
            event = json.loads(line)
            relays[0].events[event["id"]] = event
        with tempfile.TemporaryDirectory(prefix="md-relay-cache-") as state:
            windows = sys.platform == "win32"
            env = dict(os.environ, XDG_STATE_HOME=state, LOCALAPPDATA=state)
            for warm in (False, True):
                for relay in relays:
                    with relay.lock:
                        relay.frames.clear()
                        if warm and relay is not relays[0]:
                            relay.events.clear()
                        relay.silent_metadata = warm
                relays[3].auth_gate = relays[0].auth_done if warm else None
                result = subprocess.run([binary, *urls, "cache"], env=env,
                                        capture_output=True, text=True, timeout=20)
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert "relay-list discovery incomplete" not in result.stderr, result.stderr
                files = list((Path(state) / "metadesk" / "relay-discovery").iterdir())
                assert len(files) == 2
                if not windows:
                    assert all(f.stat().st_mode & 0o777 == 0o600 for f in files)
                snapshot = json.loads(next(f for f in files if f.name != "write.lock").read_text())
                assert sorted(json.loads(e)["kind"] for e in snapshot if e) == [10002, 10050, 10050]
                events = [frame[1]["kind"] for frame in relays[3].frames if frame[0] == "EVENT"]
                assert events == [1059, 1059], (warm, events, result.stderr)
    finally:
        for relay, thread in zip(relays, threads):
            relay.shutdown()
            thread.join()
            relay.server_close()


if __name__ == "__main__":
    run(sys.argv[1], True)
    run(sys.argv[1], False)
    run(sys.argv[1], False, fallback=True)
    cache_runs(sys.argv[1])
