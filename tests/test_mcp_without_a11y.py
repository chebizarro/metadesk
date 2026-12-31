#!/usr/bin/env python3
"""md-72z1.40: the real Linux host's MCP serves its feature tools when AT-SPI
is unavailable. A private session bus with no service directory has neither
org.a11y.Bus nor a registry, so libatspi cannot connect; the live desktop's
bus, display and accessibility settings are never used."""
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
from xml.sax.saxutils import escape

NO_A11Y = 'host[mcp]: accessibility backend unavailable ('
FILES_READ_TOOLS = ['metadesk_files_list_roots', 'metadesk_files_stat', 'metadesk_files_open_read',
                    'metadesk_files_read_status', 'metadesk_files_read', 'metadesk_files_finish_read',
                    'metadesk_files_cancel_read']
AX_TOOLS = ('metadesk_windows', 'metadesk_find', 'metadesk_click')


def private_bus(root):
    config = root / 'bus.conf'
    config.write_text('<busconfig><type>session</type><listen>unix:tmpdir=' + escape(str(root)) +
                      '</listen><auth>EXTERNAL</auth><policy context="default">'
                      '<allow send_destination="*"/><allow receive_sender="*"/><allow own="*"/>'
                      '</policy></busconfig>')
    return subprocess.Popen(['dbus-daemon', '--nofork', '--print-address=1', f'--config-file={config}'],
                            stdout=subprocess.PIPE, text=True, start_new_session=True)


def rpc(rid, method, params=None):
    msg = {'jsonrpc': '2.0', 'method': method}
    if rid is not None:
        msg['id'] = rid
    if params is not None:
        msg['params'] = params
    return json.dumps(msg) + '\n'


def serve(host, env, args):
    """One stdio session. Await each reply before the next request: EOF stops
    the host, which refuses contextual replies still queued at that point."""
    p = subprocess.Popen([host, *args], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, text=True)
    replies = {}

    def send(rid, method, params=None):
        try:
            p.stdin.write(rpc(rid, method, params))
            p.stdin.flush()
        except BrokenPipeError:
            return False
        if rid is None:
            return True
        line = p.stdout.readline()
        if line:
            replies[rid] = json.loads(line)
        return bool(line)

    try:
        if send(1, 'initialize', {'protocolVersion': '2024-11-05', 'capabilities': {},
                                  'clientInfo': {'name': 'no-a11y', 'version': '1'}}):
            send(None, 'notifications/initialized')
            send(2, 'tools/list')
            send(3, 'tools/call', {'name': 'metadesk_files_list_roots', 'arguments': {'direction': 'read'}})
            for i, name in enumerate(AX_TOOLS):
                send(10 + i, 'tools/call', {'name': name, 'arguments': {}})
        p.stdin.close()
        stderr = p.stderr.read()
        return p.wait(timeout=30), stderr, replies
    finally:
        if p.poll() is None:
            p.kill()
        p.stdout.close()
        p.stderr.close()


def assert_log(stderr, serving):
    lines = [line for line in stderr.splitlines() if NO_A11Y in line]
    assert len(lines) == 1, stderr
    assert 'AT-SPI accessibility bus or registry unreachable' in lines[0], lines
    tail = 'accessibility tools omitted, serving feature tools' if serving else 'no feature tools to serve'
    assert lines[0].endswith(tail), lines


def main():
    if not sys.platform.startswith('linux'):
        print('SKIP: AT-SPI is the Linux accessibility backend')
        return 77
    if not shutil.which('dbus-daemon'):
        print('SKIP: dbus-daemon is required for a private session bus')
        return 77
    host = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory(prefix='md-noax-') as tmp:
        root = Path(tmp)
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(('MD_', 'XDG_', 'DBUS_', 'AT_SPI_', 'NOSTR_', 'GNOSTR_')) and
               k not in ('DISPLAY', 'WAYLAND_DISPLAY', 'XAUTHORITY', 'NO_AT_BRIDGE')}
        # A short runtime path keeps the default management socket within sun_path.
        for part in ('home', 'config', 'r'):
            (root / part).mkdir(mode=0o700)
        env.update(HOME=str(root / 'home'), XDG_CONFIG_HOME=str(root / 'config'),
                   XDG_RUNTIME_DIR=str(root / 'r'),
                   # The shipped host must use the private XDG runtime instead.
                   MD_TEST_INSTANCE_LOCK_DIR=str(root / 'nonexistent'))
        export = root / 'export'
        export.mkdir(mode=0o700)
        (export / 'fixture').write_bytes(b'abc')
        policy = root / 'policy.json'
        policy.write_text(json.dumps({'v': 1, 'enabled': ['files-read'],
                                      'read_roots': [{'id': 'export', 'path': str(export)}]}))
        policy.chmod(0o600)
        bus = private_bus(root)
        try:
            # dbus-daemon prints its address once it is accepting connections.
            env['DBUS_SESSION_BUS_ADDRESS'] = bus.stdout.readline().strip()
            assert env['DBUS_SESSION_BUS_ADDRESS'].startswith('unix:'), env['DBUS_SESSION_BUS_ADDRESS']
            local = ['--mcp', '--no-input', '--no-enable-accessibility', '--no-capture']

            code, stderr, replies = serve(host, env, [*local, '--capability-policy', str(policy)])
            assert code == 0, (code, replies, stderr)
            assert_log(stderr, serving=True)
            names = [tool['name'] for tool in replies[2]['result']['tools']]
            assert names == FILES_READ_TOOLS, names
            roots = json.loads(replies[3]['result']['content'][0]['text'])
            assert roots.get('roots') == ['export'], (roots, stderr)
            for i, name in enumerate(AX_TOOLS):
                assert replies[10 + i]['error']['message'] == 'Unknown tool', replies[10 + i]
            print('PASS: real host without AT-SPI serves exactly the file tools and omits accessibility tools')

            code, stderr, replies = serve(host, env, local)
            assert code == 1 and not replies, (code, replies, stderr)
            assert_log(stderr, serving=False)
            print('PASS: real host without AT-SPI or a feature policy refuses to start')
        finally:
            os.killpg(bus.pid, signal.SIGTERM)
            bus.wait(timeout=10)
            bus.stdout.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())
