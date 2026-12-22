#!/usr/bin/env python3
"""Real host/client over two embedded FIPS nodes (md-yqcl.2, md-yqcl.7).

Private NIP-17 relay and socket signers as in direct_ip_session.py; the stream
runs between two in-process nodes peered over loopback UDP. No fipsd, TUN,
privileges, public relay, capture or input. On macOS the temporary HOME has its
own empty login Keychain, never the user's, for builds with
-Dstorage_profile=native (the DMG's), which keep their node keys there.
Run: fips_embed_session.py HOST CLIENT CRYPTO TEST_FIPS_EMBED [rendezvous]
(TEST_FIPS_EMBED's client mode is the uninvited third node.)

With `rendezvous` (md-yqcl.3) neither node has a configuration file or knows
the other's address: each gets only --fips-stun, pointing at a loopback STUN
responder here, and they meet through the private relay once the sealed
request and acceptance have named them to each other.
"""
import json
import os
from pathlib import Path
import re
import signal
import socket
import socketserver
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
sys.dont_write_bytecode = True
from account_startup_fixture import Relay, Peer, PrivateUnixServer, matches
from direct_ip_session import Process
from test_access_cli import Signer, HOST_PK, CLIENT_PK, HOST_NPUB, CLIENT_NPUB
from test_client_startup import env_for


def free_udp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def node_of(process, role):
    """The node npub a process announced, exactly once."""
    marker = f"{role}: embedded FIPS node "
    found = [line.split(marker, 1)[1].split()[0] for line in process.lines if marker in line]
    assert len(found) == 1 and found[0].startswith("npub1") and len(found[0]) == 63, found
    return found[0]


def expired(event):
    return any(len(tag) > 1 and tag[0] == "expiration" and int(tag[1]) <= time.time()
               for tag in event.get("tags", []))


def address(event):
    d = next((tag[1] for tag in event.get("tags", []) if len(tag) > 1 and tag[0] == "d"), "")
    return event.get("kind"), event.get("pubkey"), d


class RendezvousPeer(Peer):
    """The fixture relay plus what the node's rendezvous asks of a relay:
    NIP-40 expiry, and NIP-01 ephemeral kinds delivered but never stored."""

    def send(self, value, opcode=1):
        # Hold the application's gift wrap for the client account, not the
        # ephemeral traversal wrap for its separate FIPS node.
        if opcode == 1 and value[0] == "EVENT":
            with self.server.lock:
                if self.server.hold_client_accept and matches(value[2], {"kinds": [1059], "#p": [CLIENT_PK]}):
                    self.server.held_accepts.append((self, value))
                    return
        super().send(value, opcode)

    def dispatch(self, msg):
        with self.server.lock:
            for event_id in [i for i, e in self.server.events.items() if expired(e)]:
                del self.server.events[event_id]
            if msg[0] == "EVENT" and expired(msg[1]):
                self.send(["OK", msg[1]["id"], False, "invalid: expired"])
                return
            if msg[0] != "EVENT" or not 20000 <= msg[1].get("kind", 0) < 30000:
                if msg[0] == "EVENT" and 30000 <= msg[1].get("kind", 0) < 40000:
                    # Addressable: the relay keeps only the newest per author and d tag.
                    new, key = msg[1], address(msg[1])
                    older = [i for i, e in self.server.events.items() if address(e) == key]
                    # NIP-01: on equal timestamps the lowest id is kept.
                    if any((self.server.events[i]["created_at"], new["id"]) > (new["created_at"], i)
                           for i in older):
                        self.send(["OK", new["id"], False, "duplicate: have a newer event"])
                        return
                    for event_id in older:
                        if event_id != new["id"]:
                            del self.server.events[event_id]
                super().dispatch(msg)
                return
            event = msg[1]
            self.send(["OK", event["id"], True, ""])
            self.server.oks += 1
            self.server.ephemeral += 1
            for peer in list(self.server.peers):
                for sid, filters in peer.subs.items():
                    if any(matches(event, f) for f in filters):
                        try:
                            peer.send(["EVENT", sid, event])
                        except OSError:
                            pass


class RendezvousRelay(Relay):
    supported_nips = [1, 11, 40]

    def __init__(self):
        super().__init__()
        self.RequestHandlerClass = RendezvousPeer
        self.ephemeral = 0
        self.hold_client_accept = False
        self.held_accepts = []

    def release_client_accept(self):
        with self.lock:
            self.hold_client_accept = False
            for peer, value in self.held_accepts:
                if peer in self.peers and value[1] in peer.subs:
                    peer.send(value)
            self.held_accepts.clear()


