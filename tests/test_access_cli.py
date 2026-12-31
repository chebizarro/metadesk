#!/usr/bin/env python3
"""Real host CLI, private NIP-5F crypto signer + NIP-01 relay; no user state."""
import json
import os
from pathlib import Path
import socketserver
import select
import struct
import subprocess
import sys
import tempfile
import threading
sys.dont_write_bytecode = True
sys.dont_write_bytecode = True
from account_startup_fixture import Relay, Peer, PrivateUnixServer

HOST_PK = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"
CLIENT_PK = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5"
HOST_NPUB = "npub10xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqpkge6d"
CLIENT_NPUB = "npub1ccz8l9zpa47k6vz9gphftsrumpw80rjt3nhnefat4symjhrsnmjs38mnyd"


class Signer(socketserver.StreamRequestHandler):
    def handle(self):
        if not getattr(self.server, "persistent", False):
            return self.serve_rpcs(None)
        with subprocess.Popen([self.server.crypto, self.server.role, "--persistent"],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as worker:
            try:
                self.serve_rpcs(worker)
            finally:
                worker.stdin.close()
                try:
                    worker.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    worker.kill()
                    worker.wait()

    def serve_rpcs(self, worker):
        def send(value):
            data = json.dumps(value).encode()
            self.wfile.write(struct.pack("!I", len(data)) + data)
            self.wfile.flush()
        send({"name": "private-md-pss", "version": 1})
        while True:
            header = self.rfile.read(4)
            if len(header) != 4:
                return
            length = struct.unpack("!I", header)[0]
            assert length <= 131072
            rpc = json.loads(self.rfile.read(length))
            if "name" in rpc:
                continue
            start = getattr(self.server, "observe_start", None)
            if start:
                start(rpc)
            if worker:
                worker.stdin.write(json.dumps(rpc).encode() + b"\n")
                worker.stdin.flush()
                assert select.select([worker.stdout], [], [], 10)[0], "fixture crypto worker timed out"
                value = json.loads(worker.stdout.readline())
            else:
                result = subprocess.run([self.server.crypto, self.server.role], input=json.dumps(rpc),
                                        capture_output=True, text=True, timeout=10)
                assert result.returncode in (0, 1) and "Sanitizer" not in result.stderr, (
                    result.returncode, result.stderr)
                value = json.loads(result.stdout) if result.returncode == 0 else None
            if value is None:
                send({"id": rpc["id"], "error": "fixture crypto operation rejected", "result": None})
                continue
            observer = getattr(self.server, "observe_result", None)
            if observer:
                observer(rpc, value)
            send({"id": rpc["id"], "error": None, "result": value})


class AccessPeer(Peer):
    def dispatch(self, msg):
        if msg[0] == "REQ":
            for filt in msg[2:]:
                assert filt.get("kinds") == [30000], filt
                assert filt.get("authors") == [HOST_PK], filt
                assert filt.get("#d") == ["metadesk-allowlist"], filt
                assert filt.get("limit") == 1, filt
            self.server.history_seen.set()
            assert self.server.history_release.wait(15), "history gate not released"
            if self.server.closed:
                self.send(["CLOSED", msg[1], "blocked: private history refused"])
                return
        if msg[0] == "EVENT":
            ev = msg[1]
            assert ev["kind"] == 30000 and ev["pubkey"] == HOST_PK
            assert ["d", "metadesk-allowlist"] in ev["tags"]
            assert len(ev["sig"]) == 128
            self.server.publish_seen.set()
            assert self.server.publish_release.wait(15), "publish gate not released"
            if self.server.reject:
                self.send(["OK", ev["id"], False, "blocked: private publish refused"])
                return
        super().dispatch(msg)


def run_contracts(host, crypto, root, env, relay, migration_only=False):
    url = f"ws://127.0.0.1:{relay.server_address[1]}"
    config = root / "accounts"
    config.mkdir(mode=0o700)
    def account(*args, ok=True):
        p = subprocess.run([host, "account", "--config-dir", str(config), *args],
                           env=env, capture_output=True, text=True, timeout=15)
        assert (p.returncode == 0) == ok, (args, p.stdout, p.stderr)
        return p
    def command(*args):
        return [host, "access", "--config-dir", str(config), "--relay", url, *args]
    def access(*args, ok=True):
        p = subprocess.run(command(*args), env=env, capture_output=True, text=True, timeout=20)
        assert (p.returncode == 0) == ok, (args, p.stdout, p.stderr)
        return p
    access("list", ok=False)
    for args in [[], ["add"], ["remove"], ["add", "npub1bad"], ["add", CLIENT_PK],
                 ["add", CLIENT_NPUB, "video,bad"], ["add", CLIENT_NPUB, "input,video"],
                 ["add", CLIENT_NPUB, ""], ["add", CLIENT_NPUB, "video,video"], ["list", "extra"], ["migrate", CLIENT_NPUB], ["migrate", CLIENT_NPUB, "all"], ["--open", "list"]]:
        p = access(*args, ok=False)
        assert p.returncode == 2, p.stderr
    account("add", "nip5f", HOST_PK, "private host")
    account("bind-role", "client", "nip5f", HOST_PK)
    access("list", ok=False)  # Never borrow the client role.
    account("bind-role", "host", "nip5f", HOST_PK)

    if not migration_only:
        relay.history_release.clear()
        relay.history_seen.clear()
        p = subprocess.Popen(command("list"), env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            assert relay.history_seen.wait(10), "no allowlist REQ"
            assert p.poll() is None, "list returned before EOSE"
        finally:
            relay.history_release.set()
        stdout, stderr = p.communicate(timeout=20)
        assert p.returncode == 0 and stdout == "", (stdout, stderr)

        access("add", HOST_NPUB)
        relay.publish_release.clear()
        relay.publish_seen.clear()
        p = subprocess.Popen(command("add", CLIENT_NPUB), env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            assert relay.publish_seen.wait(10), "no allowlist EVENT"
            assert p.poll() is None, "add returned before OK"
        finally:
            relay.publish_release.set()
        stdout, stderr = p.communicate(timeout=20)
        assert p.returncode == 0, (stdout, stderr)
        expected = {HOST_PK + "\tvideo", CLIENT_PK + "\tvideo"}
        assert set(access("list").stdout.splitlines()) == expected
        count = relay.oks
        access("add", CLIENT_NPUB)
        assert relay.oks == count, "idempotent add republished"
        access("add", CLIENT_NPUB, "video,agent,input")
        expected = {HOST_PK + "\tvideo", CLIENT_PK + "\tvideo,agent,input"}
        assert set(access("list").stdout.splitlines()) == expected
        access("add", CLIENT_NPUB)  # Omission must not silently narrow/regrant.
        assert set(access("list").stdout.splitlines()) == expected
        relay.reject = True
        access("add", CLIENT_NPUB, "none", ok=False)
        assert set(access("list").stdout.splitlines()) == expected
        access("remove", CLIENT_NPUB, ok=False)
        relay.reject = False
        assert set(access("list").stdout.splitlines()) == expected
        access("add", CLIENT_NPUB, "none")
        expected = {HOST_PK + "\tvideo", CLIENT_PK + "\tnone"}
        assert set(access("list").stdout.splitlines()) == expected
        count = relay.oks
        access("add", CLIENT_NPUB, "none")
        assert relay.oks == count, "idempotent revoke republished"
        relay.closed = True
        access("list", ok=False)
        access("add", CLIENT_NPUB, ok=False)
        relay.closed = False
        access("remove", CLIENT_NPUB)
        assert access("list").stdout.strip() == HOST_PK + "\tvideo"
        count = relay.oks
        access("remove", CLIENT_NPUB)
        assert relay.oks == count
        access("remove", HOST_NPUB)
        assert access("list").stdout == ""
    if migration_only:
        def policy(public, private=None, cipher=None):
            event = {"kind": 30000, "pubkey": HOST_PK, "created_at": 1,
                     "tags": [["d", "metadesk-allowlist"], *public], "content": cipher or ""}
            if private is not None:
                result = subprocess.run([crypto, "host"], input=json.dumps(
                    {"method": "nip44_encrypt", "params": {"peer_pub": HOST_PK, "plaintext": json.dumps(private)}}),
                    env=env, capture_output=True, text=True, timeout=15, check=True)
                event["content"] = json.loads(result.stdout)
            result = subprocess.run([crypto, "host"], input=json.dumps(
                {"method": "sign_event", "params": {"event": event}}),
                env=env, capture_output=True, text=True, timeout=15, check=True)
            event = json.loads(result.stdout)
            with relay.lock:
                relay.events = {event["id"]: event}
            return event
        public = [["p", CLIENT_PK, "video,agent,input"],
                  ["metadesk-caps", CLIENT_PK, "v1:video,agent,input"], ["p", HOST_PK]]
        source = policy(public)
        review = {key + "\tnone\tlegacy-public-review-required" for key in (CLIENT_PK, HOST_PK)}
        assert set(access("list").stdout.splitlines()) == review
        access("add", CLIENT_NPUB, "video", ok=False)
        access("remove", CLIENT_NPUB, ok=False)
        access("migrate", CLIENT_NPUB, "video", ok=False)  # no partial confirmations
        access("migrate", CLIENT_NPUB, "video", CLIENT_NPUB, "agent", HOST_NPUB, "none", ok=False)
        relay.reject = True
        access("migrate", CLIENT_NPUB, "video,agent", HOST_NPUB, "none", ok=False)
        with relay.lock:
            assert relay.events == {source["id"]: source}, "rejected migration replaced source"
        assert set(access("list").stdout.splitlines()) == review
        relay.reject = False
        relay.publish_seen.clear()
        relay.publish_release.clear()
        p = subprocess.Popen(command("migrate", CLIENT_NPUB, "video,agent", HOST_NPUB, "none"),
                             env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            assert relay.publish_seen.wait(15)
            assert p.poll() is None, "migration returned before OK"
            with relay.lock:
                assert source["id"] in relay.events, "source lost before OK"
        finally:
            relay.publish_release.set()
        stdout, stderr = p.communicate(timeout=20)
        assert p.returncode == 0, (stdout, stderr)
        assert "historical public copies cannot be erased" in stderr
        assert set(access("list").stdout.splitlines()) == {CLIENT_PK + "\tvideo,agent", HOST_PK + "\tnone"}
        with relay.lock:
            private_event = max(relay.events.values(), key=lambda e: e["created_at"])
        assert private_event["tags"] == [["d", "metadesk-allowlist"], ["metadesk-acl", "features-v1"]]
        assert CLIENT_PK not in private_event["content"] and "v1:" not in private_event["content"]
        # Mixed policy never silently unions public and private authorization.
        policy([["p", HOST_PK]], [["p", CLIENT_PK], ["metadesk-caps", CLIENT_PK, "v1:agent"]])
        assert set(access("list").stdout.splitlines()) == review
        access("migrate", HOST_NPUB, "none", CLIENT_NPUB, "agent")
        assert set(access("list").stdout.splitlines()) == {HOST_PK + "\tnone", CLIENT_PK + "\tagent"}
        policy([], cipher="tampered")
        access("list", ok=False)
        access("add", CLIENT_NPUB, "video", ok=False)
        access("migrate", ok=False)  # unreadable is not empty
        policy([])
        access("migrate")  # explicit empty migration still writes encrypted []
        assert access("list").stdout == ""
        print("PASS: explicit complete scope migration, OK/rejection/source preservation, private-only wire, mixed review, unreadable denial")
    # Saved host selection must be checked against the actual signer owner.
    relay.server_role = None
    metadata = config / "management.json"
    data = json.loads(metadata.read_text())
    for entry in data["accounts"]:
        if entry["backend"] == "nip5f":
            entry["pubkey"] = CLIENT_PK
    data["roles"]["host"]["pubkey"] = CLIENT_PK
    data["roles"]["client"]["pubkey"] = CLIENT_PK
    metadata.write_text(json.dumps(data))
    access("list", ok=False)


def main():
    syntax_only = "--syntax-only" in sys.argv
    migration_only = "--migration-only" in sys.argv
    host, crypto = map(os.path.abspath, [a for a in sys.argv[1:] if a not in ("--syntax-only", "--migration-only")])
    with tempfile.TemporaryDirectory(prefix="md-pss-") as tmp:
        root = Path(tmp).resolve()
        home = root / "home"
        home.mkdir(mode=0o700)
        env = {k: v for k, v in os.environ.items() if not k.startswith(("NOSTR_", "GNOSTR_", "MD_", "XDG_"))
               and k not in ("DBUS_SESSION_BUS_ADDRESS", "DISPLAY", "WAYLAND_DISPLAY")}
        env.update(HOME=str(home), XDG_CONFIG_HOME=str(home / ".config"),
                   NOSTR_SIGNER_SOCK=str(root / "signer.sock"),
                   DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(root / "no-bus"))
        if syntax_only:
            base = [host, "access", "--config-dir", str(root / "syntax")]
            for args in [[], ["add"], ["remove"], ["add", "npub1bad"], ["add", CLIENT_PK],
                         ["add", CLIENT_NPUB, "video,bad"], ["add", CLIENT_NPUB, "input,video"],
                 ["add", CLIENT_NPUB, ""], ["add", CLIENT_NPUB, "video,video"], ["list", "extra"], ["migrate", CLIENT_NPUB], ["migrate", CLIENT_NPUB, "all"], ["--open", "list"]]:
                p = subprocess.run([*base, *args], env=env, capture_output=True, text=True, timeout=10)
                assert p.returncode == 2, (args, p.stdout, p.stderr)
            p = subprocess.run([*base, "list"], env=env, capture_output=True, text=True, timeout=10)
            assert p.returncode == 1 and "host account restore" in p.stderr, p.stderr
            print("access CLI syntax and absent-host-role contracts passed")
            return
        signer = PrivateUnixServer(env["NOSTR_SIGNER_SOCK"], Signer)
        signer.crypto, signer.role = crypto, "host"
        relay = Relay()
        relay.RequestHandlerClass = AccessPeer
        relay.history_seen, relay.history_release = threading.Event(), threading.Event()
        relay.publish_seen, relay.publish_release = threading.Event(), threading.Event()
        relay.history_release.set()
        relay.publish_release.set()
        relay.closed = relay.reject = False
        threads = [threading.Thread(target=s.serve_forever, daemon=True) for s in (signer, relay)]
        for t in threads:
            t.start()
        try:
            run_contracts(host, crypto, root, env, relay, migration_only)
            print(f"access CLI: private relay history/OK gates, rejection, CLOSED, host-role ownership, membership and idempotency passed ({relay.oks} OK)")
        finally:
            for s in (signer, relay):
                s.shutdown()
                s.server_close()
            for t in threads:
                t.join()


if __name__ == "__main__":
    main()
