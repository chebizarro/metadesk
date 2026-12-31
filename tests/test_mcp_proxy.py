#!/usr/bin/env python3
"""metadesk-host mcp-proxy <-> NIP-98 MCP host over loopback (md-ah9.14, md-ah9.3).

Real proxy binary (stdio <-> HTTP, MdSigner NIP-98 signing), real MCP HTTP
server and the production host-allowlist source (saved host role over a
private NIP-5F signer, live kind-30000 REQ on a private relay). Throwaway
keys only; no user HOME/keyring/relay/desktop.

Proves: fail-closed until EOSE; an agent-granted npub succeeds (responses
and SSE notifications); unlisted and video-only npubs get 401; revocation
and re-grant take effect on the running host without a restart. md-5km:
agent without input lists no action tool and gets isError naming input on
call; adding/removing input applies to the next request; a static
--allow-npub principal keeps the full tool surface. md-ht7: initialize
advertises tools.listChanged; widening or narrowing a live principal's tool
set sends exactly one notifications/tools/list_changed on its stream only (an
unrelated live principal's stream gets nothing); a grant change that leaves
the tool set alone sends nothing; revoking agent closes the stream at once.
md-554: when the only relay drops (reconnects held at the handshake), the
live agent's stream is held, not closed: its requests get 401 and a static
principal's broadcast during the outage never reaches it. On reconnect + EOSE
an unchanged grant resumes silently, a grant that lost input sends exactly one
list_changed, and a grant that lost agent closes the stream.
md-ip2k: when the only relay comes back but refuses the allowlist REQ with a
terminal CLOSED (restricted:), authorization is a known deny: the held stream
closes, requests get 401 and the host log names the relay and the reason
(once); when the relay reconnects and serves history again the
list reloads. One refusing relay beside a live one stays live, and beside a
relay that is down the stream is held, not closed.
md-72z1.17: the production file tools over signed HTTP through the real
proxy: a full 256 KiB read and write chunk each way, handles bound to the
calling principal, a principal without files-write refused, and a live-ACL
revoke mid-upload that removes staging and fences the open handles.
"""
import base64
import hashlib
import json
import os
from pathlib import Path
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time
sys.dont_write_bytecode = True
from account_startup_fixture import Relay, Peer, PrivateUnixServer, matches
from test_access_cli import Signer, HOST_PK, CLIENT_PK, HOST_NPUB

PEER_PK = "e493dbf1c10d80f3581e4904930b1404cc6c13900ee0758474fa94abe8c4cd13"  # sk 4
LIST_CHANGED = {"jsonrpc": "2.0", "method": "notifications/tools/list_changed"}
ALLOWLIST_FILTER = {"kinds": [30000], "authors": [HOST_PK],
                    "#d": ["metadesk-allowlist"], "limit": 1}


class GatedPeer(Peer):
    """Holds allowlist history (EVENT+EOSE) until the test releases it.
    While server.refuse is set, answers every REQ with that CLOSED reason."""
    def dispatch(self, msg):
        if msg[0] == "AUTH":
            event = msg[1]
            assert event["kind"] == 22242 and event["pubkey"] == HOST_PK
            assert ["challenge", "private-mcp-auth"] in event["tags"]
            self.authenticated = True
            self.send(["OK", event["id"], True, ""])
            return
        if msg[0] == "REQ" and self.server.auth_required:
            if not getattr(self, "authenticated", False):
                self.send(["CLOSED", msg[1], "auth-required: authenticate first"])
                self.send(["AUTH", "private-mcp-auth"])
                return
            if self.server.refuse_after_auth:
                self.send(["CLOSED", msg[1], "auth-required: accepted identity refused"])
                return
        if msg[0] == "REQ" and self.server.refuse:
            with self.server.lock:
                self.server.refused += 1
            self.send(["CLOSED", msg[1], self.server.refuse])
            return
        if msg[0] == "REQ":
            with self.server.lock:
                self.server.filters.extend(msg[2:])
            self.server.history_seen.set()
            assert self.server.history_release.wait(30), "history gate not released"
        super().dispatch(msg)


class RefusingPeer(Peer):
    """A relay that refuses every REQ with a terminal CLOSED."""
    def dispatch(self, msg):
        if msg[0] == "REQ":
            with self.server.lock:
                self.server.refused += 1
            self.server.refusal.set()
            self.send(["CLOSED", msg[1], "restricted: private relay refuses this host"])
            return
        super().dispatch(msg)


class Proc:
    """Child process with line queues for stdout and stderr."""
    def __init__(self, args, env, name):
        self.name = name
        self.p = subprocess.Popen(args, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True, bufsize=1)
        self.out, self.err, self.log = queue.Queue(), queue.Queue(), []
        for stream, q in ((self.p.stdout, self.out), (self.p.stderr, self.err)):
            threading.Thread(target=self._pump, args=(stream, q), daemon=True).start()

    def _pump(self, stream, q):
        for line in stream:
            if q is self.err:
                self.log.append(line.rstrip())
            q.put(line.rstrip("\n"))

    def send(self, msg):
        self.p.stdin.write(json.dumps(msg) + "\n")
        self.p.stdin.flush()

    def line(self, timeout=20):
        try:
            return self.out.get(timeout=timeout)
        except queue.Empty:
            raise AssertionError(f"{self.name}: no stdout line; stderr={self.log}")

    def expect_err(self, needle, timeout=20):
        deadline = time.monotonic() + timeout
        while True:
            left = deadline - time.monotonic()
            try:
                line = self.err.get(timeout=max(left, 0.01))
            except queue.Empty:
                raise AssertionError(f"{self.name}: no stderr {needle!r}; stderr={self.log}")
            if needle in line:
                return line

    def close(self, timeout=10):
        start = time.monotonic()
        self.p.stdin.close()
        rc = self.p.wait(timeout=timeout)
        return rc, time.monotonic() - start


