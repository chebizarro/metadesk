#!/usr/bin/env python3
"""Local relay/management test. A second EVENT, not a sleep, completes refresh."""
import json
import os
import queue
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import ExitStack
from pathlib import Path
from account_startup_fixture import Peer, Relay


class AnnouncementPeer(Peer):
    def dispatch(self, msg):
        if msg[0] == 'REQ':
            self.server.filters.put(msg[2:])
        if msg[0] == 'AUTH':
            auth = msg[1]
            self.authenticated = (auth['kind'] == 22242 and ['relay', self.server.url] in auth['tags'] and
                                  ['challenge', self.server.challenge] in auth['tags'])
            self.server.auths.put(auth)
            self.send(['OK', auth['id'], self.authenticated, '' if self.authenticated else 'invalid: AUTH'])
            return
        if msg[0] != 'EVENT':
            return super().dispatch(msg)
        relay = self.server
        if relay.challenge and not getattr(self, 'authenticated', False):
            relay.before_auth.put(msg[1])
            self.send(['OK', msg[1]['id'], False, 'auth-required: fixture requires AUTH'])
            self.send(['AUTH', relay.challenge])
            return
        relay.publications.put((time.monotonic(), msg[1]))
        if relay.reject:
            self.send(['OK', msg[1]['id'], False, 'blocked: fixture rejection'])
        else:
            super().dispatch(msg)


class AnnouncementRelay(Relay):
    def __init__(self, nips, reject=False, challenge=None):
        socketserver.ThreadingTCPServer.__init__(self, ('127.0.0.1', 0), AnnouncementPeer)
        self.lock = threading.RLock()
        self.peers, self.events = set(), {}
        self.reqs = self.oks = self.eoses = 0
        self.supported_nips = nips
        self.reject = reject
        self.challenge = challenge
        self.auths = queue.Queue()
        self.before_auth = queue.Queue()
        self.publications = queue.Queue()
        self.filters = queue.Queue()
        self.connection_watchdog = 100
        self.url = f'ws://127.0.0.1:{self.server_address[1]}'


def call(path, method, **fields):
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(5)
        sock.connect(str(path))
        sock.sendall(json.dumps(dict(v=1, method=method, **fields)).encode() + b'\n')
        with sock.makefile('rb') as frames:
            return json.loads(frames.readline())


def set_enabled(path, snapshot, enabled):
    return call(path, 'host.set_discovery', generation=snapshot['generation'],
                discovery_revision=snapshot['host']['discovery_revision'],
                public_announcement_enabled=enabled)


def test(binary):
    with tempfile.TemporaryDirectory(prefix='p52-', dir='/tmp') as tmp, ExitStack() as cleanup:
        root = Path(tmp).resolve()
        path = root / 'host.sock'
        accounts = root / 'accounts'
        accounts.mkdir(mode=0o700)
        env = dict(os.environ, HOME=str(root), XDG_STATE_HOME=str(root / 'state'))
        # Put the NIP-40-off relay first so a positive ACK cannot mask an
        # erroneous send to it. Use a separate eligible relay that rejects.
        off, rejected, ok = [cleanup.enter_context(r) for r in
            (AnnouncementRelay([1, 11]), AnnouncementRelay([1, 11, 40], True),
             AnnouncementRelay([1, 11, 40, 42], challenge='announcement-fixture'))]
        for relay in (off, rejected, ok):
            threading.Thread(target=relay.serve_forever, daemon=True).start()
            cleanup.callback(relay.shutdown)
        with subprocess.Popen([binary, str(accounts), str(path), off.url, rejected.url, ok.url],
                              env=env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as host:
            try:
                for line in host.stdout:
                    if line.startswith('READY '):
                        _, kind, author = line.split()
                        break
                else:
                    raise AssertionError('host did not become ready')
                with socket.socket(socket.AF_UNIX) as sub:
                    sub.settimeout(8)
                    sub.connect(str(path))
                    sub.sendall(b'{"v":1,"method":"management.subscribe"}\n')
                    with sub.makefile('rb') as updates:
                        default = json.loads(updates.readline())
                        assert default['host']['public_announcement_enabled'] is False, default
                        assert default['host']['public_announcement_status'] == 'off', default
                        assert all(r.eoses and r.publications.empty() for r in (off, rejected, ok))
                        enabled = set_enabled(path, default, True)
                        assert enabled['ok'] and enabled['host']['public_announcement_enabled'], enabled
                        assert not set_enabled(path, default, False)['ok'], 'stale settings edit accepted'
                        first_at, first = ok.publications.get(timeout=8)
                        auth = ok.auths.get(timeout=8)
                        assert auth['pubkey'] == author
                        assert ok.before_auth.get(timeout=8) == first, 'AUTH must retry the exact announcement'
                        assert rejected.publications.get(timeout=8)[1] == first
                        assert off.publications.empty(), 'published without advertised NIP-40'
                        while True:
                            published = json.loads(updates.readline())
                            if published['host']['public_announcement_status'] == 'published':
                                break
                        second_at, second = ok.publications.get(timeout=70)
                        assert rejected.publications.get(timeout=8)[1] == second
                        for ev in (first, second):
                            assert ev['kind'] == int(kind) and ev['pubkey'] == author, ev
                            assert json.loads(ev['content']) == {'v': 1}, ev
                            assert ev['tags'] == [['d', 'metadesk-host-presence'],
                                                  ['expiration', str(ev['created_at'] + 180)]], ev
                        assert second['id'] != first['id'], second
                        assert 59 <= second_at - first_at < 65, (first_at, second_at)
                        assert second['created_at'] > first['created_at']
                        assert off.publications.empty(), 'refreshed without advertised NIP-40'
                        persisted = root / 'state' / 'metadesk' / 'host-settings' / author / 'public-announcement'
                        scratch = persisted.with_name('store.tmp')
                        scratch.mkdir()  # Fail atomic replacement before rename.
                        failed = set_enabled(path, published, False)
                        assert not failed['ok'] and failed['error'] == 'settings_write_failed', failed
                        assert failed['host']['public_announcement_status'] == 'off_unsaved', failed
                        assert not failed['host']['public_announcement_enabled'], failed
                        assert json.loads(persisted.read_text()) is True
                        scratch.rmdir()
                        disabled = set_enabled(path, failed, False)
                        assert disabled['ok'] and not disabled['host']['public_announcement_enabled'], disabled
                        assert disabled['host']['public_announcement_status'] == 'off', disabled
                        assert json.loads(persisted.read_text()) is False
                host.stdin.write('b\n')
                host.stdin.flush()
                assert host.wait(timeout=20) == 0
                assert all(r.publications.empty() and r.auths.empty() for r in (off, rejected, ok))
                for relay in (off, rejected, ok):
                    filters = [f for frame in list(relay.filters.queue) for f in frame if f.get('kinds') == [int(kind)]]
                    assert len(filters) == 2, filters
                    assert filters[0].get('authors') is None and filters[1]['authors'] == [author], filters
                    for f in filters:
                        assert f['#d'] == ['metadesk-host-presence'] and f['limit'] == 64, f
                        assert f['until'] - f['since'] == 210, f
            finally:
                if host.poll() is None:
                    host.kill()
                    host.wait(timeout=5)


if __name__ == '__main__':
    test(sys.argv[1])