class FakeDaemon(socketserver.StreamRequestHandler):
    """A fipsd control socket that answers any one-line request with ok: a
    running daemon that has no peers."""

    def handle(self):
        line = self.rfile.readline(4096)
        if line:
            if hasattr(self.server, 'observe_command'):
                self.server.observe_command(json.loads(line)['command'])
            # server.peers: the npubs this daemon reports a usable link to.
            peers = [{"npub": npub, "connectivity": "connected", "link_id": 1}
                     for npub in getattr(self.server, "peers", ())]
            answer = {"status": "ok", "data": {"state": "running", "peers": peers}}
            self.wfile.write(json.dumps(answer).encode() + b"\n")


def free_tcp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def nsec(secret):
    """NIP-19 nsec of a 32-byte secret key (throwaway test keys only)."""
    charset = "qpzry9x8gf2tvdw0s3jn54khce6mua7l"

    def polymod(values):
        chk = 1
        for value in values:
            top = chk >> 25
            chk = (chk & 0x1ffffff) << 5 ^ value
            for i, gen in enumerate((0x3b6a57b2, 0x26508e6d, 0x1ea119fa, 0x3d4233dd, 0x2a1462b3)):
                if (top >> i) & 1:
                    chk ^= gen
        return chk
    acc = bits = 0
    data = []
    for byte in secret:
        acc, bits = acc << 8 | byte, bits + 8
        while bits >= 5:
            bits -= 5
            data.append(acc >> bits & 31)
    if bits:
        data.append(acc << (5 - bits) & 31)
    hrp = [ord(c) >> 5 for c in "nsec"] + [0] + [ord(c) & 31 for c in "nsec"]
    check = polymod(hrp + data + [0] * 6) ^ 1
    return "nsec1" + "".join(charset[v] for v in data + [check >> 5 * (5 - i) & 31 for i in range(6)])


def start_fipsd(fipsd, root, name, key, udp, peers, env, children):
    """A real fipsd with its own TUN device: needs CAP_NET_ADMIN, so only in
    the mixed-daemon mode, inside a private network namespace."""
    directory = root / name
    directory.mkdir(mode=0o700)
    key_file = directory / "fips.key"
    key_file.touch(mode=0o600)
    key_file.write_text(nsec(key.to_bytes(32, "big")) + "\n")
    control = directory / "control.sock"
    (directory / "fips.yaml").write_text(
        "node:\n  identity: {persistent: true}\n"
        f"  control: {{enabled: true, socket_path: '{control}'}}\n"
        "tun: {enabled: true, name: fips0}\ndns: {enabled: false}\n"
        f"transports:\n  udp: {{bind_addr: '127.0.0.1:{udp}'}}\n"
        f"peers: {peers}\n")
    process = Process([fipsd, "-c", str(directory / "fips.yaml")], env)
    children.append(process)
    process.wait("main: fipsd running")
    return process, str(control)


def mixed_daemon(host, client, fipsd, root, env, url, sealed, children):
    """The two mixed pairings against a real fipsd and its TUN device."""
    base = ["--no-capture", "--no-input", "--relay", url, "--socket-signer", str(root / "host.sock")]
    client_base = [client, "--npub", HOST_NPUB, "--no-display", "--relay", url,
                   "--socket-signer", str(root / "client.sock")]

    # Embedded client, host behind fipsd: the daemon runs with the host
    # account's key and delivers to the host's listener through fips0.
    port, udp = free_tcp_port(), free_udp_port()
    daemon, control = start_fipsd(fipsd, root, "host-daemon", 1, udp, "[]", env, children)
    assert any(f"({HOST_NPUB})" in line for line in daemon.lines), daemon.lines
    hp = Process([host, *base, "--port", str(port), "--fips-control", control], env)
    children.append(hp)
    hp.wait("nostr bridge ready, waiting for session requests")
    client_yaml = root / "client-fips.yaml"
    client_yaml.write_text(
        "transports:\n  udp: {bind_addr: '127.0.0.1:0'}\n"
        f"peers:\n  - npub: '{HOST_NPUB}'\n"
        f"    addresses: [{{transport: udp, addr: '127.0.0.1:{udp}'}}]\n")
    cp = Process([*client_base, "--timeout", "5000", "--port", str(port),
                  "--fips-mode", "embedded", "--fips-config", str(client_yaml)], env)
    children.append(cp)
    cp.wait("client: receiving stream")
    hp.wait("host: streaming to client #1")
    requests, accepts = sealed()
    assert requests[-1]["fips_node"] == node_of(cp, "client") and not accepts[-1].get("fips_node")
    assert any(f"connecting via embedded FIPS node to {HOST_NPUB[:12]}... (the host's FIPS daemon)" in line
               for line in cp.lines), cp.lines
    # The host's peer is the client node's mesh address, arriving through the
    # TUN device: nothing here used a loopback or underlay TCP connection.
    assert any("accepted connection from fd" in line for line in hp.lines), hp.lines
    cp.stop()
    hp.stop()
    daemon.stop()
    print("PASS: embedded client to a host behind a real fipsd and TUN device")

    # Client behind fipsd, embedded host: the daemon runs with the client
    # account's key and lists the host's node, whose key it learns first.
    host_udp = free_udp_port()
    host_yaml = root / "host-fips.yaml"
    host_yaml.write_text(f"transports:\n  udp: {{bind_addr: '127.0.0.1:{host_udp}'}}\n")
    eh = Process([host, *base, "--fips-mode", "embedded", "--fips-config", str(host_yaml)], env)
    children.append(eh)
    eh.wait("nostr bridge ready, waiting for session requests")
    host_node = node_of(eh, "host")
    peers = f"[{{npub: '{host_node}', addresses: [{{transport: udp, addr: '127.0.0.1:{host_udp}'}}]}}]"
    daemon, control = start_fipsd(fipsd, root, "client-daemon", 2, free_udp_port(), peers, env, children)
    assert any(f"({CLIENT_NPUB})" in line for line in daemon.lines), daemon.lines
    dc = Process([*client_base, "--timeout", "3000", "--fips-control", control], env)
    children.append(dc)
    dc.wait(f"client: connecting via FIPS to {host_node[:12]}... (the host's embedded node)")
    dc.wait("client: receiving stream")
    eh.wait("host: streaming to client #1")
    requests, accepts = sealed()
    assert not requests[-1].get("fips_node") and accepts[-1]["fips_node"] == host_node
    assert any(f"accepted connection from {CLIENT_NPUB}" in line for line in eh.lines), eh.lines
    dc.stop()
    eh.stop()
    daemon.stop()
    print("PASS: client behind a real fipsd and TUN device to an embedded host")


