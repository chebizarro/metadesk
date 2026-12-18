#!/usr/bin/env python3
"""Private relay and explicit barriers for host ACL projection/cutover."""
import json
import os
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
from account_startup_fixture import Peer, Relay, matches
from test_access_cli import AccessPeer, CLIENT_PK, HOST_PK


def fanout(relay, event):
    with relay.lock:
        for peer in relay.peers:
            for sid, filters in peer.subs.items():
                if any(matches(event, filt) for filt in filters):
                    peer.send(["EVENT", sid, event])


class ProjectionPeer(AccessPeer):
    def dispatch(self, msg):
        if msg[0] == "REQ":
            filters = msg[2:]
            if any(filt.get("kinds") == [10050] for filt in filters):
                # Reply discovery has its own author-scoped REQ and EOSE.
                # There is no inbox metadata here: keep testing configured fallback.
                assert len(filters) == 1, filters
                filt = filters[0]
                assert filt.get("authors") == [CLIENT_PK] and filt.get("limit") == 1, filt
                assert set(filt) <= {"kinds", "authors", "limit", "since"}, filt
                Peer.dispatch(self, msg)
                return
            if self.server.auth_pending:
                self.send(["CLOSED", msg[1], "auth-required: pending fixture OK"])
                return
        if msg[0] == "AUTH":
            event = msg[1]
            assert event["kind"] == 22242 and event["pubkey"] == HOST_PK
            assert ["challenge", "p21-projection"] in event["tags"]
            self.server.auth_response = self, event
            self.server.auth_seen.set()
            return
        if msg[0] == "EVENT" and msg[1]["kind"] == 1059:
            Peer.dispatch(self, msg)
            return
        if msg[0] == "EVENT" and (self.server.reject or self.server.intermediate):
            # Negative case: reflect the local edit before OK false. Positive
            # case: apply a distinct intermediate winner before the edit's OK.
            fanout(self.server, self.server.intermediate or msg[1])
            assert self.server.reflected.wait(10), "bridge did not process pre-OK EVENT"
            self.server.intermediate = None
        super().dispatch(msg)


def run(binding, crypto, relay, env):
    member = ["p", CLIENT_PK]
    timestamp = int(time.time()) - 90

    def rpc(method, **params):
        return json.loads(subprocess.run([crypto, "host"], env=env, text=True, timeout=5,
                          input=json.dumps(dict(method=method, params=params)),
                          capture_output=True, check=True).stdout)

    def signed(caps, *, malformed=False, review=False, stale=False):
        nonlocal timestamp
        tags = [["d", "metadesk-allowlist"]]
        rules = [member, ["metadesk-caps", CLIENT_PK, "v1:" + caps]] if caps else []
        if review:
            tags.extend(rules)
        content = "unreadable" if malformed else "" if review else rpc(
            "nip44_encrypt", peer_pub=HOST_PK, plaintext=json.dumps(rules))
        timestamp += 1
        return rpc("sign_event", event=dict(kind=30000, pubkey=HOST_PK, tags=tags,
                   created_at=timestamp - 60 if stale else timestamp, content=content))

    full = "video,input"
    latest = signed(full)
    relay.events = {latest["id"]: latest}

    def emit(event):
        nonlocal latest
        latest = event
        with relay.lock:
            relay.events = {event["id"]: event}
        fanout(relay, event)

    url = f"ws://127.0.0.1:{relay.server_address[1]}"
    with tempfile.TemporaryFile(mode="w+") as err, subprocess.Popen(
        [binding, "--projection-fixture", url], env=env, text=True,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err,
    ) as proc:
        lines = queue.Queue()

        def read_stdout():
            for line in proc.stdout:
                lines.put(line.rstrip())
            lines.put(None)

        reader = threading.Thread(target=read_stdout)
        reader.start()
        try:
            while (line := lines.get(timeout=15)) is not None:
                print(line, flush=True)
                if not line.startswith("P21 "):
                    continue
                phase = line[4:]
                if phase == "remove-readd-before-token":
                    emit(signed(None))
                    emit(signed(full))
                elif phase in ("before-proof-commit", "reduce-bound"):
                    emit(signed("video"))
                elif phase == "restore":
                    emit(signed(full))
                elif phase == "stale-duplicate-increase":
                    fanout(relay, latest)
                    fanout(relay, signed(None, stale=True))
                    emit(signed("video,agent,input"))
                elif phase == "unreadable":
                    emit(signed(None, malformed=True))
                elif phase == "review":
                    emit(signed(full, review=True))
                elif phase == "zero":
                    emit(signed("none"))
                elif phase in ("auth-required", "closed"):
                    with relay.lock:
                        relay.auth_pending = phase == "auth-required"
                        for peer in relay.peers:
                            acl_sids = [sid for sid, filters in peer.subs.items()
                                        if any(f.get("kinds") == [30000] for f in filters)]
                            if acl_sids and phase == "auth-required":
                                peer.send(["AUTH", "p21-projection"])
                            for sid in acl_sids:
                                reason = ("auth-required: private fixture" if phase == "auth-required"
                                          else "blocked: fixture terminal refusal")
                                peer.send(["CLOSED", sid, reason])
                                del peer.subs[sid]
                elif phase == "auth-ok":
                    assert relay.auth_seen.wait(10), "host did not sign the NIP-42 challenge"
                    peer, event = relay.auth_response
                    relay.auth_pending = False
                    peer.send(["OK", event["id"], True, ""])
                elif phase == "reconnect":
                    with relay.lock:
                        for peer in relay.peers:
                            peer.request.shutdown(socket.SHUT_RDWR)
                elif phase == "negative-edit":
                    relay.reject = True
                elif phase == "reflected":
                    relay.reflected.set()
                    continue
                elif phase == "positive-edit":
                    relay.reject = False
                    relay.reflected.clear()
                    relay.intermediate = signed(full)
                else:
                    raise AssertionError(phase)
                proc.stdin.write("\n")
                proc.stdin.flush()
            assert proc.wait(timeout=5) == 0
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
            reader.join()
            err.seek(0)
            if proc.returncode:
                sys.stderr.write(err.read())


def main():
    binding, crypto = map(os.path.abspath, sys.argv[1:])
    with Relay() as relay, tempfile.TemporaryDirectory(prefix="md-p21-") as tmp:
        relay.RequestHandlerClass = ProjectionPeer
        for name in ("history_seen", "history_release", "publish_seen", "publish_release", "reflected", "auth_seen"):
            setattr(relay, name, threading.Event())
        relay.history_release.set()
        relay.publish_release.set()
        relay.closed = relay.reject = relay.auth_pending = False
        relay.intermediate = None
        thread = threading.Thread(target=relay.serve_forever)
        thread.start()
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("NOSTR_", "GNOSTR_", "MD_", "XDG_"))
               and k not in ("DBUS_SESSION_BUS_ADDRESS", "DISPLAY", "WAYLAND_DISPLAY")}
        env.update(HOME=tmp, XDG_CONFIG_HOME=tmp + "/config",
                   DBUS_SESSION_BUS_ADDRESS="unix:path=" + tmp + "/no-bus")
        try:
            run(binding, crypto, relay, env)
        finally:
            relay.shutdown()
            thread.join()


if __name__ == "__main__":
    main()
