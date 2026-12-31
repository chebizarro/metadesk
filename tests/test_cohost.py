#!/usr/bin/env python3
"""Real host lifecycle, fake desktop, isolated signer/relay and runtime paths."""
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
import zlib

sys.dont_write_bytecode = True
from account_startup_fixture import Relay, PrivateUnixServer
from test_access_cli import Signer, HOST_PK, CLIENT_PK
from test_mcp_proxy import sign, grants


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return str(sock.getsockname()[1])


class Host:
    def __init__(self, args, env, pass_fds=()):
        self.p = subprocess.Popen(args, env=env, pass_fds=pass_fds,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True)
        self.out, self.err = [], []
        self.changed = threading.Condition()

        def drain(stream, lines):
            with stream:
                for line in stream:
                    with self.changed:
                        lines.append(line)
                        self.changed.notify_all()
            with self.changed:
                self.changed.notify_all()

        self.readers = [threading.Thread(target=drain, args=(stream, lines))
                        for stream, lines in ((self.p.stdout, self.out), (self.p.stderr, self.err))]
        for reader in self.readers:
            reader.start()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        try:
            self.p.stdin.close()
        except BrokenPipeError:
            pass
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait(timeout=10)
        for reader in self.readers:
            reader.join(timeout=10)
            assert not reader.is_alive()

    def wait(self, text, lines):
        with self.changed:
            assert self.changed.wait_for(lambda: any(text in line for line in lines)
                                         or self.p.poll() is not None, timeout=20), self.err
            assert any(text in line for line in lines), (text, self.out, self.err)

    def finish(self, code):
        assert self.p.wait(timeout=15) == code, (self.out, self.err)
        for reader in self.readers:
            reader.join(timeout=5)
            assert not reader.is_alive()

    def tools(self):
        self.p.stdin.write('{"jsonrpc":"2.0","method":"notifications/initialized"}\n'
                           '{"jsonrpc":"2.0","id":2,"method":"tools/list"}\n')
        self.p.stdin.flush()
        self.wait('"id":2', self.out)
        return next(msg["result"]["tools"] for msg in map(json.loads, self.out) if msg.get("id") == 2)

    def call(self, rid, tool, args):
        self.p.stdin.write(json.dumps(tool_call(rid, tool, args)) + '\n')
        self.p.stdin.flush()
        self.wait(f'"id":{rid}', self.out)
        return next(msg for msg in map(json.loads, self.out) if msg.get('id') == rid)

    def initialize(self):
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                                      "params": {"protocolVersion": "2024-11-05",
                                                 "capabilities": {},
                                                 "clientInfo": {"name": "fixture", "version": "1"}}}) + "\n")
        self.p.stdin.flush()
        self.wait('"id":1', self.out)
        assert any(json.loads(line).get("result", {}).get("protocolVersion") for line in self.out)


def tool_call(rid, tool, args):
    return dict(jsonrpc='2.0', id=rid, method='tools/call',
                params=dict(name=tool, arguments=args))


def verify_screenshot(call):
    started = call(3, 'metadesk_screenshot', {})['result']
    state = json.loads(started['content'][0]['text'])
    assert state['state'] == 'pending', started
    handle = state['handle']
    deadline = time.monotonic() + 3
    for rid in range(4, 1024):
        result = call(rid, 'metadesk_screenshot_get', {'handle': handle})['result']
        assert not result.get('isError'), result
        state = json.loads(result['content'][0]['text'])
        if state['state'] == 'ready':
            break
        assert state['state'] == 'pending' and time.monotonic() < deadline, state
    else:
        raise AssertionError('screenshot never became ready')
    assert state['frame_seq'] == 2 and state['region'] == [0, 0, 64, 64], state
    image = result['content'][1]
    assert image['type'] == 'image' and image['mimeType'] == 'image/png', image
    png = base64.b64decode(image['data'], validate=True)
    assert png.startswith(b'\x89PNG\r\n\x1a\n')
    pos, idat = 8, bytearray()
    while pos + 12 <= len(png):
        size = int.from_bytes(png[pos:pos+4], 'big')
        kind, data = png[pos+4:pos+8], png[pos+8:pos+8+size]
        if kind == b'IHDR':
            assert data[:10] == b'\0\0\0\x40\0\0\0\x40\x08\x02'
        elif kind == b'IDAT':
            idat.extend(data)
        pos += size + 12
    pixels = zlib.decompress(idat)
    # First RGB pixel is invariant under PNG filtering (no left/above pixel).
    assert len(pixels) == 64 * (1 + 64 * 3) and pixels[1:4] == b'EEE'