def mixed(host, client, standin, root, state, env, url, seen, seen_lock, servers, threads, children,
          real_daemon=False):
    """One side embedded, the other behind a FIPS daemon (md-yqcl.4)."""
    def sealed():
        with seen_lock:
            return list(seen["session_request"]), list(seen["session_accept"])
    if real_daemon:
        mixed_daemon(host, client, standin, root, env, url, sealed, children)
        return

    control = str(root / "fipsd-control.sock")
    daemon = PrivateUnixServer(control, FakeDaemon)
    commands = []
    daemon.observe_command = lambda method: commands.append((method, len(sealed()[1])))
    servers.append(daemon)
    threads.append(threading.Thread(target=daemon.serve_forever))
    threads[-1].start()
    base = ["--no-capture", "--no-input", "--relay", url, "--socket-signer", str(root / "host.sock")]
    client_base = [client, "--npub", HOST_NPUB, "--no-display", "--relay", url,
                   "--socket-signer", str(root / "client.sock")]

    # Embedded client, daemon-mode host. The host listens on TCP as it would
    # on its daemon's TUN address; the stand-in is that daemon's mesh node.
    port, udp = free_tcp_port(), free_udp_port()
    hp = Process([host, *base, "--bind", "127.0.0.1", "--port", str(port)], env)
    children.append(hp)
    hp.wait("nostr bridge ready, waiting for session requests")
    assert not any("embedded FIPS node" in line for line in hp.lines), hp.lines
    node = Process([standin, "%064x" % 1, str(udp), str(port), str(port)], env)
    children.append(node)
    node.wait("standin: ready")
    assert any(f"standin: ready {HOST_NPUB}" in line for line in node.lines), node.lines
    client_yaml = root / "client-fips.yaml"
    client_yaml.write_text(
        "transports:\n  udp: {bind_addr: '127.0.0.1:0'}\n"
        f"peers:\n  - npub: '{HOST_NPUB}'\n"
        f"    addresses: [{{transport: udp, addr: '127.0.0.1:{udp}'}}]\n")
    cp = Process([*client_base, "--timeout", "5000", "--port", str(port),
                  "--fips-mode", "embedded", "--fips-config", str(client_yaml)], env)
    children.append(cp)
    # Distinguish a host that never published its acceptance from a client
    # that couldn't receive it, or a route that failed after signaling.
    hp.wait("host: waiting for client...")
    cp.wait("client: connecting via embedded FIPS node")
    node.wait("standin: carrying a connection")
    cp.wait("client: receiving stream")
    hp.wait("host: streaming to client #1")
    client_node = node_of(cp, "client")
    requests, accepts = sealed()
    assert len(requests) == 1 and len(accepts) == 1, (requests, accepts)
    assert requests[0]["fips_node"] == client_node and client_node != CLIENT_NPUB
    assert not accepts[0].get("fips_node"), accepts[0]
    assert any(f"connecting via embedded FIPS node to {HOST_NPUB[:12]}... (the host's FIPS daemon)" in line
               for line in cp.lines), cp.lines
    assert any("TLS" in line for line in cp.lines), cp.lines
    assert cp.p.poll() is None and hp.p.poll() is None
    cp.stop()
    node.wait("standin: connection ended")
    hp.wait("ready for next authorized session request")
    print("PASS: an embedded client reaches a daemon-mode host at the host account's own node, over pinned TLS")

    # Daemon-mode client whose daemon has no node for that host, and a host
    # that names none: the setup guidance, once the host has answered.
    lost = Process([*client_base, "--timeout", "1500", "--port", str(port), "--fips-control", control], env)
    children.append(lost)
    lost.wait("FIPS peer not configured or not discovered by local daemon")
    assert lost.p.wait(timeout=20) != 0
    assert commands[0] == ('show_status', 1), commands
    assert commands[1:] and all(cmd == ('show_peers', 2) for cmd in commands[1:]), commands
    requests, accepts = sealed()
    assert len(requests) == 2 and not requests[1].get("fips_node"), requests
    lost.stop()
    hp.stop()
    node.stop()
    print("PASS: a daemon-mode client with no route to a daemon-mode host is told to set the peer up")

    # Daemon-mode client, embedded host: the client's daemon is asked for the
    # node the host named, and the host answers the client account's own key.
    # (The dial itself needs a real daemon and its TUN device.)
    host_udp = free_udp_port()
    host_yaml = root / "host-fips.yaml"
    host_yaml.write_text(f"transports:\n  udp: {{bind_addr: '127.0.0.1:{host_udp}'}}\n")
    eh = Process([host, *base, "--fips-mode", "embedded", "--fips-config", str(host_yaml)], env)
    children.append(eh)
    eh.wait("nostr bridge ready, waiting for session requests")
    host_node = node_of(eh, "host")
    dc = Process([*client_base, "--timeout", "1500", "--fips-control", control], env)
    children.append(dc)
    dc.wait(f"client: connecting via FIPS to {host_node[:12]}... (the host's embedded node)")
    requests, accepts = sealed()
    assert not requests[-1].get("fips_node"), requests[-1]
    assert accepts[-1]["fips_node"] == host_node, accepts[-1]
    assert not any("FIPS peer not configured" in line for line in dc.lines), dc.lines
    dc.stop()
    eh.stop()
    print("PASS: a daemon-mode client asks its daemon for the node an embedded host named")

    # The node the host names comes first even when the daemon does have a
    # node with the host account's key: the host listens on the named one.
    # (A new host process: the first still holds its unused token's slot.)
    eh = Process([host, *base, "--fips-mode", "embedded", "--fips-config", str(host_yaml)], env)
    children.append(eh)
    eh.wait("nostr bridge ready, waiting for session requests")
    assert node_of(eh, "host") == host_node
    daemon.peers = [HOST_NPUB]
    both = Process([*client_base, "--timeout", "1500", "--fips-control", control], env)
    children.append(both)
    both.wait(f"client: connecting via FIPS to {host_node[:12]}... (the host's embedded node)")
    assert not any(f"connecting via FIPS to {HOST_NPUB[:12]}" in line for line in both.lines), both.lines
    both.stop()
    eh.stop()
    daemon.peers = []
    print("PASS: the node an embedded host names is dialled even when the daemon knows the account's key")


