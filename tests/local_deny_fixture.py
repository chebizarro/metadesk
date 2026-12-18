#!/usr/bin/env python3
"""Durability and per-client authorization over real management IPC and a private relay."""
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
from account_startup_fixture import Relay, Peer
from acl_projection_fixture import fanout
from test_access_cli import CLIENT_PK, HOST_PK

OTHER = "f9308a019258c31049344f85f89d5229b531c845836f99b08601f113bce036f9"


class DenyPeer(Peer):
    def dispatch(self, msg):
        if msg[0] == "EVENT" and msg[1]["kind"] == 30000:
            self.server.edits.append(msg[1]["id"])
            self.send(["OK", msg[1]["id"], False, "blocked: private fixture refuses ACL writes"])
            return
        super().dispatch(msg)


def run(binding, crypto, relay, root):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("NOSTR_", "GNOSTR_", "MD_", "XDG_"))}
    env.update(HOME=str(root), XDG_STATE_HOME=str(root / "state"))
    store = root / "state/metadesk/host-settings" / HOST_PK
    record, scratch = store / "local-denies", store / "store.tmp"
    timestamp = int(time.time()) - 60

    def rpc(method, **params):
        return json.loads(subprocess.run([crypto, "host"], env=env, text=True, timeout=5,
                          input=json.dumps(dict(method=method, params=params)),
                          capture_output=True, check=True).stdout)

    def emit(keys):
        nonlocal timestamp
        timestamp += 1
        rules = [row for key in keys for row in (["p", key], ["metadesk-caps", key, "v1:video,input"])]
        content = rpc("nip44_encrypt", peer_pub=HOST_PK, plaintext=json.dumps(rules))
        ev = rpc("sign_event", event=dict(kind=30000, pubkey=HOST_PK, tags=[["d", "metadesk-allowlist"]],
                                          created_at=timestamp, content=content))
        with relay.lock:
            relay.events = {ev["id"]: ev}
        fanout(relay, ev)

    emit([CLIENT_PK, OTHER])
    url = f"ws://127.0.0.1:{relay.server_address[1]}"
    for stage in ("initial", "restart", "full", "corrupt"):
        if stage == "full":
            emit([CLIENT_PK, OTHER])
            record.write_text(json.dumps({"v": 1, "denied": [[f"{i:064x}", timestamp, ""] for i in range(256)]}))
        elif stage == "corrupt":
            record.write_text('{"v":1,"denied":[["invalid"]]}')
        with tempfile.TemporaryFile(mode="w+") as err, subprocess.Popen(
            [binding, "--local-deny-fixture", url, str(root / "host.sock"), stage],
            env=env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err,
        ) as proc:
            lines = queue.Queue()

            def read():
                for line in proc.stdout:
                    lines.put(line.rstrip())
                lines.put(None)

            reader = threading.Thread(target=read)
            reader.start()
            try:
                while (line := lines.get(timeout=15)) is not None:
                    print(line, flush=True)
                    if not line.startswith("P21 "):
                        continue
                    phase = line[4:]
                    if phase == "deny-write-fail":
                        assert not (root / "state").exists(), "startup with no deny record must not create settings"
                        store.parent.mkdir(mode=0o700, parents=True)
                        store.mkdir(mode=0o700)
                        scratch.mkdir()
                    elif phase == "deny-publish-fail":
                        assert not record.exists() and not relay.edits, "failed write must not publish"
                        scratch.rmdir()
                    elif phase == "deny-external-readd":
                        emit([CLIENT_PK, OTHER])
                    elif phase == "deny-confirm-removal":
                        assert len(relay.edits) == 1, "offline revoke or same-grant re-allow published"
                        emit([OTHER])
                    elif phase == "deny-go-offline":
                        with relay.lock:
                            for peer in relay.peers:
                                for sid, filters in list(peer.subs.items()):
                                    if any(f.get("kinds") == [30000] for f in filters):
                                        peer.send(["CLOSED", sid, "blocked: fixture terminal refusal"])
                                        del peer.subs[sid]
                    else:
                        raise AssertionError(phase)
                    proc.stdin.write("\n")
                    proc.stdin.flush()
                assert proc.wait(timeout=5) == 0, stage
            finally:
                if proc.poll() is None:
                    proc.kill()
                proc.wait()
                reader.join()
                if proc.returncode:
                    err.seek(0)
                    sys.stderr.write(err.read())
        if stage == "initial":
            assert len(relay.edits) == 1 and json.loads(record.read_text())["denied"][0][0] == CLIENT_PK
        elif stage == "restart":
            assert [row[0] for row in json.loads(record.read_text())["denied"]] == [OTHER]
            assert len(relay.edits) == 1, "offline revoke must not publish"


def main():
    binding, crypto = map(os.path.abspath, sys.argv[1:])
    with Relay() as relay, tempfile.TemporaryDirectory(prefix="md-deny-") as tmp:
        relay.RequestHandlerClass = DenyPeer
        relay.edits = []
        thread = threading.Thread(target=relay.serve_forever)
        thread.start()
        try:
            run(binding, crypto, relay, Path(tmp).resolve())
        finally:
            relay.shutdown()
            thread.join()


if __name__ == "__main__":
    main()
