#!/usr/bin/env python3
"""Real host/client, private NIP-17 relay/signers and native loopback TCP.

Invoked by the registered NIP-5F session test or directly with HOST CLIENT CRYPTO.
No public relay, keyring, FIPS daemon, capture or input is used; the host may initialize native a11y.
"""
import json
import os
from pathlib import Path
import select
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
sys.dont_write_bytecode = True
from account_startup_fixture import Peer, Relay, PrivateUnixServer, matches
from test_access_cli import Signer, HOST_PK, CLIENT_PK, HOST_NPUB, CLIENT_NPUB
from test_client_startup import env_for


class Process:
    def __init__(self, args, env, stdin=None):
        self.lines = []
        self.changed = threading.Condition()
        self.p = subprocess.Popen(args, env=env, stdin=stdin, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True)
        def read():
            for line in self.p.stdout:
                with self.changed:
                    self.lines.append(line)
                    self.changed.notify_all()
            with self.changed:
                self.changed.notify_all()
        self.reader = threading.Thread(target=read)
        self.reader.start()

    def wait(self, text, count=1):
        with self.changed:
            assert self.changed.wait_for(
                lambda: sum(text in s for s in self.lines) >= count or self.p.poll() is not None,
                timeout=25), (text, self.lines)
            assert sum(text in s for s in self.lines) >= count, (text, self.lines)

    def stop(self):
        if self.p.poll() is None:
            self.p.terminate()
            try:
                self.p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                # The pre-existing host session-request wait has a 60s failure
                # bound. Do not leave it or any fixture process behind.
                self.p.kill()
                self.p.wait(timeout=5)
        self.reader.join(timeout=5)
        assert not self.reader.is_alive()


def reject_replay(port, transcript):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as attacker:
        attacker.sendall(transcript)
        try:
            # EOF/reset is refusal; a watchdog timeout is a failure, not proof.
            while attacker.recv(65536):
                pass
        except ConnectionResetError:
            pass


class Proxy(socketserver.BaseRequestHandler):
    """Transparent byte capture; never terminates TLS or learns its keys."""
    def handle(self):
        try:
            with socket.create_connection(("127.0.0.1", self.server.target), timeout=10) as upstream:
                self.request.settimeout(10)
                with self.server.lock:
                    captured = [bytearray(), bytearray()]
                    index = len(self.server.proofs)
                    self.server.proofs.append(captured)
                    self.server.connections.append((self.request.dup(),))
                while True:
                    readable = select.select([self.request, upstream], [], [])[0]
                    if index in self.server.blackholed:
                        # Silent partition: stop forwarding but hold both
                        # sockets open, so no FIN/RST ever reaches a peer.
                        self.server.release.wait()
                        return
                    for source in readable:
                        data = source.recv(65536)
                        if not data:
                            return
                        with self.server.lock:
                            captured[0 if source is self.request else 1].extend(data)
                            self.server.lock.notify_all()
                        (upstream if source is self.request else self.request).sendall(data)
        except (EOFError, OSError):
            pass


class ProxyServer(socketserver.ThreadingTCPServer):
    daemon_threads = True


class StartupRelayPeer(Peer):
    def send(self, value, opcode=1):
        if opcode == 1 and value[0] == "EOSE":
            if not self.server.release_eose.wait(timeout=25):
                raise OSError("fixture never released EOSE")
        super().send(value, opcode)


class SessionAckPeer(Peer):
    def send(self, value, opcode=1):
        if opcode == 1 and value[0] == "OK":
            relay = self.server
            event = relay.events.get(value[1], {})
            if event.get("kind") == 1059 and ["p", HOST_PK] in event.get("tags", []):
                if relay.hold_request_ok:
                    relay.held_request_ok = (self, value)
                    relay.hold_request_ok = False
                    return  # deliver the EVENT normally; keep reading this socket
                if relay.release_on_next_host_dm and relay.held_request_ok:
                    # This second DM is the abandoned request's cancellation.
                    # Release the first OK only after the client reached that barrier.
                    peer, ack = relay.held_request_ok
                    relay.held_request_ok = None
                    super(SessionAckPeer, peer).send(ack)
                    relay.late_request_ok = True
        super().send(value, opcode)