class Stun(socketserver.ThreadingUDPServer):
    """Answers RFC 8489 binding requests with the sender's own address."""
    daemon_threads = True

    def __init__(self):
        super().__init__(("127.0.0.1", 0), StunRequest)
        self.clients = set()


class StunRequest(socketserver.BaseRequestHandler):
    COOKIE = 0x2112A442

    def handle(self):
        data, sock = self.request
        if len(data) < 20:
            return
        kind, _, cookie = struct.unpack("!HHI", data[:8])
        if kind != 0x0001 or cookie != self.COOKIE:
            return
        ip, port = self.client_address
        self.server.clients.add(port)
        address = struct.unpack("!I", socket.inet_aton(ip))[0] ^ self.COOKIE
        mapped = struct.pack("!HHBBHI", 0x0020, 8, 0, 1, port ^ (self.COOKIE >> 16), address)
        sock.sendto(struct.pack("!HHI", 0x0101, len(mapped), self.COOKIE) + data[8:20] + mapped,
                    self.client_address)


def rendezvous(host, client, helper, root, state, env, relay, url, seen, seen_lock, servers, threads, children):
    if os.environ.get("FIPS_EMBED_TEST_DEBUG"):  # the nodes' own narration, for a failing run
        env = dict(env, MD_LOG_LEVEL="debug")
    # What the node library this build links can do: rendezvous health and a
    # prompt same-key re-link came with ABI 5 (nostrc-edu77, nostrc-89qiv).
    abi = int(subprocess.run([helper, "abi"], env=env, capture_output=True, text=True, timeout=20,
                             check=True).stdout)
    stun = Stun()
    servers.append(stun)
    threads.append(threading.Thread(target=stun.serve_forever))
    threads[-1].start()
    stun_url = f"stun:127.0.0.1:{stun.server_address[1]}"
    yaml = root / "unused.yaml"
    yaml.write_text("transports:\n  udp: {bind_addr: '127.0.0.1:0'}\n")
    base = ["--no-capture", "--no-input", "--relay", url, "--socket-signer", str(root / "host.sock")]
    for bad, why in ((["--fips-mode", "embedded", "--fips-stun", stun_url, "--fips-config", str(yaml)], "both"),
                     (["--fips-stun", stun_url], "stun without embedded")):
        refused = subprocess.run([host, *base, *bad], env=env, capture_output=True, text=True, timeout=20)
        assert refused.returncode == 1 and "--fips-mode is daemon, embedded or auto" in refused.stderr, (why, refused)
    for bad, text in (("stun:127.0.0.1:1' #", "not a stun:HOST:PORT server"),
                      ("turn:127.0.0.1:1", "not a stun:HOST:PORT server")):
        refused = subprocess.run([host, *base, "--fips-mode", "embedded", "--fips-stun", bad],
                                 env=env, capture_output=True, text=True, timeout=20)
        assert refused.returncode == 1 and text in refused.stderr, (bad, refused)
    assert not (state / "metadesk").exists(), "a refused start created node state"
    print("PASS: --fips-stun is refused with --fips-config, without embedded mode, and when it is not a STUN URL")

    # --fips-mode auto (md-yqcl.15), against a control socket path of our own
    # so that a fipsd running on this machine cannot decide the test.
    control = str(root / "fipsd-control.sock")
    daemon = PrivateUnixServer(control, FakeDaemon)
    servers.append(daemon)
    threads.append(threading.Thread(target=daemon.serve_forever))
    threads[-1].start()
    chosen = Process([host, *base, "--fips-mode", "auto", "--fips-control", control, "--fips-stun", stun_url], env)
    children.append(chosen)
    chosen.wait(f"host: FIPS mode auto: daemon (a FIPS daemon answers on {control})")
    chosen.wait("nostr bridge ready, waiting for session requests")
    assert not any("embedded FIPS node" in line for line in chosen.lines), chosen.lines
    chosen.stop()
    unconfigured = Process([host, *base, "--fips-mode", "auto", "--fips-control", str(root / "absent.sock")], env)
    children.append(unconfigured)
    unconfigured.wait("host: FIPS mode auto: daemon (no --fips-stun or --fips-config for an embedded node)")
    unconfigured.stop()
    assert not (state / "metadesk").exists(), "a daemon-mode start created node state"
    print("PASS: --fips-mode auto uses an answering daemon, and the daemon path when no embedded node is configured")

    stun_args = ["--fips-mode", "auto", "--fips-control", str(root / "absent.sock"), "--fips-stun", stun_url]
    client_args = [client, "--npub", HOST_NPUB, "--no-display", "--relay", url, "--timeout", "20000",
                   "--socket-signer", str(root / "client.sock"), *stun_args]
    if abi >= 5:
        # A relay that cannot carry the rendezvous (no NIP-40 in its NIP-11
        # document): the host stays degraded and the client exits, both with
        # an actionable diagnostic instead of a connect timeout.
        plain = Relay()
        servers.append(plain)
        threads.append(threading.Thread(target=plain.serve_forever))
        threads[-1].start()
        plain_url = f"ws://127.0.0.1:{plain.server_address[1]}"
        swap = lambda args: [plain_url if a == url else a for a in args]
        # (Node state of their own: these two starts are not the installs the
        # sessions below belong to.)
        apart = dict(env, XDG_STATE_HOME=str(root / "state-plain-relay"))
        degraded = Process(swap([host, *base, *stun_args]), apart)
        children.append(degraded)
        degraded.wait("embedded FIPS rendezvous degraded; correct relay configuration and restart")
        degraded.wait("none of the 1 configured relay can carry the node rendezvous")
        assert any("NIP-40" in line for line in degraded.lines), degraded.lines
        assert degraded.p.poll() is None
        assert not any("host: listening on" in line for line in degraded.lines), degraded.lines
        degraded.stop()
        lost = subprocess.run(swap(client_args), env=apart, capture_output=True, text=True, timeout=30)
        out = lost.stdout + lost.stderr
        assert lost.returncode != 0 and "cannot meet the host's node" in out, out
        assert "none of the 1 configured relay can carry the node rendezvous" in out and "NIP-40" in out, out
        # Rendezvous eligibility can resolve while signaling is in flight. A
        # failed local node must never produce a usable stream or direct fallback.
        assert "client: receiving stream" not in out, out
        assert not re.search(r"^client: connecting to \S+:[0-9]+\.\.\.$", out, re.MULTILINE), out
        assert not (state / "metadesk").exists()
        # A configuration file may list peers too, so there a relay that
        # cannot carry the rendezvous is a warning, not the end.
        both_yaml = root / "relay-and-peers.yaml"
        both_yaml.write_text(
            "node:\n  rendezvous:\n    nostr:\n      enabled: true\n      policy: configured_only\n"
            f"      advert_relays: ['{plain_url}']\n      dm_relays: ['{plain_url}']\n"
            f"      stun_servers: ['{stun_url}']\n"
            "transports:\n  udp: {bind_addr: '127.0.0.1:0', advertise_on_nostr: true}\n")
        custom = Process([host, *base, "--fips-mode", "embedded", "--fips-config", str(both_yaml)], apart)
        children.append(custom)
        custom.wait("nostr bridge ready, waiting for session requests")
        assert any("WARNING: embedded FIPS node has no relay rendezvous (only the peers --fips-config lists)" in line
                   for line in custom.lines), custom.lines
        custom.stop()
        print("PASS: an unsuitable rendezvous relay gives host and client an actionable diagnostic, without fallback")
    else:
        print(f"SKIP: rendezvous health needs libfipsnode ABI 5 (this build: {abi})")

    hp = Process([host, *base, *stun_args], env)
    children.append(hp)
    hp.wait("nostr bridge ready, waiting for session requests")
    host_node = node_of(hp, "host")
    if abi >= 5:
        assert any("host: FIPS node rendezvous: on 1 of 1 relay, address advert accepted" in line for line in hp.lines), hp.lines
    assert any("host: FIPS mode auto: embedded node (no FIPS daemon answers on " in line for line in hp.lines), hp.lines
    assert any("meets each session's client node over the relays" in line for line in hp.lines)
    with relay.lock:
        relay.hold_client_accept = True
    cp = Process(client_args, dict(env, MD_LOG_LEVEL="debug"))
    children.append(cp)
    # Release the acceptance only after the client FIPS runtime saw the
    # host's offer. Old libraries refuse it; that still opens the barrier so
    # the regression checks recovery rather than a withheld acceptance.
    with cp.changed:
        assert cp.changed.wait_for(
            lambda: any("offer held pending runtime admission" in line or
                        "offers from non-traversal peers refused" in line for line in cp.lines) or
                    cp.p.poll() is not None, timeout=25), cp.lines
        assert not any("admitted node" in line for line in cp.lines), cp.lines
    relay.release_client_accept()
    cp.wait("replaying deferred traversal offer after runtime admission")
    cp.wait("client: receiving stream")
    hp.wait("host: streaming to client #1")
    assert any("client: FIPS mode auto: embedded node (no FIPS daemon answers on " in line for line in cp.lines), cp.lines
    client_node = node_of(cp, "client")
    assert len({host_node, client_node, HOST_NPUB}) == 3
    with seen_lock:
        requests, accepts = list(seen["session_request"]), list(seen["session_accept"])
    assert len(requests) == 1 and requests[0]["fips_node"] == client_node, requests
    assert len(accepts) == 1 and accepts[0]["fips_node"] == host_node, accepts
    connected = [line.split("accepted connection from ", 1)[1].strip()
                 for line in hp.lines if "accepted connection from " in line]
    assert connected == [client_node], connected
    assert len(stun.clients) >= 2, stun.clients
    print("PASS: the early host offer is taken only after the sealed acceptance names its node; "
          "two embedded nodes with no preconfigured peers stream over pinned TLS")

    # The session ends: the host stops answering that node, and the next
    # negotiation names another.
    cp.stop()
    hp.wait("ready for next authorized session request")
    assert [line for line in hp.lines if "fips-embed: admitted node" in line or "fips-embed: released node" in line] == [
        f"INFO: fips-embed: admitted node {client_node[:12]}...\n",
        f"INFO: fips-embed: released node {client_node[:12]}...\n"], hp.lines
    assert any(f"fips-embed: admitted node {host_node[:12]}..." in line for line in cp.lines), cp.lines
    sessions, nodes, clients = 1, [client_node], [cp]
    if abi >= 5:
        # The same install again, at once: the same node key re-links without
        # waiting for anything to expire (md-yqcl.13).
        started = time.monotonic()
        again = Process(client_args, env)
        children.append(again)
        clients.append(again)
        again.wait("client: receiving stream")
        relinked = time.monotonic() - started
        # Before the fix this took the old link's expiry, over half a minute.
        assert relinked < 20, relinked
        sessions += 1
        hp.wait("host: streaming to client #", count=sessions)
        assert node_of(again, "client") == client_node
        nodes.append(client_node)
        again.stop()
        hp.wait("ready for next authorized session request", count=sessions)
        print(f"PASS: the same client node, restarted at once, meets the host again over the relay "
              f"({relinked:.1f} s from start to stream)")
    else:
        print(f"SKIP: a prompt same-key re-link needs libfipsnode ABI 5 (this build: {abi})")
    # A second install of the same account: a new node key.
    forget_node_key(cp, "client", state, env)
    cp2 = Process(client_args, env)
    children.append(cp2)
    clients.append(cp2)
    cp2.wait("client: receiving stream")
    sessions += 1
    hp.wait("host: streaming to client #", count=sessions)
    second_node = node_of(cp2, "client")
    assert second_node not in (client_node, host_node, HOST_NPUB)
    nodes.append(second_node)
    connected = [line.split("accepted connection from ", 1)[1].strip()
                 for line in hp.lines if "accepted connection from " in line]
    assert connected == nodes, (connected, nodes)
    for process in (hp, *clients):
        assert not any("still answers" in line or "cannot admit" in line for line in process.lines), process.lines
        assert not any("checking FIPS daemon" in line for line in process.lines), process.lines
    assert cp2.p.poll() is None and hp.p.poll() is None
    print("PASS: after the first session's node is released, the next request's node is admitted in its place")
    print(f"Private relay: {relay.reqs} REQ, {relay.eoses} EOSE, {relay.oks} OK; loopback STUN served "
          f"{len(stun.clients)} sockets; no public relay or STUN server")


