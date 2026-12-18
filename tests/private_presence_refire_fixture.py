#!/usr/bin/env python3
"""Loopback REQ/EOSE recovery and end-to-end private presence wire inspection."""
import json
import os
import queue
import selectors
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
from contextlib import contextmanager
from pathlib import Path

from account_startup_fixture import Peer, matches
from host_announcement_fixture import call


class PresenceRelayPeer(Peer):
    def dispatch(self, msg):
        if msg[0] == 'REQ':
            super().dispatch(msg)
            if any(21059 in f['kinds'] for f in msg[2:]):
                self.server.requests.put((self, msg[1], msg[2:]))
            return
        if msg[0] == 'AUTH':
            self.identified = True
            event = msg[1]
            ok = (event['kind'] == 22242 and ['challenge', 'presence-fixture'] in event['tags']
                  and ['relay', self.server.url] in event['tags'])
            self.server.auths.put(ok)
            self.send(['OK', event['id'], ok, '' if ok else 'invalid: AUTH'])
            return
        if msg[0] == 'EVENT' and msg[1]['kind'] == 21059:
            event = msg[1]
            with self.server.lock:
                self.server.presence.append((event, getattr(self, 'identified', False)))
                self.send(['OK', event['id'], True, ''])
                # Ephemeral: not in the history dictionary. The actual
                # filter, including an SDK recovery since, gates live delivery.
                for peer in list(self.server.peers):
                    for sid, filters in peer.subs.items():
                        if any(matches(event, f) for f in filters):
                            peer.send(['EVENT', sid, event])
            return
        if msg[0] == 'EVENT':
            self.identified = True
        super().dispatch(msg)


@contextmanager
def fixture():
    with socketserver.ThreadingTCPServer(('127.0.0.1', 0), PresenceRelayPeer) as relay:
        relay.daemon_threads = True
        relay.lock = threading.RLock()
        relay.peers, relay.events = set(), {}
        relay.reqs = relay.oks = relay.eoses = 0
        relay.requests, relay.auths = queue.Queue(), queue.Queue()
        relay.presence = []
        relay.url = f'ws://127.0.0.1:{relay.server_address[1]}'
        thread = threading.Thread(target=relay.serve_forever)
        thread.start()
        try:
            yield relay
        finally:
            relay.shutdown()
            thread.join()


@contextmanager
def program(argv, **kwargs):
    with subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0,
                          **kwargs) as proc, selectors.DefaultSelector() as ready:
        ready.register(proc.stdout, selectors.EVENT_READ)

        def line(expected, timeout=20):
            assert ready.select(timeout=timeout), f'no fixture barrier: {expected}'
            assert (actual := proc.stdout.readline().strip()) == expected, (expected, actual)

        def command(value):
            proc.stdin.write(value)
            proc.stdin.flush()

        try:
            yield line, command, proc
            assert proc.wait(timeout=10) == 0
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=10)


def refire(binary, mode):
    with fixture() as relay, program([binary, '--refire', relay.url]) as (line, command, _):
        peer, sid, initial = relay.requests.get(timeout=15)
        line(b'EOSE')
        assert len(initial) == 1 and set(initial[0]) == {'#p', 'kinds'}, initial
        assert initial[0]['kinds'] == [21059] and len(initial[0]['#p']) == 1, initial
        command(b'd')
        line(b'DELIVERED')  # establish a live EVENT before the recovery boundary
        if mode == 'reconnect':
            peer.request.shutdown(socket.SHUT_RDWR)
        else:
            peer.send(['CLOSED', sid, 'auth-required: fixture'])
            peer.send(['AUTH', 'presence-fixture'])
            assert relay.auths.get(timeout=10), 'fixture AUTH failed'
        _, _, again = relay.requests.get(timeout=20)
        line(b'EOSE')
        assert {k: v for k, v in again[0].items() if k != 'since'} == initial[0], again
        command(b'f')
        line(b'DELIVERED')
        print(f'{mode}: fresh two-day-backdated query reached the post-EOSE subscription')
        command(b'\n')


def end_to_end(binary, disjoint=False):
    with tempfile.TemporaryDirectory(prefix='p51-', dir='/tmp') as tmp, fixture() as relay, fixture() as alternate:
        root = Path(tmp).resolve()
        host, client, remote = (root / s for s in ('h', 'c', 'r'))
        for dest in (host, client, remote):
            dest.mkdir(mode=0o700)
        sock = root / 'host.sock'
        env = dict(os.environ, HOME=str(root), XDG_STATE_HOME=str(root / 'state'))
        argv = [binary, '--end-to-end', relay.url, str(host), str(client), str(sock), str(remote)]
        if disjoint:
            argv.append(alternate.url)
        with program(argv, env=env) as (line, command, _):
            line(b'HIDDEN', timeout=30)
            snapshot = call(sock, 'management.snapshot')
            h = snapshot['host']
            assert h['private_presence_enabled'] is False
            assert not relay.presence, relay.presence
            # The only presence REQ so far belongs to the eligible client.
            _, _, filters = relay.requests.get(timeout=5)
            client_key = filters[0]['#p'][0]
            assert relay.requests.empty()
            enabled = call(sock, 'host.set_discovery', generation=snapshot['generation'],
                           discovery_revision=h['private_presence_revision'], private_presence_enabled=True)
            assert enabled['ok'] and enabled['host']['private_presence_enabled'] is True, enabled
            _, _, filters = relay.requests.get(timeout=5)
            assert set(filters[0]) == {'kinds', '#p'} and filters[0]['kinds'] == [21059]
            host_key = filters[0]['#p'][0]
            assert client_key != host_key
            command(b'g')
            line(b'OBSERVED', timeout=25)
            command(b'x')
        events = relay.presence
        # Two quiet refusals, one authorized check, one reply. The hidden
        # refreshes and the possibly-interactive signer add no traffic.
        assert [e['tags'] for e, _ in events] == [[['p', host_key]]] * 3 + [[['p', client_key]]], events
        assert len({e['pubkey'] for e, _ in events}) == 4
        for event, identified in events:
            assert set(event) == {'id', 'sig', 'pubkey', 'kind', 'created_at', 'tags', 'content'}, event
            assert event['pubkey'] not in (host_key, client_key)
            assert 'presence_query' not in event['content'] and 'available_to_request' not in event['content']
        # The first two sends were fixture injectors. Both production sends
        # used a connection with no account EVENT or AUTH.
        assert not any(identified for _, identified in events[2:])
        assert not any(e['kind'] in (1059, 21059) for e in relay.events.values())
        if disjoint:
            # The advertised inbox accepted the query but had no recipient
            # REQ. A positive relay OK must not prevent compatibility routing.
            assert len(alternate.presence) == 1, alternate.presence
            assert not alternate.presence[0][1]
            assert alternate.presence[0][0] == events[2][0], (alternate.presence, events)
            assert alternate.requests.empty()


if __name__ == '__main__':
    if len(sys.argv) > 2 and sys.argv[2] == '--disjoint':
        end_to_end(sys.argv[1], disjoint=True)
    else:
        refire(sys.argv[1], 'reconnect')
        refire(sys.argv[1], 'AUTH recovery')
        end_to_end(sys.argv[1])
