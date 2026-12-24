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
            presence = any(21059 in f['kinds'] for f in msg[2:])
            if presence:
                self.server.requests.put((self, msg[1], msg[2:]))
                if self.server.manual_eose is not None:
                    assert self.server.manual_eose.wait(15), 'no manual check barrier'
            super().dispatch(msg)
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
                # subscription filter gates live delivery.
                for peer in list(self.server.peers):
                    for sid, filters in peer.subs.items():
                        if any(matches(event, f) for f in filters):
                            peer.send(['EVENT', sid, event])
                if self.server.presence_events is not None:
                    self.server.presence_events.put(event)
            return
        if msg[0] == 'EVENT':
            self.identified = True
        super().dispatch(msg)


@contextmanager
def fixture(presence_events=None):
    with socketserver.ThreadingTCPServer(('127.0.0.1', 0), PresenceRelayPeer) as relay:
        relay.daemon_threads = True
        relay.lock = threading.RLock()
        relay.peers, relay.events = set(), {}
        relay.reqs = relay.oks = relay.eoses = 0
        relay.requests, relay.auths = queue.Queue(), queue.Queue()
        relay.presence = []
        relay.presence_events = presence_events
        relay.manual_eose = None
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
        recovered_peer, _, again = relay.requests.get(timeout=20)
        line(b'EOSE')
        assert (recovered_peer is peer) == (mode != 'reconnect')
        assert again == initial, (initial, again)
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
            assert relay.requests.empty(), 'possibly interactive signer subscribed automatically'
            assert [e['tags'] for e, _ in relay.presence] == [[['p', host_key]]] * 3 + [[['p', client_key]]]
            command(b'r')
            line(b'RESTARTED')
            _, _, filters = relay.requests.get(timeout=5)
            assert filters[0]['#p'] == [host_key]
            relay.manual_eose = threading.Event()
            command(b'm')
            line(b'REQUESTED')
            _, _, filters = relay.requests.get(timeout=5)
            assert len(relay.presence) == 4, 'manual query sent before EOSE'
            relay.manual_eose.set()
            assert set(filters[0]) == {'#p', 'kinds'} and filters[0]['kinds'] == [21059]
            remote_key = filters[0]['#p'][0]
            assert remote_key not in (client_key, host_key)
            line(b'CANCELLED')
            command(b'a')
            line(b'MANUAL OBSERVED')
            assert relay.requests.empty()
            command(b'x')
        events = relay.presence
        # Two quiet refusals, the unchanged automatic pair, and exactly one
        # manual query/reply pair (no query to the second saved host).
        assert [e['tags'] for e, _ in events] == (
            [[['p', host_key]]] * 3 + [[['p', client_key]], [['p', host_key]], [['p', remote_key]]]
        ), events
        assert len({e['pubkey'] for e, _ in events}) == 6
        for event, identified in events:
            assert set(event) == {'id', 'sig', 'pubkey', 'kind', 'created_at', 'tags', 'content'}, event
            assert event['pubkey'] not in (host_key, client_key, remote_key)
            assert 'presence_query' not in event['content'] and 'available_to_request' not in event['content']
        # The first two sends were fixture injectors. Production sends
        # used a connection with no account EVENT or AUTH.
        assert not any(identified for _, identified in events[2:])
        assert not any(e['kind'] in (1059, 21059) for e in relay.events.values())
        if disjoint:
            # The advertised inbox accepted the query but had no recipient
            # REQ. A positive relay OK must not prevent compatibility routing.
            assert len(alternate.presence) == 2, alternate.presence
            assert not any(identified for _, identified in alternate.presence)
            assert [e for e, _ in alternate.presence] == [events[2][0], events[4][0]], (alternate.presence, events)
            assert alternate.requests.empty()


def overlap(binary, mode):
    events = queue.Queue()
    with tempfile.TemporaryDirectory(prefix='presence-overlap-', dir='/tmp') as tmp, fixture(events) as relay:
        root = Path(tmp).resolve()
        host_dir = root / 'host'
        host_dir.mkdir(mode=0o700)
        sock = root / 'host.sock'
        env = dict(os.environ, HOME=str(root), XDG_STATE_HOME=str(root / 'state'),
                   XDG_CONFIG_HOME=str(root / 'config'), XDG_CACHE_HOME=str(root / 'cache'))
        with program([binary, relay.url, str(host_dir), str(sock), mode], env=env) as (line, command, _):
            line(b'HOST READY')
            snapshot = call(sock, 'management.snapshot')
            host = snapshot['host']
            enabled = call(sock, 'host.set_discovery', generation=snapshot['generation'],
                           discovery_revision=host['private_presence_revision'], private_presence_enabled=True)
            assert enabled['ok'] and enabled['host']['private_presence_enabled'], enabled
            _, _, filters = relay.requests.get(timeout=5)
            host_key, = filters[0]['#p']
            assert filters == [{'kinds': [21059], '#p': [host_key]}], filters
            before = call(sock, 'management.snapshot')
            command(b'g')
            line(b'EXACT: 0 decrypts, 0 queued')
            result = (b'FULL: 32 offer decrypts before fresh query' if mode == 'full'
                      else b'QUIET: 2 offer decrypts, 2 wrong-type decrypts')
            line(result)
            assert call(sock, 'management.snapshot') == before
            sent = 21 if mode == 'full' else 6
            for _ in range(sent):
                event = events.get(timeout=5)
                assert [tag for tag in event['tags'] if tag[0] == 'p'] == [['p', host_key]], event
            assert events.empty(), 'stray wrap elicited a reply'
            command(b'q')
            reply = events.get(timeout=5)
            assert len(reply['tags']) == 1 and reply['tags'][0][0] == 'p' and reply['tags'][0][1] != host_key, reply
            command(b'x')
        assert events.empty(), 'unexpected extra presence publication'
        print(f'EXACT: 0 decrypts, 0 queued; {result.decode()}; fresh query answered')


if __name__ == '__main__':
    if len(sys.argv) == 4 and sys.argv[2] == '--overlap':
        overlap(sys.argv[1], sys.argv[3])
    elif len(sys.argv) > 2 and sys.argv[2] == '--disjoint':
        end_to_end(sys.argv[1], disjoint=True)
    else:
        refire(sys.argv[1], 'reconnect')
        refire(sys.argv[1], 'AUTH recovery')
        end_to_end(sys.argv[1])
