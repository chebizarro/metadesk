#!/usr/bin/env python3
"""Private loopback relays for the Managers' relay check (test_relay_check).

stdlib-only, 127.0.0.1 on random ports. Each server answers NIP-11 over HTTP
and the WebSocket upgrade on the same port, like a relay. It records every
frame a client sends: the check must not subscribe, publish or answer AUTH.
"""
import base64
import hashlib
import json
import socket
import socketserver
import subprocess
import sys


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = False
    block_on_close = True  # server_close() joins handlers, so frames are final

    def __init__(self, nip11=None, websocket=True, tls_garbage=False):
        super().__init__(("127.0.0.1", 0), Handler)
        self.nip11, self.websocket, self.tls_garbage = nip11, websocket, tls_garbage
        self.frames, self.upgrades = [], 0

    def url(self, scheme="ws"):
        return f"{scheme}://127.0.0.1:{self.server_address[1]}/"


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        # A deadlock safety bound, not a completion timer.
        self.request.settimeout(30)
        server = self.server
        try:
            if server.tls_garbage:
                # Plain HTTP where a TLS ServerHello is expected.
                self.wfile.write(b"HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n")
                return
            if not self.rfile.readline(8192):
                return
            headers = {}
            while True:
                line = self.rfile.readline(8192)
                if line in (b"\r\n", b"\n", b""):
                    break
                key, value = line.decode().split(":", 1)
                headers[key.strip().lower()] = value.strip()
            key = headers.get("sec-websocket-key")
            if key is None or not server.websocket:
                body = json.dumps(server.nip11).encode() if key is None and server.nip11 is not None else b"{}"
                status = b"200 OK" if key is None and server.nip11 is not None else b"404 Not Found"
                self.wfile.write(b"HTTP/1.1 " + status + b"\r\nContent-Type: application/nostr+json\r\n"
                                 b"Content-Length: " + str(len(body)).encode() + b"\r\nConnection: close\r\n\r\n" + body)
                return
            accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
            self.wfile.write(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                             b"Sec-WebSocket-Accept: " + accept + b"\r\n\r\n")
            server.upgrades += 1
            if (server.nip11 or {}).get("limitation", {}).get("auth_required"):
                challenge = json.dumps(["AUTH", "fixture-challenge"]).encode()
                self.wfile.write(bytes([0x81, len(challenge)]) + challenge)
            self.wfile.flush()
            while True:
                head = self.rfile.read(2)
                if len(head) < 2:
                    return
                opcode, length = head[0] & 15, head[1] & 127
                if length == 126:
                    length = int.from_bytes(self.rfile.read(2), "big")
                elif length == 127:
                    length = int.from_bytes(self.rfile.read(8), "big")
                mask = self.rfile.read(4) if head[1] & 128 else b"\0\0\0\0"
                payload = bytes(v ^ mask[i % 4] for i, v in enumerate(self.rfile.read(length)))
                if opcode == 8:
                    return
                if opcode == 1:
                    server.frames.append(payload.decode(errors="replace"))
        except (OSError, ValueError):
            pass


def main(binary):
    servers = {
        "open": Server({"name": "open", "supported_nips": [1, 11, 40], "limitation": {"auth_required": False}}),
        "auth": Server({"name": "auth", "supported_nips": [1, 11, 42], "limitation": {"auth_required": True}}),
        "noinfo": Server(None),
        "notrelay": Server({"name": "web"}, websocket=False),
        "tls": Server(tls_garbage=True),
    }
    import threading
    threads = [threading.Thread(target=s.serve_forever) for s in servers.values()]
    for t in threads:
        t.start()
    try:
        args = [f"{name}={s.url('wss' if name == 'tls' else 'ws')}" for name, s in servers.items()]
        args.append("dns=wss://relay-check.invalid/")
        out = subprocess.run([binary] + args, capture_output=True, text=True, timeout=120)
    finally:
        for s in servers.values():
            s.shutdown()
            s.server_close()
        for t in threads:
            t.join()
    sys.stderr.write(out.stderr)
    print(out.stdout, end="")
    assert out.returncode == 0, out.returncode
    lines = {line.split()[0]: line for line in out.stdout.splitlines()}
    expect = {
        "open": "open reachable info=1 auth=0 nip40=1 tls=0 | Reachable · No sign-in required · Unencrypted",
        "auth": "auth reachable info=1 auth=1 nip40=0 tls=0 | Reachable · Sign-in required · "
                "Hosts can’t announce here (no NIP-40) · Unencrypted",
        "noinfo": "noinfo reachable info=0 auth=0 nip40=0 tls=0 | Reachable · "
                  "No relay information, so hosts can’t announce here · Unencrypted",
        "notrelay": "notrelay not_relay info=1 auth=0 nip40=0 tls=0 | "
                    "Can’t reach relay: the server didn’t accept a relay connection",
        "tls": "tls tls info=0 auth=0 nip40=0 tls=1 | Can’t reach relay: the secure connection failed",
        "dns": "dns dns info=0 auth=0 nip40=0 tls=1 | Can’t reach relay: the server name wasn’t found",
    }
    for name, line in expect.items():
        assert lines.get(name) == line, (name, lines.get(name), line)
    for name in ("open", "auth", "noinfo"):
        assert servers[name].upgrades == 1, (name, servers[name].upgrades)
    for name, s in servers.items():
        # No REQ, EVENT, CLOSE or AUTH: the check only connects.
        assert s.frames == [], (name, s.frames)
    print("relay check fixture: reachable, auth, no NIP-11, not a relay, TLS and DNS")


if __name__ == "__main__":
    main(sys.argv[1])
