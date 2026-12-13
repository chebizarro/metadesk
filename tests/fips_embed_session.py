#!/usr/bin/env python3
"""Real host/client over two embedded FIPS nodes (md-yqcl.2, md-yqcl.7).

Private NIP-17 relay and socket signers as in direct_ip_session.py; the stream
runs between two in-process nodes peered over loopback UDP. No fipsd, TUN,
privileges, public relay, keyring, capture or input.
Run: fips_embed_session.py HOST CLIENT CRYPTO TEST_FIPS_EMBED
(TEST_FIPS_EMBED's client mode is the uninvited third node.)
"""
import json
import os
from pathlib import Path
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
sys.dont_write_bytecode = True
from account_startup_fixture import Relay, PrivateUnixServer
from direct_ip_session import Process
from test_access_cli import Signer, HOST_PK, CLIENT_PK, HOST_NPUB
from test_client_startup import env_for


def free_udp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def node_of(process, role):
    """The node npub a process announced, exactly once."""
    marker = f"{role}: embedded FIPS node "
    found = [line.split(marker, 1)[1].strip() for line in process.lines if marker in line]
    assert len(found) == 1 and found[0].startswith("npub1") and len(found[0]) == 63, found
    return found[0]


def private_key_file(state, role):
    directory = state / "metadesk" / f"fips-{role}"
    key = directory / "node.key"
    assert stat.S_IMODE(directory.stat().st_mode) == 0o700, oct(directory.stat().st_mode)
    assert stat.S_IMODE(key.stat().st_mode) == 0o600 and key.stat().st_size == 32
    return key.read_bytes()


