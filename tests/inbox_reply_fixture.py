#!/usr/bin/env python3
"""Disjoint local inboxes; no relay-to-relay replication."""
import os
import subprocess
import sys
import threading

sys.dont_write_bytecode = True
from account_startup_fixture import Peer, Relay


class ObservedPeer(Peer):
    def dispatch(self, msg):
        with self.server.lock:
            self.server.frames.append(msg)
        super().dispatch(msg)


class ObservedRelay(Relay):
    def __init__(self):
        super().__init__()
        self.connections = 0
        self.frames = []
        self.RequestHandlerClass = ObservedPeer

    def get_request(self):
        sock, address = super().get_request()
        self.connections += 1
        return sock, address

    @property
    def url(self):
        return f"ws://127.0.0.1:{self.server_address[1]}"


def run(binary):
    ingress, inbox, canary = relays = [ObservedRelay() for _ in range(3)]
    threads = [threading.Thread(target=r.serve_forever) for r in relays]
    for thread in threads:
        thread.start()
    try:
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("NOSTR_", "GNOSTR_", "MD_"))}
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
            assert len(wraps) == 1
            assert wraps[0] == ingress.events[wraps[0]["id"]], "reply fan-out changed wrap ID"
            assert len([e for e in ingress.events.values() if e["kind"] == 1059]) == 3
            assert not any(msg[0] == "AUTH" for msg in inbox.frames)
        print("PASS: correlated answer reached the disjoint inbox; no stranger lookup or dial")
    finally:
        for relay, thread in zip(relays, threads):
            relay.shutdown()
            thread.join()
            relay.server_close()


if __name__ == "__main__":
    run(os.path.abspath(sys.argv[1]))