class StartupControl(socketserver.StreamRequestHandler):
    def handle(self):
        json.loads(self.rfile.readline(4096))
        peers = ([{"npub": CLIENT_NPUB, "connectivity": "connected", "link_id": 1}]
                 if self.server.route_ready.is_set() else [])
        data = {"state": "running", "npub": HOST_NPUB, "peers": peers, "sessions": []}
        self.wfile.write(json.dumps({"status": "ok", "data": data}).encode() + b"\n")


def sign_policy(crypto, env, caps, timestamp):
    items = [["p", CLIENT_PK], ["metadesk-caps", CLIENT_PK, f"v1:{caps}"]] if caps else []
    encrypted = subprocess.run([crypto, "host"], input=json.dumps(
        {"method": "nip44_encrypt", "params": {"peer_pub": HOST_PK, "plaintext": json.dumps(items)}}),
        env=env, capture_output=True, text=True, timeout=15, check=True)
    event = {"kind": 30000, "pubkey": HOST_PK, "created_at": timestamp,
             "tags": [["d", "metadesk-allowlist"]], "content": json.loads(encrypted.stdout)}
    signed = subprocess.run([crypto, "host"], input=json.dumps(
        {"method": "sign_event", "params": {"event": event}}),
        env=env, capture_output=True, text=True, check=True, timeout=15)
    return json.loads(signed.stdout)


def deliver_policy(relay, event):
    # Inject a pre-signed, committed winner through the existing live REQ.
    with relay.lock:
        relay.events[event["id"]] = event
        delivered = 0
        for peer in relay.peers:
            for sid, filters in peer.subs.items():
                if any(matches(event, f) for f in filters):
                    peer.send(["EVENT", sid, event])
                    delivered += 1
        assert delivered, "no live ACL subscription"


def check_live_grants(mode, relay, crypto, env, timestamp, host, client, acceptances, proxy):
    live = mode == "both-new"
    assert len(acceptances) == 1
    first = acceptances[0]
    assert first["granted"] == ["video", "agent"], first["granted"]
    assert (first.get("live_grants") is True) if live else ("live_grants" not in first)
    deliver_policy(relay, sign_policy(crypto, env, "video", timestamp + 1))
    if live:
        client.wait("client: live grants reduced to 0x1")
        assert len(acceptances) == 1
        with proxy.lock:
            assert len(proxy.connections) == 1
    else:
        client.wait("client: connection lost")
        client.wait("client: reconnected")
        host.wait("host: streaming to client #2")
        assert len(acceptances) == 2 and acceptances[1]["granted"] == ["video"]
        assert "live_grants" not in acceptances[1]
    deliver_policy(relay, sign_policy(crypto, env, None, timestamp + 2))
    if live:
        client.wait("client: session ended: revoked by host")
        assert client.p.wait(timeout=10) == 0
        assert sum("sending session request DM" in line for line in client.lines) == 1
    else:
        client.wait("client: connection lost", count=2)
        client.wait("sending session request DM", count=3)
        assert not any("live grants reduced" in line or "revoked by host" in line for line in client.lines)
    assert host.p.poll() is None
    print(f"PASS: {mode}: signed ACL reduction and removal, native loopback bind and recovery behavior")


def seed_allowlist(relay, crypto, env, caps="video"):
    timestamp = int(time.time())
    event = sign_policy(crypto, env, caps, timestamp)
    relay.events[event["id"]] = event
    return timestamp