def sign(crypto, env, tags, created_at, *, feature_writer=False):
    event = {"kind": 30000, "pubkey": HOST_PK, "created_at": created_at,
             "tags": [["d", "metadesk-allowlist"]], "content": ""}
    if feature_writer:
        event["tags"].append(["metadesk-acl", "features-v1"])
    cipher = subprocess.run([crypto, "host"], input=json.dumps(
        {"method": "nip44_encrypt", "params": {"peer_pub": HOST_PK, "plaintext": json.dumps(tags)}}),
        env=env, capture_output=True, text=True, timeout=15, check=True)
    event["content"] = json.loads(cipher.stdout)
    done = subprocess.run([crypto, "host"], input=json.dumps(
        {"method": "sign_event", "params": {"event": event}}),
        env=env, capture_output=True, text=True, timeout=15, check=True)
    return json.loads(done.stdout)


def publish(relay, event):
    """Store and push to live subscriptions, as a relay does for a new EVENT."""
    with relay.lock:
        relay.events = {event["id"]: event}
        for peer in list(relay.peers):
            for sid, filters in peer.subs.items():
                if any(matches(event, f) for f in filters):
                    peer.send(["EVENT", sid, event])


def grants(client_caps, peer_caps=None):
    tags = [["p", CLIENT_PK], ["metadesk-caps", CLIENT_PK, client_caps],
            ["p", HOST_PK], ["metadesk-caps", HOST_PK, "v1:video"]]
    if peer_caps:
        tags += [["p", PEER_PK], ["metadesk-caps", PEER_PK, peer_caps]]
    return tags


INIT = {"jsonrpc": "2.0", "id": 1, "method": "initialize",
        "params": {"protocolVersion": "2025-03-26", "capabilities": {},
                   "clientInfo": {"name": "mcp-proxy-e2e", "version": "1"}}}


def call(proc, rid, tool, args=None):
    proc.send({"jsonrpc": "2.0", "id": rid, "method": "tools/call",
               "params": {"name": tool, "arguments": args or {}}})


def tool_names(proc, rid):
    proc.send({"jsonrpc": "2.0", "id": rid, "method": "tools/list"})
    reply = json.loads(proc.line())
    assert reply.get("id") == rid and "result" in reply, reply
    return sorted(t["name"] for t in reply["result"]["tools"])


def call_result(proc, rid, tool, args=None):
    call(proc, rid, tool, args)
    reply = json.loads(proc.line())
    assert reply.get("id") == rid and "result" in reply, reply  # never a protocol error
    return reply["result"]


def expect_refused(proc, rid, tool):
    result = call_result(proc, rid, tool)
    text = result["content"][0]["text"]
    assert result.get("isError") is True and "requires the 'input' grant" in text, result
    return text


def expect_acted(proc, rid):
    result = call_result(proc, rid, "act")
    assert not result.get("isError") and result["content"][0]["text"] == "acted", result


def expect_list_changed(proc):
    msg = json.loads(proc.line())
    assert msg == LIST_CHANGED, msg


def barrier(agent, rid, quiet=()):
    """Event-ordered "nothing else was sent": the host logs a list change only
    after notifying for it, and the fixture's notify then broadcasts one frame
    behind anything already queued on every stream. So agent's next two lines
    are exactly that frame and the call's response, and each quiet stream's
    next line is that frame: any list_changed would come first."""
    call(agent, rid, "notify", {"text": str(1 + len(quiet))})
    got = [json.loads(agent.line()), json.loads(agent.line())]
    note = [m for m in got if m.get("method") == "notifications/message"]
    resp = [m for m in got if m.get("id") == rid]
    assert len(note) == 1 and len(resp) == 1, got
    for proc in quiet:
        msg = json.loads(proc.line())
        assert msg.get("method") == "notifications/message", (proc.name, msg)


def drop_relay(relay):
    """Disconnect every relay client and hold reconnects at the WebSocket
    handshake until the test sets relay.handshake_gate (relay outage)."""
    relay.handshake_gate.clear()
    with relay.lock:
        peers = list(relay.peers)
        relay.peers.clear()  # publish() during the outage only stores
    for peer in peers:
        peer.request.shutdown(socket.SHUT_RDWR)


def static_notify(static, rid):
    """A static principal's broadcast: completes whether or not the held
    live streams receive it."""
    call(static, rid, "notify")
    reply = json.loads(static.line())
    assert reply.get("id") == rid and reply["result"]["content"][0]["text"] == "notified", reply


def expect_401(proc, rid):
    reply = json.loads(proc.line())
    assert reply.get("id") == rid and "HTTP 401" in reply["error"]["message"], reply
    return reply


