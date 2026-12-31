#!/usr/bin/env python3
"""Disjoint local inboxes; no relay-to-relay replication."""
import os
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
from account_startup_fixture import Peer, Relay


class ObservedPeer(Peer):
    def dispatch(self, msg):
        relay = self.server
        with relay.lock:
            relay.frames.append(msg)
            relay.commands.setdefault(self.client_address, set()).add(msg[0])
            if relay.measure and msg[0] == "EVENT" and msg[1]["kind"] == 1059:
                relay.wrap_received.setdefault(msg[1]["id"], time.monotonic_ns())
            client = next((e["pubkey"] for e in relay.events.values() if e["kind"] == 10050
                           and e["tags"] == [["relay", relay.client_inbox]]), None)
        if relay.role == "ingress":
            if msg[0] == "REQ" and any(f.get("kinds") == [10050] for f in msg[2:]):
                # The initial metadata EOSE is causally after configured publication.
                # A publisher that waits for discovery before its configured EVENT stalls here.
                relay.configured_reply.wait(4)  # fixture watchdog
            if msg[0] == "EVENT" and msg[1]["kind"] == 1059 and ["p", client] in msg[1]["tags"]:
                if relay.configured_reply.is_set():
                    relay.rejected.append(msg[1])
                    self.send(["OK", msg[1]["id"], False, "blocked: fixture compatibility rejection"])
                    return
                super().dispatch(msg)
                relay.configured_reply.set()
                return
        if relay.role == "inbox" and msg[0] == "EVENT" and msg[1]["kind"] == 1059:
            # Peer-only routes must never sign, even if a relay surprises us with AUTH.
            self.send(["AUTH", "unexpected-peer-challenge"])
        super().dispatch(msg)


class ObservedRelay(Relay):
    def __init__(self, role):
        super().__init__()
        self.role = role
        self.client_inbox = None
        self.configured_reply = threading.Event()
        self.rejected = []
        self.connections = 0
        self.frames = []
        self.commands = {}
        self.measure = os.environ.get("MD_PERF_INBOX_TIMING") == "1"
        self.wrap_received = {}
        self.RequestHandlerClass = ObservedPeer

    def get_request(self):
        sock, address = super().get_request()
        self.connections += 1
        return sock, address

    @property
    def url(self):
        return f"ws://127.0.0.1:{self.server_address[1]}"


def run(binary):
    ingress, inbox, canary = relays = [ObservedRelay(role) for role in ("ingress", "inbox", "canary")]
    ingress.client_inbox = inbox.url
    threads = [threading.Thread(target=r.serve_forever) for r in relays]
    for thread in threads:
        thread.start()
    try:
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("NOSTR_", "GNOSTR_", "MD_"))}
        # The fixture's direct signer must not read or reuse desktop-local
        # deny records from a developer's real or previously run host.
        with tempfile.TemporaryDirectory(prefix="md-inbox-") as private:
            env.update(HOME=private, XDG_STATE_HOME=os.path.join(private, "state"))
            result = subprocess.run([binary, "--inbox-reply-fixture", *(r.url for r in relays)],
                                    capture_output=True, text=True, env=env, timeout=45)
        sys.stdout.write(result.stdout)
        sys.stderr.write(result.stderr)
        assert "authenticated stranger reached admission and was denied" in result.stdout
        assert canary.connections == 0, "host dialed the stranger's inbox"
        assert result.returncode == 0, result.returncode
        with ingress.lock, inbox.lock:
            lists = [e for e in ingress.events.values() if e["kind"] == 10050]
            client = next(e["pubkey"] for e in lists if e["tags"] == [["relay", inbox.url]])
            filters = [f for msg in ingress.frames if msg[0] == "REQ"
                       for f in msg[2:] if 10050 in f.get("kinds", [])]
            assert len(filters) == 1, filters
            assert filters[0] == {"kinds": [10050], "authors": [client], "limit": 1}, filters
            wraps = [e for e in inbox.events.values() if e["kind"] == 1059]
            assert len(wraps) == 2
            assert ingress.configured_reply.is_set() and len(ingress.rejected) == 1
            assert all(e == ingress.events.get(e["id"]) or e in ingress.rejected for e in wraps), (
                "reply fan-out changed wrap ID")
            assert len([e for e in ingress.events.values() if e["kind"] == 1059]) == 4
            assert not any(msg[0] == "AUTH" for msg in inbox.frames)
            # The viewer subscribes to its own inbox. Only the host's
            # publishing connections must be outbound-only.
            publishers = [commands for commands in inbox.commands.values() if "EVENT" in commands]
            assert publishers and all("REQ" not in commands for commands in publishers), publishers
            if inbox.measure:
                cold = next(e["id"] for e in wraps if e["id"] in ingress.events)
                warm = ingress.rejected[0]["id"]
                for label, event_id in (("cold", cold), ("plan cached", warm)):
                    gap = (inbox.wrap_received[event_id] - ingress.wrap_received[event_id]) / 1e6
                    print(f"Inbox arrival relative to configured arrival ({label}): {gap:.3f} ms")
        print(f"PASS: host inbox publishers were outbound-only; {inbox.connections} TCP connections, "
              "no stranger lookup or dial")
    finally:
        for relay, thread in zip(relays, threads):
            relay.shutdown()
            thread.join()
            relay.server_close()


if __name__ == "__main__":
    run(os.path.abspath(sys.argv[1]))
