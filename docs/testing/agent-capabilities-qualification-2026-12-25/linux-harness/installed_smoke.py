#!/usr/bin/env python3
"""Installed-package checks on a private armed desktop (md-72z1.37).

  installed_smoke.py background PATH WIDTH HEIGHT   write a high-entropy RGB PNG
  installed_smoke.py stdio HOST HARNESS_DIR         run inside desktop.sh
  installed_smoke.py http HOST HARNESS_DIR          run inside a fresh desktop.sh

Only the package-manager-installed HOST is exercised. `stdio`: --version,
the device-free audio smoke, and MCP stdio initialize/tools/list without
and with a capability policy. `http`: packaging/smoke-screenshot.py through
the installed mcp-proxy against the installed host serving NIP-98 HTTP.

The test services are disposable and private: the repo's stdlib NIP-01 test
relay on loopback, a NIP-5F Unix-socket signer holding a random host key,
and the host's own allowlist (agent plus the screenshot feature for a random
client key) signed by nostr_event.py. Each phase runs on a fresh desktop:
xdg-desktop-portal-wlr sends no frame for a second screencast of a static
output (deploy/containers/reference/video-validation.md). Readiness follows
the host's own log lines and replies; every wait has a deadline, none is a
sleep.
"""
import json
import os
from pathlib import Path
import queue
import secrets
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

FEATURE_TOOLS = {'metadesk_screenshot', 'metadesk_screenshot_get', 'metadesk_capability_cancel'}
AUDIO_TOOLS = {'metadesk_audio_record', 'metadesk_audio_record_get'}
REFUSED = ('needs_interaction', 'optional capture unavailable', 'screenshot unavailable')


def background(path, width, height):
    raw = b''.join(b'\x00' + os.urandom(width * 3) for _ in range(height))
    chunk = lambda kind, data: (struct.pack('>I', len(data)) + kind + data +
                                struct.pack('>I', zlib.crc32(kind + data)))
    Path(path).write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0))
                           + chunk(b'IDAT', zlib.compress(raw, 1)) + chunk(b'IEND', b''))


class Host:
    """The installed host: JSON-RPC on stdout (stdio mode), diagnostics on stderr."""

    def __init__(self, args, env, log):
        self.log = log
        print('$', ' '.join(map(str, args)), flush=True)
        self.p = subprocess.Popen(args, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True, bufsize=1)
        self.out, self.err = queue.Queue(), queue.Queue()
        self.lines, self.ident, self.eof = [], 0, False
        for stream, q in ((self.p.stdout, self.out), (self.p.stderr, self.err)):
            threading.Thread(target=self._pump, args=(stream, q), daemon=True).start()

    @staticmethod
    def _pump(stream, q):
        for line in stream:
            q.put(line)
        q.put(None)

    def _record(self, line):
        self.lines.append(line)
        self.log.write(line)
        self.log.flush()

    def expect_err(self, wanted, refused=(), timeout=60):
        deadline = time.monotonic() + timeout
        while True:
            try:
                line = self.err.get(timeout=max(0.0, deadline - time.monotonic()))
            except queue.Empty:
                raise RuntimeError(f'host never logged {wanted!r}') from None
            if line is None:
                self.eof = True
                raise RuntimeError(f'host exited before logging {wanted!r}')
            self._record(line)
            if any(r in line for r in refused):
                raise RuntimeError(f'host refused: {line.strip()}')
            if wanted in line:
                return line.strip()

    def request(self, method, params=None, notification=False):
        message = {'jsonrpc': '2.0', 'method': method, 'params': params or {}}
        if not notification:
            self.ident += 1
            message['id'] = self.ident
        self.p.stdin.write(json.dumps(message) + '\n')
        self.p.stdin.flush()
        if notification:
            return None
        line = self.out.get(timeout=20)
        if line is None:
            raise RuntimeError(f'{method}: host closed stdout')
        reply = json.loads(line)
        if reply.get('id') != self.ident or 'result' not in reply:
            raise RuntimeError(f'{method}: unexpected reply {reply}')
        return reply['result']

    def tools(self):
        init = self.request('initialize', {'protocolVersion': '2025-03-26', 'capabilities': {},
                                           'clientInfo': {'name': 'md-72z1.37-installed', 'version': '1'}})
        self.request('notifications/initialized', notification=True)
        return init['serverInfo'], sorted(tool['name'] for tool in self.request('tools/list')['tools'])

    def stop(self):
        self.p.terminate()
        return self.close()

    def close(self):
        self.p.stdin.close()
        try:
            code = self.p.wait(timeout=30)
        finally:
            if self.p.poll() is None:
                self.p.kill()
                self.p.wait()
        while not self.eof:  # exited: drain the rest of its diagnostics
            line = self.err.get(timeout=10)
            if line is None:
                break
            self._record(line)
        return code


class Nip5f(socketserver.StreamRequestHandler):
    """NIP-5F signer for the disposable host key (length-prefixed JSON)."""

    def handle(self):
        import nostr_event as ne
        secret = self.server.secret

        def send(value):
            data = json.dumps(value).encode()
            self.wfile.write(struct.pack('!I', len(data)) + data)
            self.wfile.flush()

        send({'name': 'md-72z1.37-qualification', 'version': 1})
        while len(header := self.rfile.read(4)) == 4:
            rpc = json.loads(self.rfile.read(struct.unpack('!I', header)[0]))
            if 'name' in rpc:
                continue
            method, params = rpc.get('method'), rpc.get('params') or {}
            try:
                if method == 'get_public_key':
                    result = ne.pubkey(secret).hex()
                elif method == 'sign_event':
                    event = params['event']
                    event = json.loads(event) if isinstance(event, str) else event
                    result = ne.sign_event(secret, event['kind'], event['tags'], event['content'],
                                           event['created_at'])
                elif method in ('nip44_encrypt', 'nip44_decrypt'):
                    key = ne.conversation_key(secret, bytes.fromhex(params['peer_pub']))
                    result = (ne.nip44_encrypt(key, params['plaintext']) if method == 'nip44_encrypt'
                              else ne.nip44_decrypt(key, params['cipher_b64']))
                else:
                    raise ValueError(f'unsupported method {method}')
                send({'id': rpc['id'], 'error': None, 'result': result})
            except (KeyError, ValueError) as error:
                send({'id': rpc.get('id'), 'error': str(error), 'result': None})