def files_over_proxy(host, fixture, crypto, env, root, relay, url_relay, keys, now, procs):
    files = root / "files"
    (files / "export").mkdir(parents=True)
    (files / "drop").mkdir()
    for path in (files, files / "export", files / "drop"):
        path.chmod(0o700)
    drop = files / "drop"
    chunk = 256 * 1024
    blob = os.urandom(chunk + 1000)
    (files / "export" / "big.bin").write_bytes(blob)
    both = [["metadesk-features", CLIENT_PK, "v1:files-read,files-write"]]
    peer_read = [["metadesk-features", PEER_PK, "v1:files-read"]]
    publish(relay, sign(crypto, env, grants("v1:agent", "v1:agent") + both + peer_read, now + 20,
                        feature_writer=True))
    fixturep = Proc([fixture, url_relay, "--files", str(files)], env, "files-fixture")
    procs.append(fixturep)
    url = f"http://[::1]:{int(fixturep.line().split()[1])}/mcp"
    fixturep.expect_err("host allowlist loaded (v1): 3 member(s), 2 with agent")

    def settle(handle):
        """Service barrier: the handle's worker job (if any) has finished."""
        fixturep.p.stdin.write(f"files-wait {handle}\n")
        fixturep.p.stdin.flush()
        fixturep.expect_err(f"fixture: files idle {handle}")

    def proxy(name, key):
        proc = Proc([host, "mcp-proxy", "--key-file", keys[key], "--no-sse", url], env, name)
        procs.append(proc)
        proc.send(INIT)
        assert json.loads(proc.line())["result"]["serverInfo"]["name"] == "mcp-proxy-fixture"
        proc.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        return proc

    rids = iter(range(100, 10000))

    def files_call(proc, tool, args):
        result = call_result(proc, next(rids), "metadesk_files_" + tool, args)
        return result.get("isError") is True, json.loads(result["content"][0]["text"])

    def ok(proc, tool, args, state=None):
        err, meta = files_call(proc, tool, args)
        assert not err and (state is None or meta["state"] == state), (tool, meta)
        return meta

    def refused(proc, tool, args, *codes):
        err, meta = files_call(proc, tool, args)
        assert err and meta["code"] in codes, (tool, meta)

    def chunk_call(proc, tool, args):
        """First call queues the worker job; after the barrier the replay
        on the same live handle returns the result."""
        ok(proc, tool, args, "pending")
        settle(args["handle"])
        return ok(proc, tool, args)

    agent, peer = proxy("files-agent", "client"), proxy("files-peer", "peer")
    names = tool_names(agent, next(rids))
    assert {"metadesk_files_read", "metadesk_files_write", "metadesk_files_commit_write"} <= set(names), names

    # Full 256 KiB read replies cross the proxy and signed HTTP unchanged.
    handle = ok(agent, "open_read", {"root": "export", "path": "big.bin"})["handle"]
    settle(handle)
    first = {"handle": handle, "offset": 0, "max_bytes": chunk}
    ok(agent, "read", first, "pending")
    # Another live principal holding files-read cannot see or cancel it.
    for tool, args in (("read", first), ("read_status", {"handle": handle}),
                       ("cancel_read", {"handle": handle})):
        refused(peer, tool, args, "not_found")
    settle(handle)
    meta = ok(agent, "read", first)
    data = base64.b64decode(meta["data"], validate=True)
    assert data == blob[:chunk] and meta["eof"] is False, (len(data), meta["eof"])
    meta = chunk_call(agent, "read", {"handle": handle, "offset": chunk, "max_bytes": chunk})
    assert base64.b64decode(meta["data"], validate=True) == blob[chunk:] and meta["eof"] is True
    assert meta["sha256"] == hashlib.sha256(blob).hexdigest(), meta
    ok(agent, "finish_read", {"handle": handle})
    print(f"PASS: {chunk}-byte file read replies cross the real proxy; handles bound to the caller")

    # Full 256 KiB write chunks, committed without replacement, byte-equal.
    upload = os.urandom(chunk + 1000)
    handle = ok(agent, "open_write", {"root": "drop", "path": "up.bin", "size": len(upload)})["handle"]
    settle(handle)
    refused(peer, "open_write", {"root": "drop", "path": "peer.bin", "size": 1}, "denied")
    refused(peer, "write_status", {"handle": handle}, "denied")
    for offset in (0, chunk):
        args = {"handle": handle, "offset": offset,
                "data": base64.b64encode(upload[offset:offset + chunk]).decode()}
        meta = chunk_call(agent, "write", args)
        assert meta["next_offset"] == min(offset + chunk, len(upload)), meta
    ok(agent, "commit_write", {"handle": handle})
    settle(handle)
    meta = ok(agent, "write_status", {"handle": handle}, "complete")
    assert meta["sha256"] == hashlib.sha256(upload).hexdigest(), meta
    assert (drop / "up.bin").read_bytes() == upload and os.listdir(drop) == ["up.bin"]
    print("PASS: 256 KiB write chunks over signed HTTP publish byte-equal; files-read-only caller refused")

    # Live-ACL revoke mid-upload: staging goes, nothing is published, and the
    # open handles stay fenced after a re-grant (the slots were revoked,
    # not merely the next call).
    staged = ok(agent, "open_write", {"root": "drop", "path": "revoked.bin", "size": len(upload)})["handle"]
    settle(staged)
    chunk_call(agent, "write", {"handle": staged, "offset": 0,
                                "data": base64.b64encode(upload[:chunk]).decode()})
    reading = ok(agent, "open_read", {"root": "export", "path": "big.bin"})["handle"]
    settle(reading)
    assert set(os.listdir(drop)) != {"up.bin"}, os.listdir(drop)
    publish(relay, sign(crypto, env, grants("v1:agent", "v1:agent") + peer_read, now + 21,
                        feature_writer=True))
    fixturep.expect_err("host allowlist updated (v2): 3 member(s), 2 with agent")
    settle(staged)
    settle(reading)
    rest = {"handle": staged, "offset": chunk, "data": base64.b64encode(upload[chunk:]).decode()}
    refused(agent, "write", rest, "denied")
    assert os.listdir(drop) == ["up.bin"], os.listdir(drop)
    publish(relay, sign(crypto, env, grants("v1:agent", "v1:agent") + both + peer_read, now + 22,
                        feature_writer=True))
    fixturep.expect_err("host allowlist updated (v3): 3 member(s), 2 with agent")
    refused(agent, "write", rest, "denied", "not_found")
    refused(agent, "read_status", {"handle": reading}, "denied", "not_found")
    settle(ok(agent, "open_read", {"root": "export", "path": "big.bin"})["handle"])
    assert os.listdir(drop) == ["up.bin"], os.listdir(drop)
    print("PASS: live-ACL revoke mid-upload removes staging and fences open file handles")

    for proc in (agent, peer, fixturep):
        rc, _ = proc.close()
        assert rc == 0, proc.log



