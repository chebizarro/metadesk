#!/usr/bin/env python3
"""Real host/client, private relay + throwaway NIP-5F keys, local IPC.
No capture, input, FIPS/routing changes, public relay or saved user credentials.
Every step waits on a host/IPC/session transition, never an elapsed-time success.
"""
import json
import os
from pathlib import Path
import socket
import signal
from contextlib import ExitStack
import subprocess
import sys
import tempfile
import threading
sys.dont_write_bytecode = True
from account_startup_fixture import Relay, PrivateUnixServer
from test_access_cli import Signer, HOST_PK, CLIENT_PK, HOST_NPUB
from direct_ip_session import Process

class Subscription:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(25)
        self.sock.connect(str(path))
        self.sock.sendall(b'{"v":1,"method":"management.subscribe"}\n')
        self.file = self.sock.makefile('rb')
        self.last = None
    def until(self, predicate):
        while True:
            line = self.file.readline(8193)
            assert line and len(line) <= 8192, line
            v = json.loads(line)
            assert v['ok'], v
            if self.last:
                assert v['generation'] == self.last['generation'] and v['revision'] > self.last['revision'], v
            self.last = v
            if predicate(v):
                return v
    def close(self):
        self.file.close()
        self.sock.close()

def main(manager_driver=None):
    desktop_test = sys.argv[-1] == '--desktop-access'
    consent_host = os.path.abspath(sys.argv[5]) if len(sys.argv) > 5 and sys.argv[4] == "--consent" else None
    host, client, crypto = map(os.path.abspath, sys.argv[1:4])
    # Short canonical path fits Darwin's 104-byte sockaddr_un.
    base = '/private/tmp' if sys.platform == 'darwin' else '/tmp'
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(
            prefix='md-w13-e2e-', dir=None if desktop_test else base))).resolve()
        if desktop_test:
            from test_desktop_access import private_bus, enabled
            desktop_env = stack.enter_context(private_bus(root/'bus'))
            if 'org.gnome.desktop.interface' not in subprocess.check_output(
                    ['gsettings', 'list-schemas'], env=desktop_env, text=True).splitlines():
                return 77
            assert not enabled(desktop_env)
        relay = Relay()
        servers, threads, children = [relay], [], []
        sub = None
        try:
            envs = {}
            for role, pk in (('host', HOST_PK), ('client', CLIENT_PK)):
                home = root / role
                home.mkdir(mode=0o700)
                env = {k:v for k,v in os.environ.items() if not k.startswith(('NOSTR_', 'GNOSTR_', 'MD_', 'XDG_'))
                       and k not in ('DBUS_SESSION_BUS_ADDRESS', 'DISPLAY', 'WAYLAND_DISPLAY')}
                env.update(HOME=str(home), XDG_CONFIG_HOME=str(home/'config'), NOSTR_SIGNER_SOCK=str(root/(role+'.sock')),
                           DBUS_SESSION_BUS_ADDRESS='unix:path='+str(root/'no-bus'))
                if desktop_test and role == 'host':
                    for k,v in desktop_env.items():
                        if k.startswith(('DBUS_', 'DCONF_', 'XDG_', 'GSETTINGS_')):
                            env[k] = v
                envs[role] = env
                server = PrivateUnixServer(env['NOSTR_SIGNER_SOCK'], Signer)
                server.crypto, server.role = crypto, role
                servers.append(server)
            for server in servers:
                t = threading.Thread(target=server.serve_forever, daemon=True)
                t.start(); threads.append(t)
            def checked(args, role='host', rc=0):
                p = subprocess.run(args, env=envs[role], capture_output=True, text=True, timeout=25)
                assert p.returncode == rc, (args,p.stdout,p.stderr)
                return p
            for role,pk in (('host',HOST_PK),('client',CLIENT_PK)):
                checked([host,'account','add','nip5f',pk,'Throwaway approval'],role)
                checked([host,'account','bind-role',role,'nip5f',pk],role)
            url = f'ws://127.0.0.1:{relay.server_address[1]}'
            with socket.socket() as sock:
                sock.bind(('127.0.0.1',0)); port = str(sock.getsockname()[1])
            path = root/'control.sock'
            def start_host(attended, consent_ms=None):
                args = [host,'--bind','127.0.0.1','--port',port,'--relay',url,'--no-capture','--no-input',
                        '--management-socket',str(path)] + (['--attended'] if attended else [])
                if consent_ms:
                    args.remove('--no-capture')
                    args += ['--no-nvenc', '--fps', '4', '--capture-consent-timeout-ms', str(consent_ms)]
                    args = [consent_host, '--consent-host-fixture', *args[1:]]
                hp = Process(args,envs['host'], stdin=subprocess.PIPE if consent_ms else None)
                children.append(hp)
                hp.wait('nostr bridge ready, waiting for session requests')
                return hp
            def start_client():
                args = [client,'--host','127.0.0.1','--npub',HOST_NPUB,'--relay',url,'--port',port,
                        '--no-display']
                if not consent_host:
                    args += ['--timeout','15000']
                cp = Process(args,envs['client'])
                children.append(cp); return cp
            def command(area,verb,v=None,id=None,extra=(),rc=0):
                args = [host,area,'--socket',str(path),verb]
                if v: args += [id,v['generation'],str(v['revision'])]
                if manager_driver and v and rc == 0:
                    action = 'kick' if verb == 'kick' else 'deny' if verb == 'deny' else 'remember' if '--remember' in extra else 'approve'
                    p = subprocess.run([*manager_driver,str(path),action,v['generation'],str(v['revision']),id],
                                       capture_output=True,text=True,timeout=25)
                    assert p.returncode == 0, (p.stdout,p.stderr)
                    # The UI driver also prints the shared assertion summary.
                    return next(json.loads(line) for line in p.stdout.splitlines() if line.startswith('{'))
                p = checked(args+list(extra),rc=rc)
                return json.loads(p.stdout)
            if consent_host:
                for budget, approve in ((120000, True), (12000, False), (120000, None)):
                    hp = start_host(True, budget)
                    sub = Subscription(path)
                    cp = start_client()
                    pending = sub.until(lambda v: bool(v['requests']))
                    withheld = None
                    if approve is None:
                        # Deliver the interim EVENT, but withhold its OK across
                        # all attempts. Let the final refusal through normally.
                        def acknowledge(event):
                            nonlocal withheld
                            if withheld is None and event['kind'] == 1059 and any(
                                    tag[:2] == ['p', CLIENT_PK] for tag in event['tags']):
                                withheld = event['id']
                            return event['id'] != withheld
                        relay.acknowledge = acknowledge
                    assert command('requests','approve',pending,pending['requests'][0]['request_id'],['video'])['ok']
                    cp.wait('waiting for approval on the host')
                    assert not any('session accepted' in line for line in cp.lines)
                    if approve is not None:
                        hp.wait('fixture: awaiting synthetic consent')
                    if approve is True:
                        # Model one human taking 30 real seconds; success is
                        # the fixture command and correlated authenticated bind,
                        # not elapsed time or a retry.
                        threading.Event().wait(30)
                        assert hp.p.poll() is None and cp.p.poll() is None, (hp.lines, cp.lines)
                        hp.p.stdin.write('y')
                        hp.p.stdin.flush()
                        try:
                            hp.wait('host: waiting for client...')
                            cp.wait('TLS connected (TLSv1.3)')
                            cp.wait('receiving stream...')
                        except AssertionError as error:
                            raise AssertionError((hp.lines, cp.lines)) from error
                    elif approve is False:
                        hp.wait('local screen sharing approval timed out')
                        cp.wait('local screen sharing approval timed out on the host')
                        assert cp.p.wait(timeout=10) == 1
                    else:
                        hp.wait('relay did not acknowledge the reply')
                        cp.wait('host could not confirm startup signaling')
                        assert withheld and cp.p.wait(timeout=10) == 1
                        assert not any('fixture: awaiting synthetic consent' in line for line in hp.lines)
                    cp.stop()
                    sub.close(); sub = None
                    hp.stop()
                    hp.p.stdin.close()
                print('PASS: 30 s synthetic local consent, signed consent timeout, and signed refusal on lost interim OK')
                return 0
            hp = start_host(True)
            sub = Subscription(path)
            if desktop_test:
                def bind(caps):
                    cp = start_client()
                    pending = sub.until(lambda v: bool(v['requests']))
                    assert command('requests','approve',pending,pending['requests'][0]['request_id'],[caps])['ok']
                    cp.wait('receiving stream...')
                    return cp
                cp = bind('video')
                assert not enabled(desktop_env)
                listed = command('session','list')
                assert listed['host']['desktop_accessibility']['state'] == 'idle'
                assert command('session','kick',listed,listed['session']['session_id'])['ok']
                cp.stop()
                sub.until(lambda v: v['session'] is None)
                cp = bind('agent')
                cp.wait('desktop accessibility: enabled_by_host')
                view = sub.until(lambda v: v['host']['desktop_accessibility']['state'] == 'enabled_by_host')
                assert view['host']['desktop_accessibility']['restart_may_be_needed'] and enabled(desktop_env)
                assert command('session','kick',view,view['session']['session_id'])['ok']
                cp.wait('connection lost')  # Kick closes; policy removal may send session_end.
                cp.stop()
                sub.until(lambda v: not v['requests'] and v['session'] is None and
                          v['host']['desktop_accessibility']['state'] == 'idle')
                assert not enabled(desktop_env)
                cp = bind('agent')
                cp.wait('desktop accessibility: enabled_by_host')
                hp.p.send_signal(signal.SIGTERM)
                assert hp.p.wait(timeout=10) == 0 and not enabled(desktop_env)
                cp.stop()
                sub.close(); sub = None
                hp = start_host(True)
                sub = Subscription(path)
                cp = bind('agent')
                cp.wait('desktop accessibility: enabled_by_host')
                hp.p.kill()
                assert hp.p.wait(timeout=10) == -signal.SIGKILL and enabled(desktop_env)
                cp.stop()
                sub.close(); sub = None
                hp = start_host(True)
                assert not enabled(desktop_env) and path.exists()
                print('PASS: real bound video/agent grants, status over wire and IPC, kick, stop, crash recovery')
                return 0
            sub.until(lambda v: not v['requests'] and v['session'] is None)
            cp = start_client()
            v = sub.until(lambda v: bool(v['requests']))
            q = v['requests'][0]
            listed = command('requests','list')
            assert listed['requests'][0]['request_id'] == q['request_id']
            approved = command('requests','approve',listed,q['request_id'],['video'])
            assert approved['ok']
            cp.wait('TLS connected (TLSv1.3)'); cp.wait('receiving stream...')
            active = sub.until(lambda v: v['session'] is not None and v['session']['session_id'])
            listed = command('session','list'); sid = listed['session']['session_id']
            assert listed['session']['granted'] == 1
            # A stale decision cannot kick a later revision or substitute a row.
            stale = command('requests','deny',v,q['request_id'],rc=1)
            assert stale['error'] == 'conflict'
            assert checked([host,'access','--relay',url,'list']).stdout.strip() == ''
            assert command('session','kick',listed,sid)['ok']
            cp.wait('connection lost'); cp.stop()
            sub.until(lambda v: v['session'] is None)
            print('PASS: attended pinned TLS 1.3 approve-once (video only), request/session list, stale decision, kick, no remembered grant')
            cp = start_client()
            v = sub.until(lambda v: bool(v['requests']))
            assert command('requests','deny',v,v['requests'][0]['request_id'])['ok']
            cp.p.wait(timeout=20)
            assert cp.p.returncode == 1 and any('host refused session' in line for line in cp.lines), cp.lines
            sub.until(lambda v: not v['requests'])
            print('PASS: attended deny delivered as authenticated correlated refusal')
            cp = start_client()
            v = sub.until(lambda v: bool(v['requests']))
            assert command('requests','approve',v,v['requests'][0]['request_id'],['video','--remember'])['ok']
            cp.wait('TLS connected (TLSv1.3)'); cp.wait('receiving stream...')
            sub.until(lambda v: v['session'] is not None and v['session']['session_id'])
            listed = command('session','list')
            def ipc(command):
                with socket.socket(socket.AF_UNIX) as connection:
                    connection.settimeout(10); connection.connect(str(path))
                    connection.sendall((json.dumps(command)+'\n').encode())
                    with connection.makefile('rb') as stream:
                        return json.loads(stream.readline(8193))
            policy = ipc({'v':1,'method':'access.list'})
            assert policy['ok'] and policy['policy_available'] and policy['clients'][0]['caps']=='video', policy
            stale_policy = ipc({'v':1,'method':'access.set','generation':listed['generation'],
                                'revision':listed['revision'],'policy_version':policy['policy_version']+1,
                                'peer':CLIENT_PK,'caps':1})
            assert not stale_policy['ok'] and stale_policy['error']=='conflict', stale_policy
            assert checked([host,'access','--relay',url,'list']).stdout.strip() == CLIENT_PK+'\tvideo'
            with relay.lock:
                policies = [e for e in relay.events.values() if e['kind']==30000]
                public_tags = [['d', 'metadesk-allowlist'], ['metadesk-acl', 'features-v1']]
                assert policies and all(e['tags'] == public_tags and e['content'] for e in policies)
            assert command('session','kick',listed,listed['session']['session_id'])['ok']
            cp.wait('connection lost'); cp.stop()
            sub.until(lambda v: v['session'] is None)
            # All five exact permissions survive the real fenced IPC/publish/read path.
            def set_caps(bits, version):
                current = command('session','list')
                return ipc({'v':1,'method':'access.set','generation':current['generation'],
                            'revision':current['revision'],'policy_version':version,
                            'peer':CLIENT_PK,'caps':bits})
            assert set_caps(31, policy['policy_version'])['ok']
            all_caps = ipc({'v':1,'method':'access.list'})
            assert all_caps['clients'][0]['caps']=='video,agent,input,monitor,clipboard', all_caps
            assert all_caps['policy_version'] != policy['policy_version']
            stale = set_caps(1, policy['policy_version'])
            assert not stale['ok'] and stale['error']=='conflict', stale
            unknown = set_caps(32, all_caps['policy_version'])
            assert not unknown['ok'] and unknown['error']=='invalid', unknown
            assert set_caps(1, all_caps['policy_version'])['ok']
            print('PASS: fenced access.set preserves all five exact caps and refuses stale/unknown mutations')
            sub.close(); sub = None
            hp.stop()
            assert not path.exists(), 'host leaked control socket'
            # A fresh allowlist-only host restores private policy and auto-admits.
            hp = start_host(False)
            cp = start_client(); cp.wait('TLS connected (TLSv1.3)'); cp.wait('receiving stream...')
            listed = command('session','list'); assert listed['session']['granted']==1
            assert command('session','kick',listed,listed['session']['session_id'])['ok']
            cp.wait('connection lost'); cp.stop()
            print('PASS: remember acknowledged, private-only persisted grant, fresh-host auto-admission, list then kick')
            if manager_driver:
                cp = start_client(); cp.wait('receiving stream...')
                p = subprocess.run([*manager_driver,str(path),'set'],capture_output=True,text=True,timeout=25)
                assert p.returncode == 0, (p.stdout,p.stderr)
                cp.wait('connection lost'); cp.stop()
                assert checked([host,'access','--relay',url,'list']).stdout.strip() == CLIENT_PK+'\tvideo,agent'
                print('PASS: manager exact grant edit acknowledged and existing session ended')
                cp = start_client(); cp.wait('receiving stream...')
                p = subprocess.run([*manager_driver,str(path),'revoke'],capture_output=True,text=True,timeout=25)
                assert p.returncode == 0, (p.stdout,p.stderr)
                cp.wait('connection lost'); cp.stop()
                assert checked([host,'access','--relay',url,'list']).stdout.strip() == ''
                print('PASS: manager private-policy revoke acknowledged, active session disconnected, remembered grant removed')
        finally:
            if sub: sub.close()
            for p in reversed(children): p.stop()
            for s in servers: s.shutdown(); s.server_close()
            for t in threads: t.join(timeout=10); assert not t.is_alive()
    print('Cleanup: host/client/signers/relay reaped, private accounts and sockets removed; no desktop or routing touched')

if __name__ == '__main__':
    sys.exit(main())