def security(env, *args):
    return subprocess.run(["/usr/bin/security", *args], env=env, capture_output=True, text=True, timeout=20)


def keychain_path(env):
    return str(Path(env["HOME"]) / "Library/Keychains/login.keychain-db")


def private_keychain(root, env):
    """A login Keychain of its own for the temporary HOME, which macOS then
    finds by HOME as the default. Stops before host or client starts unless
    that is the only user Keychain this environment can see."""
    path = Path(keychain_path(env))
    assert path.is_relative_to(root), path
    path.parent.mkdir(mode=0o700, parents=True)
    (root / "Library/Preferences").mkdir(mode=0o700, parents=True)
    before = security(env, "default-keychain")
    assert before.returncode != 0 and "default keychain could not be found" in before.stderr, before
    made = security(env, "create-keychain", "-p", "test", str(path))
    assert made.returncode == 0, made
    found = security(env, "default-keychain")
    assert found.stdout.strip() == f'"{path}"', found
    listed = security(env, "list-keychains")
    assert listed.returncode == 0, listed
    assert {line.strip().strip('"') for line in listed.stdout.splitlines()} <= {
        str(path), "/Library/Keychains/System.keychain"}, listed


def node_key(process, role, state, env):
    """Where this start's node key lives, as announced and as found there:
    comparable between runs. Never reads a Keychain item's secret."""
    marker = f"{role} node key: "
    said = [line.split(marker, 1)[1].strip() for line in process.lines if marker in line]
    assert len(said) == 1, process.lines
    directory = state / "metadesk" / f"fips-{role}"
    key = directory / "node.key"
    if said[0] == "OS secure store":
        assert sys.platform == "darwin", said
        assert not key.exists(), "a key in the secure store left a file behind"
        item = security(env, "find-generic-password", "-s", "org.metadesk.Secret", "-a", f"fips-node-{role}",
                        keychain_path(env))
        assert item.returncode == 0, item
        return item.stdout
    # A native-profile build with no session keyring falls back to this too.
    assert said[0].startswith("owner-only file"), said
    assert stat.S_IMODE(directory.stat().st_mode) == 0o700, oct(directory.stat().st_mode)
    assert stat.S_IMODE(key.stat().st_mode) == 0o600 and key.stat().st_size == 32
    return key.read_bytes()