def step(name, command, env, stdin=None):
    done = subprocess.run(command, env=env, input=stdin, capture_output=True, text=True, timeout=60)
    print(f'$ {" ".join(map(str, command))}\n{done.stdout}{done.stderr}'.rstrip(), flush=True)
    if done.returncode:
        raise RuntimeError(f'{name}: exit {done.returncode}')
    return done.stdout


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def private_file(path, text):
    path.write_text(text)
    path.chmod(0o600)
    return path


def phase_stdio(host, harness, env, log, work, results):
    results['version'] = step('version', [host, '--version'], env).strip()
    step('audio smoke', [sys.executable, harness / 'smoke-audio.py', host], env)
    results['audio_smoke'] = 'PASS'
    plain = Host([host, '--mcp', '--no-input'], env, log)
    plain.expect_err('serving on stdio')
    server, names = plain.tools()
    print('stdio without policy:', server, names, flush=True)
    assert not (FEATURE_TOOLS | AUDIO_TOOLS) & set(names), names
    assert plain.close() == 0
    results['stdio_without_policy'] = names
    # Stdio is a qualified local indicator: the host arms capture itself.
    policy = private_file(work / 'policy.json', json.dumps(
        {'v': 1, 'enabled': ['screenshot', 'audio-record'], 'audio_source': 'md-qual-sink'}))
    stdio = Host([host, '--mcp', '--no-input', '--capability-policy', str(policy)], env, log)
    results['armed'] = stdio.expect_err('screenshot armed', refused=REFUSED)
    stdio.expect_err('serving on stdio', refused=REFUSED)
    server, names = stdio.tools()
    print('stdio with policy:', names, flush=True)
    assert FEATURE_TOOLS | AUDIO_TOOLS <= set(names), names
    assert stdio.close() == 0
    results['stdio_with_policy'] = names


def phase_http(host, harness, env, log, work, results):
    import nostr_event
    from account_startup_fixture import PrivateUnixServer, Relay
    host_secret, client_secret = secrets.token_bytes(32), secrets.token_bytes(32)
    host_pub, client_pub = nostr_event.pubkey(host_secret).hex(), nostr_event.pubkey(client_secret).hex()
    key = private_file(work / 'client.key', client_secret.hex() + '\n')
    env['NOSTR_SIGNER_SOCK'] = str(work / 'signer.sock')
    signer = PrivateUnixServer(env['NOSTR_SIGNER_SOCK'], Nip5f)
    signer.secret = host_secret
    relay = Relay()
    relay.connection_watchdog = 3600
    event = nostr_event.allowlist(host_secret, client_pub, int(time.time()))
    relay.events = {event['id']: event}
    for server in (signer, relay):
        threading.Thread(target=server.serve_forever, daemon=True).start()
    step('account add', [host, 'account', 'add', 'nip5f', host_pub, 'qualification host'], env)
    step('bind host role', [host, 'account', 'bind-role', 'host', 'nip5f', host_pub], env)
    policy = private_file(work / 'policy.json', json.dumps({'v': 1, 'enabled': ['screenshot']}))
    port = free_port()
    url = f'http://127.0.0.1:{port}/mcp'
    # HTTP alone is not a local indicator: arm unattended behind the
    # management endpoint the policy starts.
    served = Host([host, '--mcp-http', str(port), '--mcp-http-bind', '127.0.0.1', '--mcp-allow-host-list',
                   '--relay', f'ws://127.0.0.1:{relay.server_address[1]}', '--capability-policy', str(policy),
                   '--capture-unattended', '--no-input'], env, log)
    try:
        served.expect_err('serving on HTTP', refused=REFUSED)
        loaded = served.expect_err('host allowlist loaded', refused=REFUSED)
        print(loaded, flush=True)
        assert '1 with agent' in loaded, loaded
        results['allowlist'] = loaded
        results['features'] = step('access features', [host, 'access', 'features'], env).strip()
        out = step('screenshot smoke', [sys.executable, harness / 'smoke-screenshot.py', host, url, key], env)
        results['screenshot_smoke'] = out.strip().splitlines()[-1]
    finally:
        code = served.stop()
        relay.shutdown()
        signer.shutdown()
    print('HTTP host exit', code, flush=True)
    assert code == 0, code


def main():
    if sys.argv[1:2] == ['background'] and len(sys.argv) == 5:
        background(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
        return
    if sys.argv[1:2] not in (['stdio'], ['http']) or len(sys.argv) != 4:
        sys.exit(__doc__)
    host, harness = sys.argv[2], Path(sys.argv[3]).resolve()
    sys.path.insert(0, str(harness))
    env = dict(os.environ)
    results = {}
    with open(Path(env['XDG_RUNTIME_DIR']) / 'host.log', 'a') as log:
        work = Path(tempfile.mkdtemp(prefix='md-qual-'))
        (phase_stdio if sys.argv[1] == 'stdio' else phase_http)(host, harness, env, log, work, results)
    print('RESULTS ' + json.dumps(results), flush=True)


if __name__ == '__main__':
    main()