NO_A11Y = 'host[mcp]: accessibility backend unavailable ('
AX_TOOLS = ('metadesk_windows', 'metadesk_find', 'metadesk_click')
FILES_READ_TOOLS = ['metadesk_files_list_roots', 'metadesk_files_stat', 'metadesk_files_open_read',
                    'metadesk_files_read_status', 'metadesk_files_read', 'metadesk_files_finish_read',
                    'metadesk_files_cancel_read']


def assert_no_a11y_log(err, serving):
    """Exactly one startup line, naming the missing permission (md-72z1.40)."""
    lines = [line for line in err if NO_A11Y in line]
    assert len(lines) == 1, err
    permission = {'darwin': 'macOS Accessibility permission', 'win32': 'UI Automation'}.get(
        sys.platform, 'AT-SPI accessibility bus')
    assert permission in lines[0], lines
    tail = 'accessibility tools omitted, serving feature tools' if serving else 'no feature tools to serve'
    assert lines[0].rstrip().endswith(tail), lines


def assert_ax_tools_absent(agent, first_id):
    for rid, tool in enumerate(AX_TOOLS, first_id):
        reply = agent.call(rid, tool, {})
        assert reply['error']['message'] == 'Unknown tool', reply


def verify_standalone_without_a11y(fixture, env, root, run):
    """Standalone MCP with a failing accessibility backend."""
    noax = [fixture, '--no-a11y-fixture', '-1', '--no-input', '--no-enable-accessibility', '--no-capture']
    refused = run([*noax, '--mcp'], 1)  # no feature policy: nothing to serve
    assert_no_a11y_log(refused.stderr.splitlines(), serving=False)
    export = root / 'export'
    export.mkdir(mode=0o700)
    (export / 'fixture').write_bytes(b'abc')
    files_policy = root / 'files-policy.json'
    files_policy.write_text(json.dumps({"v": 1, "enabled": ["files-read"],
                                        "read_roots": [{"id": "export", "path": str(export)}]}))
    files_policy.chmod(0o600)
    with Host([*noax, '--capability-policy', str(files_policy), '--mcp'], env) as agent:
        agent.wait('serving on stdio', agent.err)
        agent.initialize()
        assert [tool['name'] for tool in agent.tools()] == FILES_READ_TOOLS
        roots = agent.call(3, 'metadesk_files_list_roots', {'direction': 'read'})['result']
        assert json.loads(roots['content'][0]['text'])['roots'] == ['export'], roots
        assert_ax_tools_absent(agent, 4)
        agent.p.stdin.close()
        agent.finish(0)
        assert_no_a11y_log(agent.err, serving=True)
    print('PASS: standalone MCP without accessibility serves exactly the file tools; '
          'refuses to start with no feature tool')


def verify_cohost_without_a11y(fixture, env, run, managed, capable, screenshot):
    """Managed co-host (--with-stream) with a failing accessibility backend."""
    noax = [fixture, '--no-a11y-fixture', '-1', *managed]
    refused = run([*noax, '--mcp', '--with-stream'], 1)  # no feature policy
    assert_no_a11y_log(refused.stderr.splitlines(), serving=False)
    if not screenshot:  # the screenshot policy's only tool is unavailable here
        refused = run([*noax, *capable, '--mcp', '--with-stream'], 1)
        assert_no_a11y_log(refused.stderr.splitlines(), serving=False)
        return
    with Host([*noax, *capable, '--mcp', '--with-stream'], env) as combined:
        combined.wait('co-host serving on stdio', combined.err)
        combined.initialize()
        names = [tool['name'] for tool in combined.tools()]
        assert names == ['metadesk_screenshot', 'metadesk_screenshot_get', 'metadesk_capability_cancel'], names
        combined.wait('stream worker published frame 2', combined.err)
        verify_screenshot(combined.call)
        assert_ax_tools_absent(combined, 900)

        combined.p.stdin.close()
        combined.finish(0)
        assert_no_a11y_log(combined.err, serving=True)
    print('PASS: managed co-host without accessibility serves screenshot from the stream worker; '
          'refuses to start with no feature tool')


