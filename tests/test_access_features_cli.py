#!/usr/bin/env python3
"""md-lyku: Manager-less feature grants against a live managed co-host, and
md-l3n0: the same edits against a standalone MCP HTTP host's allowlist.

`metadesk-host access grant-features|revoke-features|set-features|show-features`
edit through the host's management access.list/access.set path. The host
publishes the private allowlist to an isolated relay, waits for OK, and
projects it into live NIP-98 MCP contexts. Readiness is event-driven: host log
lines, management.subscribe snapshots and relay EVENT/OK, never sleeps.
"""
import base64
import hashlib
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
from account_startup_fixture import Relay, PrivateUnixServer
from test_access_cli import Signer, HOST_PK, CLIENT_PK, CLIENT_NPUB
from test_cohost import Host, free_port, tool_call
from test_mcp_proxy import sign, grants

FEATURE_TOKENS = ["screenshot", "audio-live", "audio-record", "files-read", "files-write", "shell"]


def main():
    host, fixture, crypto = map(os.path.abspath, sys.argv[1:4])
    base = '/private/tmp' if sys.platform == 'darwin' else '/tmp'
    with tempfile.TemporaryDirectory(prefix='md-lyku-', dir=base) as tmp:
        root = Path(tmp).resolve()
        home = root / 'home'
        home.mkdir(mode=0o700)
        runtime = root / 'runtime'
        runtime.mkdir(mode=0o700)
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(('MD_', 'XDG_', 'NOSTR_', 'GNOSTR_')) and
               k not in ('DBUS_SESSION_BUS_ADDRESS', 'DISPLAY', 'WAYLAND_DISPLAY')}
        env.update(HOME=str(home), XDG_CONFIG_HOME=str(home/'config'),
                   XDG_RUNTIME_DIR=str(runtime), XDG_SESSION_ID='md-lyku-fixture',
                   MD_TEST_INSTANCE_LOCK_DIR=str(root),
                   XDG_STATE_HOME=str(home/'state'),
                   NOSTR_SIGNER_SOCK=str(root/'signer.sock'),
                   DBUS_SESSION_BUS_ADDRESS='unix:path='+str(root/'no-bus'))
        export = root / 'files' / 'export'
        export.mkdir(parents=True)
        for path in (export.parent, export):
            path.chmod(0o700)
        blob = os.urandom(4096)
        (export / 'big.bin').write_bytes(blob)
        policy = root / 'policy.json'
        # files-read and shell are enabled; audio-live is not.
        policy.write_text(json.dumps({"v": 1, "enabled": ["files-read", "shell"],
                                      "read_roots": [{"id": "export", "path": str(export)}]}))
        policy.chmod(0o600)
        sock = root / 'host.sock'

        def run(args, code):
            p = subprocess.run(args, env=env, text=True, input='', capture_output=True, timeout=30)
            assert p.returncode == code, (args, p.returncode, p.stdout, p.stderr)
            return p

        def access(*args, code=0):
            return run([host, 'access', '--socket', str(sock), *args], code)

        def host_events():
            with relay.lock:
                return sorted((e for e in relay.events.values()
                               if e['pubkey'] == HOST_PK and e['kind'] == 30000),
                              key=lambda e: e['created_at'])

        def private_tags(event):
            plain = subprocess.run([crypto, 'host'], env=env, text=True, timeout=15, check=True,
                                   capture_output=True, input=json.dumps(
                                       {"method": "nip44_decrypt",
                                        "params": {"peer_pub": HOST_PK, "cipher_b64": event["content"]}}))
            return json.loads(json.loads(plain.stdout))

        def row(features, enabled='files-read,shell', caps='agent'):
            return f'{CLIENT_PK}\t{caps}\tfeatures_v1:{features}\tenabled:{enabled}\n'

        relay = Relay()
        signer = PrivateUnixServer(env['NOSTR_SIGNER_SOCK'], Signer)
        signer.crypto, signer.role = crypto, 'host'
        servers = [relay, signer]
        threads = [threading.Thread(target=s.serve_forever, daemon=True) for s in servers]
        for thread in threads:
            thread.start()
        try:
            run([host, 'account', 'add', 'nip5f', HOST_PK, 'Feature grant fixture'], 0)
            run([host, 'account', 'bind-role', 'host', 'nip5f', HOST_PK], 0)
            now = int(time.time())
            first = sign(crypto, env, grants('v1:agent'), now - 10, feature_writer=True)
            with relay.lock:
                relay.events = {first['id']: first}
            http_port = free_port()

            def request(nonce, body):
                auth = dict(kind=27235, pubkey=CLIENT_PK, created_at=int(time.time()), content="",
                            tags=[["u", f"http://localhost:{http_port}/mcp"], ["method", "POST"],
                                  ["test-nonce", nonce],
                                  ["payload", hashlib.sha256(body.encode()).hexdigest()]])
                signed = subprocess.run([crypto, 'client'], env=env, text=True, timeout=5,
                                        input=json.dumps(dict(method="sign_event", params=dict(event=auth))),
                                        capture_output=True, check=True)
                header = "Nostr " + base64.b64encode(signed.stdout.strip().encode()).decode()
                c = http.client.HTTPConnection('127.0.0.1', int(http_port), timeout=5)
                try:
                    c.request('POST', '/mcp', body, {'Authorization': header,
                                                     'Content-Type': 'application/json'})
                    response = c.getresponse()
                    return response.status, response.read()
                finally:
                    c.close()

            nonces = iter(range(1, 1 << 20))

            def rpc(msg, expected=200):
                status, body = request(f'n{next(nonces)}', json.dumps(msg))
                assert status == expected, (status, body)
                return json.loads(body) if body else None

            rids = iter(range(10, 1 << 20))

            def files(tool, args):
                reply = rpc(tool_call(next(rids), 'metadesk_files_' + tool, args))
                result = reply.get('result') or {}
                text = result.get('content', [{}])[0].get('text', '{}') if result else '{}'
                return bool(result.get('isError') or 'error' in reply), json.loads(text), reply

            managed = ['--no-input', '--no-enable-accessibility', '--managed',
                       '--port', free_port(), '--bind', '127.0.0.1',
                       '--relay', f'ws://127.0.0.1:{relay.server_address[1]}',
                       '--management-socket', str(sock), '--capability-policy', str(policy)]
            with Host([fixture, '--cohost-fixture', '-1', *managed, '--with-stream',
                       '--mcp-http', http_port, '--mcp-http-bind', '127.0.0.1',
                       '--mcp-allow-host-list'], env) as combined:
                combined.wait('co-host serving on HTTP', combined.err)
                combined.wait('host allowlist loaded', combined.err)

                def allowlist_updates():
                    with combined.changed:
                        return sum('host allowlist updated' in line for line in combined.err)

                def await_updates(count):
                    with combined.changed:
                        assert combined.changed.wait_for(
                            lambda: sum('host allowlist updated' in line for line in combined.err) >= count
                            or combined.p.poll() is not None, timeout=20), combined.err
                    assert allowlist_updates() >= count, combined.err

                rpc(dict(jsonrpc="2.0", id=1, method="initialize",
                         params={"protocolVersion": "2024-11-05", "capabilities": {},
                                 "clientInfo": {"name": "fixture", "version": "1"}}))
                rpc(dict(jsonrpc="2.0", method="notifications/initialized"), 202)

                # Before any grant, the NIP-98 principal cannot open a file.
                err, meta, reply = files('open_read', {"root": "export", "path": "big.bin"})
                assert err, reply

                # Usage and validation refusals never contact the relay.
                published = len(host_events())
                assert access('show-features', CLIENT_NPUB).stdout == row('none')
                assert access('show-features', CLIENT_PK).stdout == row('none')
                assert 'unknown feature' in access('grant-features', CLIENT_PK, 'teleport', code=2).stderr
                access('grant-features', CLIENT_PK, code=2)
                access('set-features', CLIENT_PK, 'none,files-read', code=2)
                access('grant-features', 'npub1bad', 'files-read', code=2)
                refused = access('grant-features', CLIENT_PK, 'audio-live', code=1)
                assert 'not enabled by the host capability policy: audio-live' in refused.stderr, refused
                assert 'enabled: files-read,shell' in refused.stderr, refused
                refused = access('grant-features', CLIENT_PK, 'shell', code=2)
                assert '--i-understand-shell-runs-commands' in refused.stderr, refused
                assert 'This grant runs arbitrary commands as you' in refused.stderr, refused
                missing = access('grant-features', HOST_PK[:-2] + 'aa', 'files-read', code=1)
                assert 'not in the host allowlist' in missing.stderr, missing
                assert len(host_events()) == published, host_events()
                print('PASS: show-features, subset refusal, shell confirmation and usage errors publish nothing')

                # Grant files-read: one relay-acknowledged, marked private list.
                updates = allowlist_updates()
                granted = access('grant-features', CLIENT_NPUB, 'files-read')
                assert granted.stdout == row('files-read'), granted
                events = host_events()
                assert len(events) == published + 1, events
                latest = events[-1]
                assert ["metadesk-acl", "features-v1"] in latest['tags'], latest['tags']
                tags = private_tags(latest)
                assert ["metadesk-features", CLIENT_PK, "v1:files-read"] in tags, tags
                assert ["metadesk-caps", CLIENT_PK, "v1:agent"] in tags, tags
                with relay.lock:
                    assert relay.oks >= 1
                await_updates(updates + 1)  # relay reflection of the host's own write
                print('PASS: grant-features files-read publishes one marked private allowlist with relay OK')

                # The live NIP-98 principal can now use metadesk_files_* tools.
                tools = rpc(dict(jsonrpc="2.0", id=next(rids), method="tools/list"))
                names = {tool['name'] for tool in tools['result']['tools']}
                assert {'metadesk_files_open_read', 'metadesk_files_read'} <= names, names
                sub = socket.socket(socket.AF_UNIX)
                sub.settimeout(20)
                sub.connect(str(sock))
                sub.sendall(b'{"v":1,"method":"management.subscribe"}\n')
                frames = sub.makefile()

                def await_files_ops(predicate):
                    while True:
                        frame = json.loads(frames.readline())
                        for status in frame.get('feature_status', []):
                            if status['feature'] == 'files-read' and predicate(status['operations']):
                                return status['operations']

                err, meta, reply = files('open_read', {"root": "export", "path": "big.bin"})
                assert not err and meta.get('handle'), reply
                handle = meta['handle']
                ops = await_files_ops(lambda ops: any(op.get('owner_pubkey') == CLIENT_PK for op in ops))
                assert ops[0]['owner_class'] == 'live_nip98' and ops[0]['transport'] == 'http', ops
                # The worker answers a replayed read once ready; bounded by the deadline.
                deadline = time.monotonic() + 10
                while True:
                    err, meta, reply = files('read', {"handle": handle, "offset": 0, "max_bytes": 4096})
                    assert not err, reply
                    if meta.get('state') != 'pending':
                        break
                    assert time.monotonic() < deadline, meta
                assert base64.b64decode(meta['data'], validate=True) == blob, meta
                print('PASS: NIP-98 caller reads an exported file after the CLI grant')

                # Revoke while the read handle is still open: the operation ends.
                updates = allowlist_updates()
                revoked = access('revoke-features', CLIENT_PK, 'files-read')
                assert revoked.stdout == row('none'), revoked
                await_files_ops(lambda ops: not ops)
                err, meta, reply = files('read_status', {"handle": handle})
                assert err and meta.get('code') in ('denied', 'not_found'), reply
                err, meta, reply = files('open_read', {"root": "export", "path": "big.bin"})
                assert err, reply
                await_updates(updates + 1)
                tags = private_tags(host_events()[-1])
                assert not any(t[0] == 'metadesk-features' for t in tags), tags
                print('PASS: revoke-features mid-operation removes the live handle and refuses new opens')

                # Shell with explicit acknowledgement, then set-features replaces the set.
                shell = access('grant-features', CLIENT_PK, 'shell', '--i-understand-shell-runs-commands')
                assert shell.stdout == row('shell') and 'arbitrary commands as you' in shell.stderr, shell
                assert access('set-features', CLIENT_PK, 'files-read,shell').stdout == row('files-read,shell')
                assert access('set-features', CLIENT_PK, 'none').stdout == row('none')
                print('PASS: shell grant needs the acknowledgement flag; set-features replaces the set')

                # Older-Manager protection: a vocabulary-less edit is refused by the host.
                def management(method, **params):
                    with socket.socket(socket.AF_UNIX) as conn:
                        conn.settimeout(5)
                        conn.connect(str(sock))
                        conn.sendall((json.dumps(dict(v=1, method=method, **params)) + '\n').encode())
                        with conn.makefile() as reply:
                            return json.loads(reply.readline())
                assert access('grant-features', CLIENT_PK, 'files-read').stdout == row('files-read')
                policy_state = management('access.list')
                legacy = management('access.set', peer=CLIENT_PK, caps=2,
                                    generation=policy_state['generation'],
                                    revision=policy_state['revision'],
                                    policy_version=policy_state['policy_version'])
                assert not legacy['ok'] and legacy['error'] == 'feature_vocabulary_required', legacy

                # A newer writer's unknown vocabulary is shown as locked and never rewritten.
                updates = allowlist_updates()
                newer = sign(crypto, env, grants('v1:agent') +
                             [["metadesk-features", CLIENT_PK, "v1:files-read,teleport"]],
                             host_events()[-1]['created_at'] + 1, feature_writer=True)
                with relay.lock:
                    relay.events[newer['id']] = newer
                    for peer in list(relay.peers):
                        for sid, filters in peer.subs.copy().items():
                            if any('metadesk-allowlist' in f.get('#d', []) for f in filters):
                                peer.send(["EVENT", sid, newer])
                await_updates(updates + 1)
                published = len(host_events())
                locked = access('show-features', CLIENT_PK, code=1)
                assert 'unknown feature vocabulary' in locked.stderr, locked
                access('grant-features', CLIENT_PK, 'shell', '--i-understand-shell-runs-commands', code=1)
                access('set-features', CLIENT_PK, 'none', code=1)
                assert len(host_events()) == published and host_events()[-1]['id'] == newer['id']
                print('PASS: older-Manager edits and newer-vocabulary records are refused without publishing')
                sub.close()
                frames.close()
                combined.p.send_signal(signal.SIGTERM)
                combined.finish(0)

            # md-l3n0: the same edits through a standalone MCP HTTP host (no
            # --with-stream), whose allowlist comes from its own relay REQ.
            # Its management endpoint used to answer policy_unavailable here.
            fresh = sign(crypto, env, grants('v1:agent'),
                         max(e['created_at'] for e in host_events()) + 1, feature_writer=True)
            with relay.lock:
                relay.events = {fresh['id']: fresh}
                oks = relay.oks
            http_port = free_port()
            standalone = [fixture, '--no-a11y-fixture', '-1', '--no-input', '--no-enable-accessibility',
                          '--no-capture', '--relay', f'ws://127.0.0.1:{relay.server_address[1]}',
                          '--management-socket', str(sock), '--capability-policy', str(policy),
                          '--mcp-http', http_port, '--mcp-http-bind', '127.0.0.1', '--mcp-allow-host-list']
            with Host(standalone, env) as alone:
                alone.wait('serving on HTTP', alone.err)
                alone.wait('host allowlist loaded', alone.err)
                assert not any('with-stream' in line for line in alone.err), alone.err

                def alone_updates(count):
                    with alone.changed:
                        assert alone.changed.wait_for(
                            lambda: sum('host allowlist updated' in line for line in alone.err) >= count
                            or alone.p.poll() is not None, timeout=20), alone.err
                        assert sum('host allowlist updated' in line for line in alone.err) >= count, alone.err

                rpc(dict(jsonrpc="2.0", id=1, method="initialize",
                         params={"protocolVersion": "2024-11-05", "capabilities": {},
                                 "clientInfo": {"name": "fixture", "version": "1"}}))
                rpc(dict(jsonrpc="2.0", method="notifications/initialized"), 202)
                err, meta, reply = files('open_read', {"root": "export", "path": "big.bin"})
                assert err, reply
                assert access('show-features', CLIENT_PK).stdout == row('none')
                refused = access('grant-features', CLIENT_PK, 'shell', code=2)
                assert '--i-understand-shell-runs-commands' in refused.stderr, refused
                published = len(host_events())
                granted = access('grant-features', CLIENT_NPUB, 'files-read')
                assert granted.stdout == row('files-read'), granted
                events = host_events()
                assert len(events) == published + 1, events
                tags = private_tags(events[-1])
                assert ["metadesk-features", CLIENT_PK, "v1:files-read"] in tags, tags
                with relay.lock:
                    assert relay.oks > oks
                alone_updates(1)
                err, meta, reply = files('open_read', {"root": "export", "path": "big.bin"})
                assert not err and meta.get('handle'), reply
                print('PASS: standalone MCP host: grant-features publishes with relay OK and the '
                      'NIP-98 caller can open an exported file')
                revoked = access('revoke-features', CLIENT_PK, 'files-read')
                assert revoked.stdout == row('none'), revoked
                alone_updates(2)
                err, meta, reply = files('open_read', {"root": "export", "path": "big.bin"})
                assert err, reply
                print('PASS: standalone MCP host: revoke-features refuses new opens')
                alone.p.send_signal(signal.SIGTERM)
                alone.finish(0)
        finally:
            for server in servers:
                server.shutdown()
                server.server_close()
            for thread in threads:
                thread.join()
    print('PASS: Manager-less access feature grants over the live host management path')


if __name__ == '__main__':
    main()
