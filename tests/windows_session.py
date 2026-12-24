#!/usr/bin/env python3
"""Native host/client recovery over pinned loopback TLS, with private NIP-46 signers."""
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import threading

sys.dont_write_bytecode = True
from direct_ip_session import Process, Proxy, ProxyServer, seed_allowlist
from account_startup_fixture import Relay
from test_access_cli import HOST_NPUB
from test_client_startup import env_for


def run(host, client, bunker, crypto, root):
    env = env_for(str(root))
    for name in ('APPDATA', 'LOCALAPPDATA', 'TEMP', 'TMP'):
        path = root / name
        path.mkdir()
        env[name] = str(path)
    env['USERPROFILE'] = str(root)
    (root / '.config').mkdir()

    with Relay() as relay, ProxyServer(('127.0.0.1', 0), Proxy) as proxy:
        url = f'ws://127.0.0.1:{relay.server_address[1]}'
        seed_allowlist(relay, crypto, env)
        with socket.socket() as reserve:
            reserve.bind(('127.0.0.1', 0))
            proxy.target = reserve.getsockname()[1]
        proxy.lock = threading.Condition()
        proxy.proofs, proxy.connections = [], []
        proxy.blackholed, proxy.release = set(), threading.Event()
        servers = (relay, proxy)
        threads = [threading.Thread(target=s.serve_forever) for s in servers]
        for thread in threads:
            thread.start()
        children = []

        def launch(name, args, stdin=None):
            process = Process(args, env, stdin=stdin)
            children.append((name, process))
            return process

        try:
            uris = []
            for role in ('host', 'client'):
                signer = launch(role + ' signer', [bunker, role, url], subprocess.PIPE)
                signer.wait('bunker://')
                uris.append(next(line.strip() for line in signer.lines if line.startswith('bunker://')))
            pipe = r'\\.\pipe\metadesk-' + root.name
            hp = launch('host', [host, '--bind', '127.0.0.1', '--port', str(proxy.target),
                                '--no-capture', '--no-input', '--relay', url, '--bunker', uris[0],
                                '--attended', '--management-socket', pipe])
            hp.wait('nostr bridge ready, waiting for session requests')
            cp = launch('client', [client, '--host', '127.0.0.1', '--npub', HOST_NPUB,
                                   '--port', str(proxy.server_address[1]), '--no-display',
                                   '--relay', url, '--bunker', uris[1]])
            cp.wait('client: receiving stream')
            hp.wait('host: streaming to client #1')
            with proxy.lock:
                assert len(proxy.proofs) == 1 and proxy.proofs[0][0][:2] == b'\x16\x03'
                lengths = tuple(map(len, proxy.proofs[0]))
                # Without capture/input, post-bind traffic in both directions
                # demonstrates the live keepalive path before fault injection.
                assert proxy.lock.wait_for(lambda: all(len(data) > baseline for data, baseline in
                           zip(proxy.proofs[0], lengths)), timeout=5), 'no bidirectional post-bind traffic'
                for sock in proxy.connections[0]:
                    sock.shutdown(socket.SHUT_RDWR)
            hp.wait('ready for next authorized session request')
            cp.wait('client: reconnected')
            hp.wait('host: streaming to client #2')
            print('PASS: same host and client reconnect after TCP loss')

            with proxy.lock:
                assert len(proxy.connections) == 2
                proxy.blackholed.add(1)
            # Both proxy endpoints remain open until after both native peers
            # independently log their liveness decision, so no FIN is evidence.
            hp.wait('host: client silent for 6000 ms')
            cp.wait('client: host silent for 6000 ms')
            cp.wait('client: reconnected', count=2)
            hp.wait('host: streaming to client #3')
            assert hp.p.poll() is None and cp.p.poll() is None
            with proxy.lock:
                assert len(proxy.connections) == 3
            with cp.changed:
                requests = re.findall(r'sending session request DM \(request_id=([^,) ]+)', ''.join(cp.lines))
            assert len(requests) == len(set(requests)) == 3, requests
            with relay.lock:
                assert relay.reqs == relay.eoses and relay.oks >= 6
            print('PASS: both peers detect silent loss and bind again with a fresh request ID')

            def manage(area, *args):
                return json.loads(subprocess.check_output([host, area, '--socket', pipe, *args],
                                                         env=env, timeout=10))

            assert manage('requests', 'list')['requests'] == []
            state = manage('session', 'list')
            kicked = manage('session', 'kick', state['session']['session_id'],
                            state['generation'], str(state['revision']))
            # The owner can finish teardown before the reply snapshot is made.
            assert kicked['ok'] and (kicked['session'] is None or kicked['session']['revoked'])
            cp.wait('client: reconnected', count=3)
            hp.wait('host: streaming to client #4')
            assert manage('session', 'list')['session']['session_id'] != state['session']['session_id']
            print('PASS: authenticated Windows management kick closes the session; client binds afresh')
        finally:
            proxy.release.set()
            try:
                for name, process in reversed(children):
                    if process.p.stdin is not None:
                        process.p.stdin.close()
                    process.stop()
                    if 'signer' not in name:
                        print(f"--- {name} ---\n{''.join(process.lines)}")
            finally:
                with proxy.lock:
                    for pair in proxy.connections:
                        for sock in pair:
                            sock.close()
                for server in servers:
                    server.shutdown()
                for thread in threads:
                    thread.join(timeout=5)
                    assert not thread.is_alive()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='md-win-session-', dir=os.getcwd()) as tmp:
        run(*map(os.path.abspath, sys.argv[1:]), Path(tmp))