def computer_images_over_proxy(host, fixture, crypto, env, relay, url_relay, keys, now, procs):
    features = [["metadesk-features", pk, "v1:screenshot"] for pk in (CLIENT_PK, PEER_PK)]

    def update(client_caps, offset):
        publish(relay, sign(crypto, env, grants(client_caps, "v1:agent,input") + features,
                            now + offset, feature_writer=True))

    update("v1:agent,input", 30)
    server = Proc([fixture, url_relay, "--allow-npub", HOST_NPUB, "--computer"], env, "computer-fixture")
    procs.append(server)
    url = f"http://[::1]:{int(server.line().split()[1])}/mcp"
    server.expect_err("host allowlist loaded (v1)")

    def proxy(name, *, sse=False):
        args = [] if sse else ["--no-sse"]
        proc = Proc([host, "mcp-proxy", "--key-file", keys[name], *args, url], env, name + "-computer")
        procs.append(proc)
        proc.send(INIT)
        assert json.loads(proc.line())["result"]
        proc.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        if sse:
            proc.expect_err("notification stream open")
        return proc

    def link(agent, rid):
        result = call_result(agent, rid, "metadesk_computer",
                             {"action": "screenshot", "image_delivery": "resource_link"})
        assert not result.get("isError"), result
        assert len(result["content"]) == 2
        linked = result["content"][1]
        assert linked["type"] == "resource_link" and "data" not in linked, linked
        return linked["uri"]

    def read(agent, rid, uri, *, denied=False):
        agent.send({"jsonrpc": "2.0", "id": rid, "method": "resources/read", "params": {"uri": uri}})
        reply = json.loads(agent.line())
        assert reply.get("id") == rid, reply
        if denied:
            assert reply.get("error", {}).get("code") == -32002 and "result" not in reply, reply
            return
        item, = reply["result"]["contents"]
        assert item["uri"] == uri and item["mimeType"] == "image/png"
        png = base64.b64decode(item["blob"], validate=True)
        assert png.startswith(b"\x89PNG\r\n\x1a\n") and png.endswith(b"IEND\xaeB`\x82")
        assert len(png) <= 5 * 1024 * 1024

    owner = proxy("client", sse=True)
    barrier(owner, 31)
    peer = proxy("peer")
    static = proxy("video")
    uri = link(owner, 32)
    read(owner, 33, uri)
    read(peer, 34, uri, denied=True)
    read(static, 35, uri, denied=True)
    update("v1:agent", 31)
    server.expect_err("host allowlist updated (v2)")
    expect_list_changed(owner)
    read(owner, 36, uri, denied=True)
    update("v1:agent,input", 32)
    server.expect_err("host allowlist updated (v3)")
    expect_list_changed(owner)
    read(owner, 37, uri, denied=True)
    uri = link(owner, 38)
    read(owner, 39, uri)
    assert owner.close()[0] == 0
    # The existing SSE EOF removal logs after invalidating the link.
    server.expect_err("live MCP notification principal disconnected")
    owner = proxy("client")
    read(owner, 40, uri, denied=True)
    for proc in (owner, peer, static, server):
        assert proc.close()[0] == 0, proc.log
    print("PASS: signed image link read, other signer/static denial, grant-loss and SSE-disconnect revocation")