def forget_node_key(process, role, state, env):
    """What a new install of the same account starts from."""
    if any(f"{role} node key: OS secure store" in line for line in process.lines):
        gone = security(env, "delete-generic-password", "-s", "org.metadesk.Secret", "-a", f"fips-node-{role}",
                        keychain_path(env))
        assert gone.returncode == 0, gone
    else:
        (state / "metadesk" / f"fips-{role}" / "node.key").unlink()


def run(host, client, crypto, intruder, mode="static", standin=None):
    with tempfile.TemporaryDirectory(prefix="md-yqcl-embed-") as tmp:
        root = Path(tmp).resolve()
        config = "Library/Application Support" if sys.platform == "darwin" else ".config"
        (root / config).mkdir(mode=0o700, parents=True)
        (root / ".config").mkdir(mode=0o700, exist_ok=True)
        state = root / "state"
        env = env_for(str(root))
        env["XDG_STATE_HOME"] = str(state)  # node keys stay inside the temporary HOME
        if sys.platform == "darwin":
            private_keychain(root, env)
        relay = RendezvousRelay() if mode == "rendezvous" else Relay()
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
            if mode in ("mixed", "mixed-daemon"):
                assert standin and os.access(standin, os.X_OK), \
                    f"{mode} needs the {'fipsd' if mode == 'mixed-daemon' else 'stand-in'} executable: {standin}"
                mixed(host, client, os.path.abspath(standin), root, state, env, url, seen, seen_lock,
                      servers, threads, children, real_daemon=mode == "mixed-daemon")
                return
            if mode == "rendezvous":
                rendezvous(host, client, intruder, root, state, env, relay, url, seen, seen_lock,
                           servers, threads, children)
                return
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
                assert refused.returncode == 1 and "--fips-mode is daemon, embedded or auto" in refused.stderr, (why, refused)
            assert not (state / "metadesk").exists(), "a refused start created node state"
            print("PASS: host refuses inconsistent --fips-mode/--fips-config before creating any node state")

            hp = Process(host_args, env)
            children.append(hp)
            hp.wait("nostr bridge ready, waiting for session requests")
            host_node = node_of(hp, "host")
            assert host_node != HOST_NPUB
            assert not any("FIPS daemon" in line for line in hp.lines), hp.lines
            host_key = node_key(hp, "host", state, env)
            where = "owner-only file" if isinstance(host_key, bytes) else "Keychain item"
            print(f"PASS: host starts an embedded node with its own key ({where}) and asks no daemon")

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
            assert refused.returncode == 1 and "--fips-mode is daemon, embedded or auto" in refused.stderr, refused

            cp = Process(client_args, env)
            children.append(cp)
            cp.wait("client: receiving stream")
            hp.wait("host: streaming to client #1")
            assert cp.p.poll() is None and hp.p.poll() is None
            client_node = node_of(cp, "client")
            assert client_node not in (host_node, HOST_NPUB)
            assert not any("FIPS daemon" in line for line in cp.lines), cp.lines
            assert any("TLS" in line for line in cp.lines), cp.lines
            client_key = node_key(cp, "client", state, env)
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
            # A third node that knows the host node and its port queues a
            # connection ahead of the next session and never starts its TLS
            # handshake. The host takes it first and must hang up on it as a
            # node no request named, without waiting for a handshake, then
            # still serve the client that was named (md-yqcl.9).
            intruder_proc = Process([intruder, "client", host_node, str(host_udp), "stall"], env)
            children.append(intruder_proc)
            intruder_proc.wait("client: connected")
            cp2 = Process(client_args, env)
            children.append(cp2)
            cp2.wait("client: receiving stream")
            hp.wait("host: streaming to client #", count=2)
            assert node_of(cp2, "client") == client_node
            assert node_key(cp2, "client", state, env) == client_key
            assert node_key(hp, "host", state, env) == host_key
            with seen_lock:
                accepts = list(seen["session_accept"])
            assert len(accepts) == 2 and accepts[0]["stream_token"] != accepts[1]["stream_token"]
            assert cp2.p.poll() is None and hp.p.poll() is None
            print("PASS: node identity persists across runs; a restarted client renegotiates a fresh token")
            hp.wait("is not the node the session request named")
            intruder_proc.wait("client: host closed the connection")
            assert intruder_proc.p.wait(timeout=30) == 3
            connected = [line.split("accepted connection from ", 1)[1].strip()
                         for line in hp.lines if "accepted connection from " in line]
            assert len(connected) == 3 and connected[0] == connected[2] == client_node, connected
            assert connected[1] not in (client_node, host_node), connected
            assert sum("host: streaming to client" in line for line in hp.lines) == 2
            # It never got as far as a handshake the host would have waited on.
            refused = [i for i, line in enumerate(hp.lines)
                       if f"closed connection from {connected[1]} before any handshake" in line]
            assert len(refused) == 1, hp.lines
            assert not any("TLS handshake failed" in line for line in hp.lines), hp.lines
            assert sum("TLS handshake complete" in line for line in hp.lines) == 2, hp.lines
            print("PASS: a node the request did not name is hung up on before any TLS handshake, "
                  "and the named client is served")
            # Stop the embedded host with a bound client still connected, as
            # in the shutdown incident. The finally block can reap failed
            # fixtures, but a SIGKILL there must not count as a clean stop.
            hp.p.send_signal(signal.SIGINT)
            assert hp.p.wait(timeout=10) == 0, hp.lines
            hp.wait("host: done. served 2 client(s)")
            print("PASS: embedded host exits cleanly on SIGINT with a bound session")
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
            for child in children:
                print(f"--- {os.path.basename(child.p.args[0])} {' '.join(child.p.args[1:])} ---\n"
                      f"{''.join(child.lines)}")


if __name__ == "__main__":
    run(*map(os.path.abspath, sys.argv[1:5]), *sys.argv[5:7])