def run(host, client, crypto, route_recovery=False, live_grants=None):
    with tempfile.TemporaryDirectory(prefix="md-w12-direct-") as tmp:
        root = Path(tmp).resolve()
        config = "Library/Application Support" if sys.platform == "darwin" else ".config"
        (root / config).mkdir(mode=0o700, parents=True)
        env = env_for(str(root))
        (root / ".config").mkdir(mode=0o700, exist_ok=True)
        # env_for isolates accounts and rejects inherited Nostr configuration.
        relay = Relay()
        if route_recovery:
            relay.release_eose = threading.Event()
            relay.RequestHandlerClass = StartupRelayPeer
        elif not live_grants:
            relay.RequestHandlerClass = SessionAckPeer
            relay.hold_request_ok = relay.release_on_next_host_dm = relay.late_request_ok = False
            relay.held_request_ok = None
        url = f"ws://127.0.0.1:{relay.server_address[1]}"
        timestamp = seed_allowlist(relay, crypto, env, "video,agent" if live_grants else "video")
        signers = [PrivateUnixServer(str(root / (role + ".sock")), Signer)
                   for role in ("host", "client")]
        for server, role in zip(signers, ("host", "client")):
            server.crypto, server.role = crypto, role
        acceptances = []
        acceptance_lock = threading.Lock()
        def observe(rpc, value):
            if rpc.get("method") != "nip44_decrypt":
                return
            try:
                obj = json.loads(value) if isinstance(value, str) else value
                if isinstance(obj, dict) and isinstance(obj.get("content"), str):
                    obj = json.loads(obj["content"])
                if isinstance(obj, dict) and obj.get("type") == "session_accept":
                    with acceptance_lock:
                        if obj not in acceptances:
                            acceptances.append(obj)
            except (ValueError, TypeError):
                pass
        signers[1].observe_result = observe
        with socket.socket() as port_socket:
            port_socket.bind(("127.0.0.1", 0))
            port = port_socket.getsockname()[1]
        proxy = ProxyServer(("127.0.0.1", 0), Proxy)
        proxy.target, proxy.lock = port, threading.Condition()
        proxy.proofs, proxy.connections = [], []
        proxy.blackholed, proxy.release = set(), threading.Event()
        servers = [relay, *signers, proxy]
        route_args = []
        if route_recovery:
            control = PrivateUnixServer(str(root / "fips.sock"), StartupControl)
            control.route_ready = threading.Event()
            servers.append(control)
            route_args = ["--npub", CLIENT_NPUB, "--fips-control", str(root / "fips.sock"),
                          "--fips-ready-timeout", "300"]
        threads = [threading.Thread(target=s.serve_forever) for s in servers]
        children = []
        for thread in threads:
            thread.start()
        try:
            refused = subprocess.run([host, "--no-capture", "--no-input", "--bind", "127.0.0.1",
                                      "--port", str(port), "--relay", url], env=env,
                                     capture_output=True, text=True, timeout=15)
            assert refused.returncode == 1 and "negotiated stream authorization required" in refused.stderr, refused
            print("PASS: real identity-free host refuses unnegotiated direct TCP")
            hp = Process([host, "--bind", "127.0.0.1", "--port", str(port),
                          "--no-capture", "--no-input", "--relay", url,
                          "--socket-signer", str(root / "host.sock"), *route_args], env)
            children.append(hp)
            if route_recovery:
                hp.wait("confirmed; waiting for live delivery")
                assert hp.p.poll() is None
                relay.release_eose.set()
            else:
                hp.wait("nostr bridge ready, waiting for session requests")
            try:
                socket.create_connection(("127.0.0.1", port), timeout=5).close()
                raise AssertionError("host listened before an authorized negotiation")
            except ConnectionRefusedError:
                pass
            print("PASS: signer-equipped host has no direct listener before negotiation")
            args = [client, "--host", "127.0.0.1", "--npub", HOST_NPUB,
                    "--port", str(proxy.server_address[1]), "--no-display", "--relay", url]
            if route_recovery:
                attempt = [*args, "--timeout", "5000", "--socket-signer", str(root / "client.sock")]
                first = Process(attempt, env)
                children.append(first)
                hp.wait("host: waiting for FIPS peer readiness")
                assert first.p.wait(timeout=20) != 0, first.lines
                hp.wait("host: FIPS route failed; waiting for a fresh session request")
                assert hp.p.poll() is None and not proxy.connections and not acceptances
                assert not any("nostr bridge ready, waiting for session requests" in line
                               for line in hp.lines), hp.lines
                control.route_ready.set()
                second = Process(attempt, env)
                children.append(second)
                second.wait("client: receiving stream")
                hp.wait("host: streaming to client #1")
                assert hp.p.poll() is None and len(acceptances) == 1
                print("PASS: first FIPS route failed, fresh request bound on the same host process")
                return

            def assert_unauthorized_no_tcp():
                # Unattended strangers receive no correlated answer. The
                # client's answer watchdog must expire without a TCP attempt.
                with proxy.lock:
                    before = len(proxy.connections)
                with relay.lock:
                    relay.hold_request_ok = relay.release_on_next_host_dm = True
                    wraps_before = {e['id'] for e in relay.events.values() if e.get('kind') == 1059}
                denied = subprocess.run([*args, "--timeout", "1500", "--socket-signer",
                                         str(root / "host.sock")], env=env,
                                        capture_output=True, text=True, timeout=20)
                assert denied.returncode == 1, denied
                assert "timed out waiting for session accept" in denied.stderr, denied
                assert "sending session request DM (request_id=" in denied.stdout, denied
                with relay.lock:
                    assert relay.late_request_ok and relay.held_request_ok is None, (
                        'client must reach its deadline and cancel without the request OK')
                    new_wraps = {e['id'] for e in relay.events.values() if e.get('kind') == 1059} - wraps_before
                assert len(new_wraps) == 2, "expected only the client's request and exact cancel, no host reply"
                assert f"client: connecting to 127.0.0.1:{proxy.server_address[1]}" not in denied.stdout, denied
                assert "client: receiving stream" not in denied.stdout, denied
                with proxy.lock:
                    assert len(proxy.connections) == before, "unauthorized client reached TCP"
                assert hp.p.poll() is None
            def assert_signer_in_answer_budget():
                entered, release = threading.Event(), threading.Event()

                def hold(rpc, value):
                    if rpc.get('method') == 'nip44_encrypt' and not entered.is_set():
                        entered.set()
                        assert release.wait(20), 'signer barrier never released'
                    observe(rpc, value)

                signers[1].observe_result = hold
                with relay.lock:
                    before = set(relay.events)
                pending = Process([*args, '--timeout', '1500', '--socket-signer', str(root / 'client.sock')], env)
                children.append(pending)
                try:
                    assert entered.wait(15), pending.lines
                    # The answer attempt must expire while the signer is still blocked.
                    pending.wait('timed out waiting for session accept')
                finally:
                    release.set()
                    signers[1].observe_result = observe
                assert pending.p.wait(timeout=15) == 1, pending.lines
                with relay.lock:
                    assert not any(e['kind'] == 1059 for k, e in relay.events.items() if k not in before)
                print('PASS: the answer deadline includes signing; releasing a late signer cannot publish')

            # Host identity itself is not in its allowlist: signed != authorized.
            if not live_grants:
                assert_signer_in_answer_budget()
                assert_unauthorized_no_tcp()
                print("PASS: delayed request OK cannot extend the answer attempt (released only on cancel)")
                with relay.lock:
                    relay.release_on_next_host_dm = False
                    relay.hold_request_ok = True
            cp = Process([*args, "--timeout", "5000", "--socket-signer", str(root / "client.sock")], env)
            children.append(cp)
            cp.wait("client: receiving stream")
            hp.wait("host: streaming to client #1")
            assert cp.p.poll() is None and hp.p.poll() is None
            assert not any("FIPS daemon" in line for line in cp.lines), cp.lines
            if not live_grants:
                with relay.lock:
                    assert relay.held_request_ok is not None, 'request OK was not withheld through bind'
                print("PASS: valid acceptance and binding complete without the request OK")
            print("PASS: allowlisted binary client negotiates over private Nostr, binds IPv4 TCP and receives ACK")
            if live_grants:
                check_live_grants(live_grants, relay, crypto, env, timestamp, hp, cp, acceptances, proxy)
                return
            # After a valid bind the same bytes cannot authorize a second peer.
            with proxy.lock:
                proof = bytes(proxy.proofs[0][0])
                wire = b"".join(bytes(v) for v in proxy.proofs[0])
            with acceptance_lock:
                assert len(acceptances) == 1
                first = acceptances[0]
            assert len(first["tls_cert_sha256"]) == 64
            assert first["stream_token"].encode() not in wire
            assert b"session_bind" not in wire and b"stream_token" not in wire
            assert proof[:2] == b"\x16\x03", "expected TLS handshake, not plaintext framing"
            print("PASS: captured native TCP bytes contain TLS, never the negotiated token or binding JSON")
            reject_replay(port, proof)
            print("PASS: second native TCP peer cannot replay a consumed TLS transcript")
            # Force a real transport loss. The SAME client and host renegotiate;
            # success is a new correlated Nostr exchange, never a replayed token.
            with proxy.lock:
                for sock in proxy.connections[0]:
                    sock.shutdown(socket.SHUT_RDWR)
            hp.wait("ready for next authorized session request")
            cp.wait("client: reconnected")
            # md-ky28: neither side ends a session silently. Both name the cause.
            hp.wait("host: client #1 disconnected")
            assert any("host: client #1 disconnected" in line and "peer closed the connection" in line
                       for line in hp.lines), hp.lines
            assert any("session_log: disconnect" in line and "peer closed the connection" in line
                       for line in hp.lines), hp.lines
            assert any("client: session closed: peer closed the connection" in line
                       for line in cp.lines), cp.lines
            print("PASS: forced transport loss: host and viewer both log the peer close")
            hp.wait("host: streaming to client #2")  # active-stream extras do not increment this counter
            with proxy.lock:
                assert len(proxy.proofs) == 2
            with acceptance_lock:
                assert len(acceptances) == 2
                first, second = acceptances
            assert first["session_id"] != second["session_id"]
            assert first["stream_token"] != second["stream_token"]
            requests = [line for line in cp.lines if "sending session request DM" in line]
            assert len(requests) == 2 and requests[0] != requests[1], requests
            print("PASS: same-process reconnect negotiates fresh request ID, session ID and one-use token")
            # Exact old proof must also fail against the newly negotiated session.
            reject_replay(port, proof)
            assert cp.p.poll() is None and hp.p.poll() is None
            # Silent partition: the path stops carrying bytes but neither
            # socket closes. Both peers must declare the session dead from
            # missed keepalives and renegotiate, not hang on a stale stream.
            with proxy.lock:
                proxy.blackholed.add(1)
            hp.wait("host: client silent for 6000 ms")
            cp.wait("client: host silent for 6000 ms")
            hp.wait("disconnected after", count=2)
            assert any("host: client #2 disconnected" in line and "peer silent" in line
                       for line in hp.lines), hp.lines
            cp.wait("client: session closed: peer silent")
            hp.wait("ready for next authorized session request", count=2)
            cp.wait("client: reconnected", count=2)
            hp.wait("host: streaming to client #3")
            with proxy.lock:
                assert len(proxy.proofs) == 3
            assert cp.p.poll() is None and hp.p.poll() is None
            print("PASS: silent partition is detected by keepalive on both sides; client renegotiates")
            proxy.release.set()
            cp.stop()
            hp.wait("ready for next authorized session request", count=3)
            # A correlated unauthorized request cannot consume the next grant.
            assert_unauthorized_no_tcp()
            # Also exercise positional syntax straight to the native host
            # listener, with no fault proxy anywhere in this connection.
            cp2 = Process([client, "127.0.0.1", "--npub", HOST_NPUB,
                           "--port", str(port), "--no-display", "--relay", url,
                           "--socket-signer", str(root / "client.sock")], env)
            children.append(cp2)
            cp2.wait("client: receiving stream")
            hp.wait("host: streaming to client #4")
            assert cp2.p.poll() is None and hp.p.poll() is None
            print("PASS: idle host survives unauthorized requests; positional direct TCP binds native host listener without proxy")
            assert relay.oks >= 4 and relay.reqs == relay.eoses
            print(f"Private relay: {relay.reqs} REQ/EOSE, {relay.oks} OK; native 127.0.0.1; no public relays")
        finally:
            if route_recovery:
                relay.release_eose.set()
            proxy.release.set()
            for child in reversed(children):
                child.stop()
            with proxy.lock:
                for pair in proxy.connections:
                    for sock in pair:
                        try:
                            sock.shutdown(socket.SHUT_RDWR)
                        except OSError:
                            pass
                        finally:
                            sock.close()
            for server in servers:
                server.shutdown()
                server.server_close()
            for thread in threads:
                thread.join(timeout=5)
                assert not thread.is_alive()
            # Production output contains no bearer tokens; never print proofs.
            for name, child in zip(("host", "client", "positional-client"), children):
                print(f"--- {name} ---\n{''.join(child.lines)}")
            print("Cleanup: all child processes reaped, private servers closed and temporary HOME removed")


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", type=os.path.abspath)
    parser.add_argument("client", type=os.path.abspath)
    parser.add_argument("crypto", type=os.path.abspath)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--route-recovery", action="store_true")
    mode.add_argument("--live-grants", choices=("both-new", "new-host", "new-client"),
                      help="mixed modes take the corresponding pre-P2.2 peer binary")
    run(**vars(parser.parse_args()))