def main():
    host, fixture, crypto = map(os.path.abspath, sys.argv[1:4])
    screenshot = "--screenshot" in sys.argv[4:]
    with tempfile.TemporaryDirectory(prefix="md-ah9-14-") as tmp:
        root = Path(tmp).resolve()
        home = root / "home"
        home.mkdir(mode=0o700)
        env = {k: v for k, v in os.environ.items() if not k.startswith(("NOSTR_", "GNOSTR_", "MD_", "XDG_"))
               and k not in ("DBUS_SESSION_BUS_ADDRESS", "DISPLAY", "WAYLAND_DISPLAY")}
        env.update(HOME=str(home), XDG_CONFIG_HOME=str(home / ".config"),
                   NOSTR_SIGNER_SOCK=str(root / "host.sock"),
                   DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(root / "no-bus"))
        servers = []
        host_signer = PrivateUnixServer(env["NOSTR_SIGNER_SOCK"], Signer)
        host_signer.crypto, host_signer.role = crypto, "host"
        client_signer = PrivateUnixServer(str(root / "client.sock"), Signer)
        client_signer.crypto, client_signer.role = crypto, "client"
        relay = Relay()
        relay.RequestHandlerClass = GatedPeer
        relay.filters = []
        relay.history_seen, relay.history_release = threading.Event(), threading.Event()
        relay.handshake_gate = threading.Event()
        relay.handshake_gate.set()
        relay.refuse, relay.refused = None, 0
        relay.auth_required = relay.refuse_after_auth = False
        refuser = Relay()
        refuser.RequestHandlerClass = RefusingPeer
        refuser.refused, refuser.refusal = 0, threading.Event()
        servers = [host_signer, client_signer, relay, refuser]
        threads = [threading.Thread(target=s.serve_forever, daemon=True) for s in servers]
        for t in threads:
            t.start()
        procs = []
        try:
            for args in (["add", "nip5f", HOST_PK, "private host"],
                         ["bind-role", "host", "nip5f", HOST_PK]):
                done = subprocess.run([host, "account", *args], env=env,
                                      capture_output=True, text=True, timeout=20)
                assert done.returncode == 0, (args, done.stdout, done.stderr)
            keys = {}
            for name, sk in (("client", 2), ("video", 1), ("stranger", 3), ("peer", 4)):
                path = root / f"{name}.key"
                path.write_text(f"{sk:064x}\n")
                path.chmod(0o600)
                keys[name] = str(path)
            loose = root / "loose.key"
            loose.write_text(f"{2:064x}\n")
            loose.chmod(0o644)
            now = int(time.time())
            relay.events = {}
            initial = grants("v1:agent") + [["metadesk-features", CLIENT_PK, "v1:screenshot"]]
            first = sign(crypto, env, initial, now, feature_writer=True)
            relay.events = {first["id"]: first}

            url_relay = f"ws://127.0.0.1:{relay.server_address[1]}"
            hostp = Proc([fixture, url_relay], env, "host-fixture")
            procs.append(hostp)
            port = int(hostp.line().split()[1])
            url = f"http://[::1]:{port}/mcp"  # the server's default loopback bind
            assert relay.history_seen.wait(20), "no allowlist REQ"

            # Bad invocations fail before any I/O.
            for args in ([], [url, url], ["--key-file", str(loose), url], ["http://[::1]/x"],
                         ["--key-file", keys["client"], "--dbus-signer", url]):
                done = subprocess.run([host, "mcp-proxy", *args], env=env, input="",
                                      capture_output=True, text=True, timeout=20)
                assert done.returncode != 0 and done.stdout == "", (args, done.stdout, done.stderr)

            # 1. Fail closed while history is pending (REQ held before EOSE).
            agent = Proc([host, "mcp-proxy", "--key-file", keys["client"], url], env, "agent")
            procs.append(agent)
            agent.expect_err("signing as c6047f9441ed")
            agent.send(INIT)
            expect_401(agent, 1)
            relay.history_release.set()
            hostp.expect_err("host allowlist loaded (v1): 2 member(s), 1 with agent")
            print("PASS: NIP-98 fails closed until allowlist EOSE")

            # 2. Agent grant: responses and SSE notifications flow.
            agent.send(INIT)
            reply = json.loads(agent.line())
            assert reply["id"] == 1 and reply["result"]["serverInfo"]["name"] == "mcp-proxy-fixture", reply
            assert reply["result"]["capabilities"]["tools"] == {"listChanged": True}, reply
            agent.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            agent.expect_err("notification stream open")
            call(agent, 2, "echo", {"text": "hi é"})
            reply = json.loads(agent.line())
            assert reply["id"] == 2 and reply["result"]["content"][0]["text"] == "hi é", reply
            call(agent, 3, "notify")
            got = [json.loads(agent.line()), json.loads(agent.line())]
            note = [m for m in got if m.get("method") == "notifications/message"]
            resp = [m for m in got if m.get("id") == 3]
            assert note and note[0]["params"]["data"] == "fixture-notify", got
            assert resp and resp[0]["result"]["content"][0]["text"] == "notified", got
            agent.send({"jsonrpc": "2.0", "id": 4, "method": "ping"})
            reply = json.loads(agent.line())
            assert reply["id"] == 4 and "result" in reply, reply
            agent.p.stdin.write("not json\n")
            agent.p.stdin.flush()
            assert json.loads(agent.line())["error"]["code"] == -32700
            print("PASS: agent-granted npub: initialize, tools, ping, SSE notification")

            # 2b. agent without input: no action tool listed; calling it anyway
            # is a tool error naming the missing grant (md-5km).
            names = ["echo", "notify"]
            if screenshot:
                names += ["metadesk_capability_cancel", "metadesk_screenshot", "metadesk_screenshot_get"]
            assert tool_names(agent, 20) == sorted(names)
            expect_refused(agent, 21, "act")
            print("PASS: agent-only grant hides action tools and refuses calls naming 'input'")

            if screenshot:
                started = call_result(agent, 22, "metadesk_screenshot")
                meta = json.loads(started["content"][0]["text"])
                assert meta["state"] == "pending" and meta["retry_after_ms"] == 100, meta
                hostp.p.stdin.write("wait-idle\n")
                hostp.p.stdin.flush()
                hostp.expect_err("fixture: contextual workers idle")
                reply = call_result(agent, 23, "metadesk_screenshot_get", {"handle": meta["handle"]})
                assert not reply.get("isError") and len(reply["content"]) == 2
                assert json.loads(reply["content"][0]["text"])["state"] == "ready"
                image = reply["content"][1]
                assert image["type"] == "image" and image["mimeType"] == "image/png"
                png = base64.b64decode(image["data"], validate=True)
                assert 5_100_000 < len(png) <= 5 * 1024 * 1024, len(png)
                assert png.startswith(b"\x89PNG\r\n\x1a\n")
                assert png.endswith(b"IEND\xaeB`\x82")
                print(f"PASS: {len(png)}-byte PNG crosses the real proxy and signed HTTP path")

            # 3. Unlisted and video-only npubs get 401 (exit cleanly on EOF).
            for name in ("stranger", "video"):
                other = Proc([host, "mcp-proxy", "--key-file", keys[name], url], env, name)
                procs.append(other)
                other.send(INIT)
                expect_401(other, 1)
                other.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
                other.expect_err("notification not delivered")
                rc, _ = other.close()
                assert rc == 0, other.log
            print("PASS: unlisted and video-only npubs refused with HTTP 401")

            # 4. Live revocation and re-grant on the running host, no restart.
            # Revoking agent closes the open SSE stream on the change itself,
            # with no broadcast needed (md-ht7); the proxy's reconnect then
            # gets 401 until the re-grant.
            publish(relay, sign(crypto, env, grants("v1:video"), now + 1))
            hostp.expect_err("host allowlist updated (v2): 2 member(s), 0 with agent")
            agent.expect_err("notification stream ended (HTTP 200)")
            call(agent, 5, "echo", {"text": "after revoke"})
            expect_401(agent, 5)
            # Old writer re-grants the base scope but preserves the opaque feature record.
            publish(relay, sign(crypto, env, grants("v1:video,agent") + initial[-1:], now + 2))
            hostp.expect_err("host allowlist updated (v3): 2 member(s), 1 with agent")
            call(agent, 6, "echo", {"text": "regranted"})
            reply = json.loads(agent.line())
            assert reply["id"] == 6 and reply["result"]["content"][0]["text"] == "regranted", reply
            if screenshot:
                assert tool_names(agent, 8) == ["echo", "notify"]
            expect_refused(agent, 7, "act")
            agent.expect_err("notification stream open")
            print("PASS: revocation closes the SSE stream at once; re-grant applies live")

            # 4b. An unrelated live principal ("peer") with its own stream.
            # video,agent -> agent leaves the agent's tool set alone: nothing.
            publish(relay, sign(crypto, env, grants("v1:agent", "v1:agent"), now + 3))
            hostp.expect_err("host allowlist updated (v4): 3 member(s), 2 with agent (0 also input)")
            barrier(agent, 30)
            peer = Proc([host, "mcp-proxy", "--key-file", keys["peer"], url], env, "peer")
            procs.append(peer)
            peer.expect_err("signing as e493dbf1c10d")
            peer.send(INIT)
            assert json.loads(peer.line())["result"]["capabilities"]["tools"] == {"listChanged": True}
            peer.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            peer.expect_err("notification stream open")
            barrier(agent, 31, [peer])
            print("PASS: a grant change that keeps the tool set sends no list_changed")

            # 4c. Widening agent -> agent,input: exactly one list_changed, to
            # the agent's stream only; actions apply on the next request.
            publish(relay, sign(crypto, env, grants("v1:agent,input", "v1:agent"), now + 4))
            hostp.expect_err("host allowlist updated (v5): 3 member(s), 2 with agent (1 also input)")
            expect_list_changed(agent)
            barrier(agent, 32, [peer])
            assert tool_names(agent, 8) == ["act", "echo", "notify"]
            expect_acted(agent, 9)
            # Video is not an MCP grant: still the same tool set, nothing sent.
            publish(relay, sign(crypto, env, grants("v1:video,agent,input", "v1:agent"), now + 5))
            hostp.expect_err("host allowlist updated (v6): 3 member(s), 2 with agent (1 also input)")
            barrier(agent, 33, [peer])
            print("PASS: widening sends exactly one list_changed, only to that principal")

            # 4d. Narrowing agent,input -> agent: exactly one list_changed;
            # the next request is refused (md-5km).
            publish(relay, sign(crypto, env, grants("v1:agent", "v1:agent"), now + 6))
            hostp.expect_err("host allowlist updated (v7): 3 member(s), 2 with agent (0 also input)")
            expect_list_changed(agent)
            barrier(agent, 34, [peer])
            expect_refused(agent, 10, "act")
            assert tool_names(agent, 11) == ["echo", "notify"]
            print("PASS: narrowing sends exactly one list_changed, only to that principal")

            # 4e. Revoking the peer closes only the peer's stream.
            publish(relay, sign(crypto, env, grants("v1:agent", "v1:video"), now + 7))
            hostp.expect_err("host allowlist updated (v8): 3 member(s), 1 with agent (0 also input)")
            peer.expect_err("notification stream ended (HTTP 200)")
            barrier(agent, 35)
            rc, _ = peer.close()
            assert rc == 0, peer.log
            print("PASS: revoking agent closes just that principal's stream")

            rc, elapsed = agent.close()
            assert rc == 0 and elapsed < 5, (rc, elapsed, agent.log)
            print(f"PASS: proxy exits on stdin EOF with an open SSE stream ({elapsed:.2f}s)")

            # 5. MdSigner IPC path: NIP-5F socket signer (client role key).
            sock = Proc([host, "mcp-proxy", "--socket-signer", str(root / "client.sock"),
                         "--no-sse", url], env, "socket")
            procs.append(sock)
            sock.expect_err("(NIP-5F")
            sock.send(INIT)
            assert json.loads(sock.line())["result"]["serverInfo"]["name"] == "mcp-proxy-fixture"
            rc, _ = sock.close()
            assert rc == 0, sock.log
            print("PASS: NIP-5F socket signer path")

            rc, _ = hostp.close()
            assert rc == 0, hostp.log

            # 6. Static --allow-npub principal: full tool surface (documented
            # operator credential), although its live grant is video-only.
            statp = Proc([fixture, url_relay, "--allow-npub", HOST_NPUB], env, "static-fixture")
            procs.append(statp)
            sport = int(statp.line().split()[1])
            statp.expect_err("host allowlist loaded")
            static = Proc([host, "mcp-proxy", "--key-file", keys["video"], "--no-sse",
                           f"http://[::1]:{sport}/mcp"], env, "static")
            procs.append(static)
            static.send(INIT)
            assert json.loads(static.line())["result"]["serverInfo"]["name"] == "mcp-proxy-fixture"
            static.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            assert tool_names(static, 2) == ["act", "echo", "notify"]
            if screenshot:
                refused = call_result(static, 70, "metadesk_screenshot")
                assert refused.get("isError")
                assert json.loads(refused["content"][0]["text"])["code"] == "denied"
            expect_acted(static, 3)
            print("PASS: static --allow-npub principal keeps action tools")

            # 7. Relay outage with a single --relay (md-554). The live agent
            # (agent,input) holds an SSE stream; the static principal above
            # broadcasts. Each outage drops the relay and holds reconnects;
            # the host's readiness line is the barrier that it has noticed.
            publish(relay, sign(crypto, env, grants("v1:agent,input"), now + 8))
            statp.expect_err("host allowlist updated (v2): 2 member(s), 1 with agent (1 also input)")
            surl = f"http://[::1]:{sport}/mcp"
            held = Proc([host, "mcp-proxy", "--key-file", keys["client"], surl], env, "held")
            procs.append(held)
            held.send(INIT)
            assert json.loads(held.line())["result"]["capabilities"]["tools"] == {"listChanged": True}
            held.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            held.expect_err("notification stream open")
            barrier(held, 40)

            # 7a. Outage, then the same list back: no close, no list_changed,
            # and the outage broadcast was withheld (the barrier's frame is
            # the stream's next line).
            drop_relay(relay)
            statp.expect_err("host allowlist history")
            static_notify(static, 41)
            call(held, 42, "echo", {"text": "during outage"})
            expect_401(held, 42)
            relay.handshake_gate.set()
            statp.expect_err("host allowlist loaded (v2): 2 member(s), 1 with agent (1 also input)")
            barrier(held, 43)
            assert not any("notification stream ended" in line for line in held.log), held.log
            expect_acted(held, 44)
            print("PASS: relay outage holds the live stream; same grant resumes silently")

            # 7b. Outage during which input is removed: exactly one
            # list_changed on return (and no outage broadcast before it).
            drop_relay(relay)
            statp.expect_err("host allowlist history")
            static_notify(static, 45)
            publish(relay, sign(crypto, env, grants("v1:agent"), now + 9))
            relay.handshake_gate.set()
            statp.expect_err("host allowlist loaded (v3): 2 member(s), 1 with agent (0 also input)")
            expect_list_changed(held)
            barrier(held, 46)
            assert not any("notification stream ended" in line for line in held.log), held.log
            expect_refused(held, 47, "act")
            print("PASS: input removed during an outage: exactly one list_changed on return")

            # 7c. Outage during which agent is revoked: closed on return.
            drop_relay(relay)
            statp.expect_err("host allowlist history")
            publish(relay, sign(crypto, env, grants("v1:video"), now + 10))
            relay.handshake_gate.set()
            statp.expect_err("host allowlist loaded (v4): 2 member(s), 0 with agent")
            held.expect_err("notification stream ended (HTTP 200)")
            # The only server-side close of the run (reconnect 401s follow it).
            assert sum("notification stream ended (HTTP 200)" in line for line in held.log) == 1, held.log
            call(held, 48, "echo", {"text": "revoked"})
            expect_401(held, 48)
            rc, _ = held.close()
            assert rc == 0, held.log
            print("PASS: agent revoked during an outage: the stream closes on return")

            # 7d. md-ip2k: the only relay returns but refuses the allowlist
            # REQ (terminal restricted:). Held -> known deny: the stream
            # closes and new requests get 401, while the static principal is
            # unaffected. The host names the relay and reason.
            publish(relay, sign(crypto, env, grants("v1:agent,input"), now + 11))
            statp.expect_err("host allowlist updated (v5): 2 member(s), 1 with agent (1 also input)")
            held = Proc([host, "mcp-proxy", "--key-file", keys["client"], surl], env, "refused")
            procs.append(held)
            held.send(INIT)
            assert json.loads(held.line())["result"]["capabilities"]["tools"] == {"listChanged": True}
            held.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            held.expect_err("notification stream open")
            barrier(held, 50)
            drop_relay(relay)
            statp.expect_err("host allowlist history pending")
            reason = "restricted: private relay refuses this host"
            relay.refuse = reason
            relay.handshake_gate.set()
            line = statp.expect_err("host allowlist refused by every relay")
            assert f"({url_relay}: {reason})" in line and "SSE streams closed" in line, line
            held.expect_err("notification stream ended (HTTP 200)")
            call(held, 51, "echo", {"text": "refused"})
            expect_401(held, 51)
            expect_acted(static, 52)
            closed_line = f"subscription CLOSED on {url_relay}: {reason} (refused"
            assert sum(closed_line in l for l in statp.log) == 1, statp.log
            # A terminal CLOSED is held until reconnect, never blindly retried.
            relay.refuse = None
            drop_relay(relay)
            statp.expect_err("host allowlist history pending")
            relay.handshake_gate.set()
            statp.expect_err("host allowlist loaded (v5): 2 member(s), 1 with agent (1 also input)")
            call(held, 53, "echo", {"text": "served again"})
            reply = json.loads(held.line())
            assert reply["id"] == 53 and reply["result"]["content"][0]["text"] == "served again", reply
            assert sum(closed_line in l for l in statp.log) == 1, statp.log
            with relay.lock:
                assert relay.refused >= 1, relay.refused
            rc, _ = held.close()
            assert rc == 0, held.log
            print("PASS: terminal CLOSED on the only relay: held stream closes, 401, reason logged once; recovers when served")

            # md-quhj: accepted AUTH recovers an initial auth-required CLOSED
            # without closing a held stream; a subsequent refusal is terminal.
            held = Proc([host, "mcp-proxy", "--key-file", keys["client"], surl], env, "auth-refused")
            procs.append(held)
            held.send(INIT)
            assert "result" in json.loads(held.line())
            held.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            held.expect_err("notification stream open")
            barrier(held, 54)
            drop_relay(relay)
            statp.expect_err("host allowlist history pending")
            relay.auth_required = True
            relay.handshake_gate.set()
            statp.expect_err("AUTH accepted by")
            statp.expect_err("host allowlist loaded (v5)")
            barrier(held, 55)
            assert not any("notification stream ended" in l for l in held.log), held.log
            drop_relay(relay)
            statp.expect_err("host allowlist history pending")
            relay.refuse_after_auth = True
            relay.handshake_gate.set()
            statp.expect_err("AUTH accepted by")
            line = statp.expect_err("host allowlist refused by every relay")
            assert "auth-required: accepted identity refused" in line and "SSE streams closed" in line, line
            held.expect_err("notification stream ended (HTTP 200)")
            call(held, 56, "echo", {"text": "AUTH is not authorization"})
            expect_401(held, 56)
            rc, _ = held.close()
            assert rc == 0, held.log
            print("PASS: AUTH reconnect keeps held SSE; post-AUTH auth-required CLOSED closes it with known deny")
            relay.auth_required = relay.refuse_after_auth = False

            rc, _ = static.close()
            assert rc == 0, static.log
            rc, _ = statp.close()
            assert rc == 0, statp.log

            # Minimal bridge: exactly the allowlist filter, no DM/gift-wrap
            # REQ. Recovery follows reconnect/AUTH, never blind retry timers.
            with relay.lock:
                assert relay.filters and all(
                    {k: v for k, v in f.items() if k != "since"} == ALLOWLIST_FILTER
                    for f in relay.filters), relay.filters
                # Filter shape and EOSE, not timer-dependent REQ totals, are
                # the contract. Every served subscription reached catch-up.
                assert relay.reqs == relay.eoses, (relay.reqs, relay.eoses)
            print("Private relay: 1 REQ/EOSE per host connection (allowlist only), live EVENT pushes; throwaway keys")

            # 8. md-ip2k: one relay that refuses beside one that serves: live.
            url_refuser = f"ws://127.0.0.1:{refuser.server_address[1]}"
            mixp = Proc([fixture, url_relay, url_refuser], env, "mixed-fixture")
            procs.append(mixp)
            mport = int(mixp.line().split()[1])
            mixp.expect_err("host allowlist loaded (v1): 2 member(s), 1 with agent (1 also input)")
            assert refuser.refusal.wait(20), "refusing relay never got the REQ"
            mixed = Proc([host, "mcp-proxy", "--key-file", keys["client"],
                          f"http://[::1]:{mport}/mcp"], env, "mixed")
            procs.append(mixed)
            mixed.send(INIT)
            assert json.loads(mixed.line())["result"]["capabilities"]["tools"] == {"listChanged": True}
            mixed.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            mixed.expect_err("notification stream open")
            barrier(mixed, 60)
            expect_acted(mixed, 61)
            # The serving relay drops: refused + down is unknown, so held.
            drop_relay(relay)
            mixp.expect_err("host allowlist history pending")
            call(mixed, 62, "echo", {"text": "during outage"})
            expect_401(mixed, 62)
            relay.handshake_gate.set()
            mixp.expect_err("host allowlist loaded (v1)")
            barrier(mixed, 63)
            assert not any("notification stream ended" in l for l in mixed.log), mixed.log
            assert not any("refused by every relay" in l for l in mixp.log), mixp.log
            assert sum(f"subscription CLOSED on {url_refuser}: restricted: " in l
                       for l in mixp.log) == 1, mixp.log
            rc, _ = mixed.close()
            assert rc == 0, mixed.log
            rc, _ = mixp.close()
            assert rc == 0, mixp.log
            print("PASS: one refusing relay beside a live one stays live; beside a dropped one the stream is held")

            files_over_proxy(host, fixture, crypto, env, root, relay, url_relay, keys, now, procs)
            if screenshot:
                computer_images_over_proxy(host, fixture, crypto, env, relay, url_relay, keys, now, procs)
        finally:
            relay.history_release.set()
            for proc in procs:
                if proc.p.poll() is None:
                    proc.p.kill()
                    proc.p.wait()
            for s in servers:
                s.shutdown()
                s.server_close()
            with relay.lock:
                for peer in list(relay.peers):
                    peer.request.close()
            for t in threads:
                t.join()


if __name__ == "__main__":
    main()
