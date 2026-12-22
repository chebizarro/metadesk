#!/usr/bin/env python3
"""Windows-only qualification against a relocated, app-local DLL closure."""
import argparse
import base64
import hashlib
import http.server
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import tempfile
import threading


class Handler(http.server.BaseHTTPRequestHandler):
    requests = 0

    def do_GET(self):
        type(self).requests += 1
        key = self.headers.get('Sec-WebSocket-Key')
        if key:
            accept = hashlib.sha1((key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest()
            self.send_response(101)
            self.send_header('Upgrade', 'websocket')
            self.send_header('Connection', 'Upgrade')
            self.send_header('Sec-WebSocket-Accept', base64.b64encode(accept).decode())
            self.end_headers()
        else:
            self.send_response(200)
            self.send_header('Content-Length', str(len(b'verified')))
            self.end_headers()
            self.wfile.write(b'verified')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('runtime', 'probe', 'openssl', 'chain'):
        p.add_argument(name, type=lambda s: Path(s).resolve())
    p.add_argument('hostname')
    a = p.parse_args()
    system = Path(os.environ['SystemRoot'])
    env = {k: v for k, v in os.environ.items()
           if k.upper() not in ('SSL_CERT_FILE', 'SSL_CERT_DIR', 'CURL_CA_BUNDLE',
                                'OPENSSL_CONF', 'OPENSSL_WIN32_UTF8')}
    env['PATH'] = os.pathsep.join(map(str, (system / 'System32', system)))
    with tempfile.TemporaryDirectory(prefix='tls-check-', dir=Path.cwd()) as temp:
        scratch = Path(temp)
        app = scratch / 'relocated app'
        app.mkdir()
        for dll in a.runtime.glob('*.dll'):
            shutil.copy2(dll, app)
        probe = app / a.probe.name
        bundle = app / 'cacert.pem'
        shutil.copy2(a.probe, probe)
        shutil.copy2(a.runtime / bundle.name, bundle)

        def check(*args, expected=0):
            result = subprocess.run([probe, *args], cwd=scratch, env=env, timeout=15)
            if result.returncode != expected:
                raise SystemExit(f'{args}: exit {result.returncode}, expected {expected}')
            print(f'PASS {args}: exit {expected}', flush=True)

        check('chain', a.chain, a.hostname)
        check('chain', a.chain, 'wrong-host.invalid', expected=1)
        bundle.unlink()
        check('chain', a.chain, a.hostname, expected=2)

        def cert(name):
            key, pem = scratch / (name + '.key'), scratch / (name + '.pem')
            subprocess.run([a.openssl, 'req', '-x509', '-newkey', 'rsa:2048',
                            '-noenc', '-days', '1', '-subj', '/CN=localhost',
                            '-addext', 'subjectAltName=DNS:localhost',
                            '-keyout', key, '-out', pem], cwd=scratch,
                           check=True, capture_output=True, timeout=15)
            return key, pem

        key, pem = cert('local')
        _, unrelated = cert('unrelated')
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(pem, key)
        with http.server.HTTPServer(('127.0.0.1', 0), Handler) as server:
            server.socket = tls.wrap_socket(server.socket, server_side=True)
            worker = threading.Thread(target=server.serve_forever)
            worker.start()
            try:
                port = str(server.server_port)
                shutil.copy2(unrelated, bundle)
                check('chain', a.chain, a.hostname, expected=1)
                for mode in ('wss', 'https'):
                    check(mode, port, 'untrusted')
                if Handler.requests:
                    raise SystemExit('untrusted transport reached the HTTP handler')
                shutil.copy2(pem, bundle)
                for mode in ('wss', 'https'):
                    check(mode, port, 'trusted')
            finally:
                server.shutdown()
                worker.join()


if __name__ == '__main__':
    main()