def run(host, client, crypto, intruder):
    with tempfile.TemporaryDirectory(prefix="md-yqcl-embed-") as tmp:
        root = Path(tmp).resolve()
        config = "Library/Application Support" if sys.platform == "darwin" else ".config"
        (root / config).mkdir(mode=0o700, parents=True)
        (root / ".config").mkdir(mode=0o700, exist_ok=True)
        state = root / "state"
        env = env_for(str(root))
        env["XDG_STATE_HOME"] = str(state)  # node keys stay inside the temporary HOME
        relay = Relay()
        url = f"ws://127.0.0.1:{relay.server_address[1]}"
        items = [["p", CLIENT_PK], ["metadesk-caps", CLIENT_PK, "v1:video"]]
        encrypted = subprocess.run([crypto, "host"], input=json.dumps(
            {"method": "nip44_encrypt", "params": {"peer_pub": HOST_PK, "plaintext": json.dumps(items)}}),
            env=env, capture_output=True, text=True, timeout=15, check=True)
        event = {"kind": 30000, "pubkey": HOST_PK, "created_at": int(time.time()),
                 "tags": [["d", "metadesk-allowlist"]], "content": json.loads(encrypted.stdout)}
        signed = subprocess.run([crypto, "host"], input=json.dumps(
            {"method": "sign_event", "params": {"event": event}}),
            env=env, capture_output=True, text=True, check=True, timeout=15)
        event = json.loads(signed.stdout)
        relay.events[event["id"]] = event
        signers = [PrivateUnixServer(str(root / (role + ".sock")), Signer)
                   for role in ("host", "client")]
        for server, role in zip(signers, ("host", "client")):
            server.crypto, server.role = crypto, role
        # What each account actually sealed: requests as the host decrypts
        # them, acceptances as the client does.
        seen = {"session_request": [], "session_accept": []}
        seen_lock = threading.Lock()
        def observe(rpc, value):
            if rpc.get("method") != "nip44_decrypt":
                return
            try:
                obj = json.loads(value) if isinstance(value, str) else value
                if isinstance(obj, dict) and isinstance(obj.get("content"), str):
                    obj = json.loads(obj["content"])
                if isinstance(obj, dict) and obj.get("type") in seen:
                    with seen_lock:
                        if obj not in seen[obj["type"]]:
                            seen[obj["type"]].append(obj)
            except (ValueError, TypeError):
                pass
        for server in signers:
            server.observe_result = observe
        servers = [relay, *signers]
        threads = [threading.Thread(target=s.serve_forever) for s in servers]
        children = []
        for thread in threads:
            thread.start()
        try:
            host_udp = free_udp_port()
            host_yaml = root / "host-fips.yaml"
            host_yaml.write_text(f"transports:\n  udp: {{bind_addr: '127.0.0.1:{host_udp}'}}\n")
            base = ["--no-capture", "--no-input", "--relay", url]
            host_args = [host, *base, "--socket-signer", str(root / "host.sock"),
                         "--fips-mode", "embedded", "--fips-config", str(host_yaml)]

            for bad, why in ((["--fips-mode", "embedded"], "no config"),
                             (["--fips-mode", "embedded", "--fips-config", str(host_yaml),
                               "--bind", "127.0.0.1"], "with --bind"),
                             (["--fips-mode", "sideways"], "unknown mode"),
                             (["--fips-config", str(host_yaml)], "config without embedded")):
                refused = subprocess.run([host, *base, "--socket-signer", str(root / "host.sock"), *bad],
                                         env=env, capture_output=True, text=True, timeout=20)
                assert refused.returncode == 1 and "--fips-mode is daemon or embedded" in refused.stderr, (why, refused)
            assert not (state / "metadesk").exists(), "a refused start created node state"
            print("PASS: host refuses inconsistent --fips-mode/--fips-config before creating any node state")

            hp = Process(host_args, env)
            children.append(hp)
            hp.wait("nostr bridge ready, waiting for session requests")
            host_node = node_of(hp, "host")
            assert host_node != HOST_NPUB
            assert not any("FIPS daemon" in line for line in hp.lines), hp.lines
            # Either profile says where the key lives. This environment has
            # no session keyring, so a native-profile build must have fallen
            # back to the owner-only file rather than refuse to start.
            assert sum("host node key: owner-only file" in line for line in hp.lines) == 1, hp.lines
            host_key = private_key_file(state, "host")
            print("PASS: host starts an embedded node with its own owner-only key and asks no daemon")

            client_yaml = root / "client-fips.yaml"
            client_yaml.write_text(
                "transports:\n  udp: {bind_addr: '127.0.0.1:0'}\n"
                f"peers:\n  - npub: '{host_node}'\n"
                f"    addresses: [{{transport: udp, addr: '127.0.0.1:{host_udp}'}}]\n")
            client_args = [client, "--npub", HOST_NPUB, "--no-display", "--relay", url,
                           "--timeout", "5000", "--socket-signer", str(root / "client.sock"),
                           "--fips-mode", "embedded", "--fips-config", str(client_yaml)]
            refused = subprocess.run([*client_args, "--host", "127.0.0.1"], env=env,
                                     capture_output=True, text=True, timeout=20)
            assert refused.returncode == 1 and "--fips-mode is daemon or embedded" in refused.stderr, refused

            cp = Process(client_args, env)
            children.append(cp)
            cp.wait("client: receiving stream")
            hp.wait("host: streaming to client #1")
            assert cp.p.poll() is None and hp.p.poll() is None
            client_node = node_of(cp, "client")
            assert client_node not in (host_node, HOST_NPUB)
            assert not any("FIPS daemon" in line for line in cp.lines), cp.lines
            assert any("TLS" in line for line in cp.lines), cp.lines
            assert sum("client node key: owner-only file" in line for line in cp.lines) == 1, cp.lines
            client_key = private_key_file(state, "client")
            assert client_key != host_key
            with seen_lock:
                requests, accepts = list(seen["session_request"]), list(seen["session_accept"])
            assert len(requests) == 1 and len(accepts) == 1, (requests, accepts)
            assert requests[0]["fips_node"] == client_node
            assert accepts[0]["fips_node"] == host_node
            assert len(accepts[0]["tls_cert_sha256"]) == 64
            assert any(f"connecting via embedded FIPS node to {host_node[:12]}" in line for line in cp.lines)
            print("PASS: accounts name their nodes under seal; session binds node to node over pinned TLS")

            # Same install, next run: the node keeps its identity, and a new
            # negotiation is needed for a new stream.
            cp.stop()
            hp.wait("ready for next authorized session request")
            # A third node that knows the host node, its port and even the
            # certificate pin queues a connection ahead of the next session.
            # The host takes it first and must refuse it as a node no request
            # named, then still serve the client that was named.
            intruder_proc = Process([intruder, "client", host_node, str(host_udp),
                                     accepts[0]["tls_cert_sha256"]], env)
            children.append(intruder_proc)
            intruder_proc.wait("client: connected")
            cp2 = Process(client_args, env)
            children.append(cp2)
            cp2.wait("client: receiving stream")
            hp.wait("host: streaming to client #", count=2)
            assert node_of(cp2, "client") == client_node
            assert private_key_file(state, "client") == client_key
            assert private_key_file(state, "host") == host_key
            with seen_lock:
                accepts = list(seen["session_accept"])
            assert len(accepts) == 2 and accepts[0]["stream_token"] != accepts[1]["stream_token"]
            assert cp2.p.poll() is None and hp.p.poll() is None
            print("PASS: node identity persists across runs; a restarted client renegotiates a fresh token")
            hp.wait("is not the node the session request named")
            assert intruder_proc.p.wait(timeout=30) != 0
            connected = [line.split("accepted connection from ", 1)[1].strip()
                         for line in hp.lines if "accepted connection from " in line]
            assert len(connected) == 3 and connected[0] == connected[2] == client_node, connected
            assert connected[1] not in (client_node, host_node), connected
            assert sum("host: streaming to client" in line for line in hp.lines) == 2
            print("PASS: a node the request did not name is refused before the token is read, pin or not")
            assert relay.reqs == relay.eoses
            print(f"Private relay: {relay.reqs} REQ/EOSE, {relay.oks} OK; loopback UDP between nodes; no public relays")
        finally:
            for child in reversed(children):
                child.stop()
            for server in servers:
                server.shutdown()
                server.server_close()
            for thread in threads:
                thread.join(timeout=5)
                assert not thread.is_alive()
            for name, child in zip(("host", "client", "intruder", "client-2"), children):
                print(f"--- {name} ---\n{''.join(child.lines)}")


if __name__ == "__main__":
    run(*map(os.path.abspath, sys.argv[1:5]))