def main():
    host, fixture, crypto = map(os.path.abspath, sys.argv[1:4])
    screenshot = '--screenshot' in sys.argv[4:]
    base = '/private/tmp' if sys.platform == 'darwin' else '/tmp'
    with tempfile.TemporaryDirectory(prefix='md-cohost-', dir=base) as tmp:
        root = Path(tmp).resolve()
        home = root / 'home'
        home.mkdir(mode=0o700)
        runtime = root / 'runtime'
        runtime.mkdir(mode=0o700)
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(('MD_', 'XDG_', 'NOSTR_', 'GNOSTR_')) and
               k not in ('DBUS_SESSION_BUS_ADDRESS', 'DISPLAY', 'WAYLAND_DISPLAY')}
        env.update(HOME=str(home), XDG_CONFIG_HOME=str(home/'config'),
                   XDG_RUNTIME_DIR=str(runtime), XDG_SESSION_ID='md-cohost-fixture',
                   MD_TEST_INSTANCE_LOCK_DIR=str(root),
                   XDG_STATE_HOME=str(home/'state'),
                   NOSTR_SIGNER_SOCK=str(root/'signer.sock'),
                   DBUS_SESSION_BUS_ADDRESS='unix:path='+str(root/'no-bus'))
        policy = root/'policy.json'
        policy.write_text('{"v":1,"enabled":["screenshot"]}')
        policy.chmod(0o600)

        def run(args, code, child_env=env):
            p = subprocess.run(args, env=child_env, text=True, input='', capture_output=True, timeout=20)
            assert p.returncode == code, (args, p.returncode, p.stdout, p.stderr)
            return p

        local = ['--no-input', '--no-enable-accessibility']
        run([host, '--with-stream'], 1)
        run([host, '--with-stream', '--mcp', '--mcp-http'], 1)
        run([host, '--mcp', '--managed'], 78)
        standalone = [fixture, '--cohost-fixture', '-1', *local, '--no-capture']
        with Host([*standalone, '--mcp'], env) as agent:
            agent.initialize()
            agent.p.stdin.close()
            agent.finish(0)
            assert not any('listening on' in line for line in agent.out + agent.err)
        verify_standalone_without_a11y(fixture, env, root, run)

        public = root / 'public'
        public.mkdir(mode=0o755)
        public.chmod(0o755)
        alias = root / 'alias'
        alias.symlink_to(runtime, target_is_directory=True)
        (runtime / 'nested').mkdir(mode=0o700)
        for invalid in ('relative', public, alias, alias / 'nested'):
            refused = run([*standalone, '--capability-policy', str(policy), '--mcp'], 1,
                          dict(env, MD_TEST_INSTANCE_LOCK_DIR=str(invalid)))
            assert 'cannot acquire a private capability host lock' in refused.stderr, refused.stderr

        relay = Relay()
        signer = PrivateUnixServer(env['NOSTR_SIGNER_SOCK'], Signer)
        signer.crypto, signer.role = crypto, 'host'
        servers = [relay, signer]
        threads = [threading.Thread(target=s.serve_forever, daemon=True) for s in servers]
        for thread in threads:
            thread.start()
        try:
            run([host, 'account', 'add', 'nip5f', HOST_PK, 'Co-host fixture'], 0)
            run([host, 'account', 'bind-role', 'host', 'nip5f', HOST_PK], 0)
            managed = [*local, '--managed', '--port', free_port(), '--bind', '127.0.0.1',
                       '--relay', f'ws://127.0.0.1:{relay.server_address[1]}',
                       '--management-socket', str(root/'host.sock')]
            capable = ['--capability-policy', str(policy)]
            for failure in ('eof', 'mcp', 'capture'):
                read_fd, write_fd = os.pipe()
                try:
                    args = [fixture, '--cohost-fixture', str(read_fd), *managed, *capable,
                            '--mcp', '--with-stream']
                    with Host(args, env, (read_fd,)) as combined:
                        combined.wait('co-host serving on stdio', combined.err)
                        combined.initialize()  # no viewer has requested admission
                        names = {tool['name'] for tool in combined.tools()}
                        assert ('metadesk_screenshot' in names) == screenshot, names
                        if screenshot and failure == 'eof':
                            combined.wait('stream worker published frame 2', combined.err)
                            verify_screenshot(combined.call)
                            print('PASS: co-host stdio screenshot contains the stream worker frame')
                        refused = run([*standalone, *capable, '--mcp'], 1)
                        assert 'another capability-enabled host' in refused.stderr, refused.stderr
                        run([*standalone, '--mcp'], 0)  # policy-free hosts do not take the lock
                        if failure == 'capture':
                            os.write(write_fd, b'x')
                        elif failure == 'mcp':
                            try:
                                combined.p.stdin.write('x' * (1024 * 1024))
                                combined.p.stdin.flush()
                            except BrokenPipeError:
                                pass  # the host reached its framing limit
                        else:
                            combined.p.stdin.close()
                        combined.finish(0 if failure == 'eof' else 1)
                        assert all(json.loads(line)['jsonrpc'] == '2.0' for line in combined.out)
                        log = ''.join(combined.err)
                        assert log.count('locally armed without prompting') == 1, log
                        assert log.count('capture stopped') == 1, log
                        assert log.index('state=stopping') < log.index('capture stopped') < log.index('capture destroyed'), log
                        assert ('capture failed permanently' in log) == (failure == 'capture'), log
                finally:
                    os.close(read_fd)
                    os.close(write_fd)
            verify_cohost_without_a11y(fixture, env, run, managed, capable, screenshot)
            # Reclaim after a crash without removing the file or guessing PIDs.
            with Host([*standalone, *capable, '--mcp'], env) as agent:
                agent.initialize()
                agent.p.kill()
                agent.finish(-signal.SIGKILL)
            run([*standalone, *capable, '--mcp'], 0)

            def management(method, **params):
                with socket.socket(socket.AF_UNIX) as conn:
                    conn.settimeout(5)
                    conn.connect(str(root/'host.sock'))
                    conn.sendall((json.dumps(dict(v=1, method=method, **params)) + '\n').encode())
                    with conn.makefile() as reply:
                        data = json.loads(reply.readline())
                assert data['ok'], data
                return data

            event = sign(crypto, env, grants('v1:agent') +
                         [["metadesk-features", CLIENT_PK, "v1:screenshot"]], int(time.time()),
                         feature_writer=True)
            with relay.lock:
                relay.events = {event['id']: event}
            http_port = free_port()

            def request(nonce, method='GET', body=None):
                auth = dict(kind=27235, pubkey=CLIENT_PK, created_at=int(time.time()), content="",
                            tags=[["u", f"http://localhost:{http_port}/mcp"], ["method", method],
                                  ["test-nonce", nonce]])
                if body is not None:
                    auth["tags"].append(["payload", hashlib.sha256(body.encode()).hexdigest()])
                signed = subprocess.run([crypto, 'client'], env=env, text=True, timeout=5,
                                        input=json.dumps(dict(method="sign_event", params=dict(event=auth))),
                                        capture_output=True, check=True)
                header = "Nostr " + base64.b64encode(signed.stdout.strip().encode()).decode()
                c = http.client.HTTPConnection('127.0.0.1', int(http_port), timeout=5)
                try:
                    c.request(method, '/mcp', body, {'Authorization': header, 'Content-Type': 'application/json'})
                    return c, c.getresponse()
                except BaseException:
                    c.close()
                    raise
            with Host([fixture, '--cohost-fixture', '-1', *managed, *capable,
                       '--with-stream', '--mcp-http', http_port,
                       '--mcp-http-bind', '127.0.0.1', '--mcp-allow-host-list'], env) as combined:
                combined.wait('co-host serving on HTTP', combined.err)
                combined.wait('host allowlist loaded', combined.err)
                with relay.lock:
                    subscriptions = [f for peer in relay.peers for filters in peer.subs.copy().values()
                                     for f in filters if 'metadesk-allowlist' in f.get('#d', [])]
                assert len(subscriptions) == 1, subscriptions
                conn = http.client.HTTPConnection('127.0.0.1', int(http_port), timeout=5)
                try:
                    conn.request('GET', '/healthz')
                    assert conn.getresponse().status == 200
                finally:
                    conn.close()
                def rpc(nonce, msg, expected):
                    c, response = request(nonce, 'POST', json.dumps(msg))
                    try:
                        assert response.status == expected, response.status
                        return response.read()
                    finally:
                        c.close()

                rpc('initialize', dict(jsonrpc="2.0", id=1, method="initialize",
                    params={"protocolVersion": "2024-11-05", "capabilities": {},
                            "clientInfo": {"name": "fixture", "version": "1"}}), 200)
                rpc('initialized', dict(jsonrpc="2.0", method="notifications/initialized"), 202)
                tools = json.loads(rpc('list', dict(jsonrpc="2.0", id=2, method="tools/list"), 200))
                names = {tool['name'] for tool in tools['result']['tools']}
                assert ('metadesk_screenshot' in names) == screenshot, names
                if screenshot:
                    combined.wait('stream worker published frame 2', combined.out)
                    verify_screenshot(lambda rid, name, args: json.loads(
                        rpc(f'screenshot-{rid}', tool_call(rid, name, args), 200)))
                    print('PASS: co-host NIP-98 screenshot contains the stream worker frame')

                # Headless `metadesk-host access features|stop` against this live host.
                def access(*args, code=0):
                    p = run([host, 'access', '--socket', str(root/'host.sock'), *args], code)
                    return {row['feature']: row for row in json.loads(p.stdout)} if code == 0 else p

                rows = access('features')
                assert set(rows) == {'screenshot', 'audio-live', 'audio-record', 'files-read',
                                     'files-write', 'shell'}, rows
                assert rows['screenshot']['armed'] == screenshot, rows
                assert rows['screenshot']['state'] == ('ready' if screenshot else 'disabled'), rows
                assert all(row['operations'] == [] for row in rows.values()), rows
                refused = access('stop', 'screenshot', '424242', code=1)
                assert 'not_found' in refused.stderr and not refused.stdout, refused
                assert 'invalid' in access('stop', 'not-a-feature', code=1).stderr
                access('stop', code=2)
                access('features', 'extra', code=2)
                assert 'endpoint unavailable' in run([host, 'access', '--socket', str(root/'absent.sock'),
                                                      'features'], 1).stderr
                rows = access('stop', 'screenshot')
                assert rows['screenshot']['state'] == 'disabled' and not rows['screenshot']['armed'], rows
                assert access('features')['screenshot']['state'] == 'disabled'
                if screenshot:
                    stopped = json.loads(rpc('screenshot-stopped',
                                             tool_call(90, 'metadesk_screenshot', {}), 200))
                    assert 'error' in stopped or stopped['result'].get('isError'), stopped
                print('PASS: access features/stop CLI lists, refuses unknown IDs and disarms the live host')

                stream_conn, stream = request('before-revoke')
                try:
                    assert stream.status == 200, stream.status
                    access = management('access.list')
                    management('access.revoke_local', peer=CLIENT_PK,
                               generation=access['generation'], revision=access['revision'])
                    # Local revoke must wake the existing SSE stream without a
                    # new relay winner, not merely reject the next POST.
                    assert len(stream.read()) < 4096
                    denied_conn, denied = request('after-revoke')
                    try:
                        assert denied.status == 401, denied.status
                    finally:
                        denied_conn.close()
                finally:
                    stream_conn.close()
                combined.p.send_signal(signal.SIGTERM)
                combined.finish(0)
        finally:
            for server in servers:
                server.shutdown()
                server.server_close()
            for thread in threads:
                thread.join()
    print('PASS: managed co-host starts before viewer, shares one ACL, keeps stdio clean, '
          'drains on EOF and both failure orders, and excludes another capability-enabled host')


if __name__ == '__main__':
    main()
