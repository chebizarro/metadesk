#!/usr/bin/env python3
"""Opt-in P5.1 prerequisite: kind 21059 must not acquire since on reissue.

This is expected to fail on the current nostrc pin. Run it manually against
that pin or a proposed replacement, not as an inverted default-suite gate.
"""
import json
import queue
import selectors
import socket
import socketserver
import subprocess
import sys
import threading

from account_startup_fixture import Peer


class PresenceRelayPeer(Peer):
    def dispatch(self, msg):
        if msg[0] == 'REQ':
            self.server.requests.put((self, msg[1], msg[2:]))
        if msg[0] == 'AUTH':
            event = msg[1]
            ok = (event['kind'] == 22242 and ['challenge', 'presence-fixture'] in event['tags']
                  and ['relay', self.server.url] in event['tags'])
            self.server.auths.put(ok)
            self.send(['OK', event['id'], ok, '' if ok else 'invalid: AUTH'])
            return
        super().dispatch(msg)


def refire(binary, mode):
    with socketserver.ThreadingTCPServer(('127.0.0.1', 0), PresenceRelayPeer) as relay:
        relay.daemon_threads = True
        relay.lock = threading.RLock()
        relay.peers, relay.events = set(), {}
        relay.reqs = relay.oks = relay.eoses = 0
        relay.requests, relay.auths = queue.Queue(), queue.Queue()
        relay.url = f'ws://127.0.0.1:{relay.server_address[1]}'
        thread = threading.Thread(target=relay.serve_forever)
        thread.start()
        try:
            with subprocess.Popen([binary, '--refire', relay.url], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE) as proc, selectors.DefaultSelector() as ready:
                try:
                    ready.register(proc.stdout, selectors.EVENT_READ)
                    peer, sid, initial = relay.requests.get(timeout=15)
                    assert ready.select(timeout=5) and proc.stdout.readline() == b'EOSE\n'
                    if mode == 'reconnect':
                        peer.request.shutdown(socket.SHUT_RDWR)
                    else:
                        peer.send(['CLOSED', sid, 'auth-required: fixture'])
                        peer.send(['AUTH', 'presence-fixture'])
                        assert relay.auths.get(timeout=10), 'fixture AUTH failed'
                    _, _, again = relay.requests.get(timeout=20)
                    assert ready.select(timeout=5) and proc.stdout.readline() == b'EOSE\n'
                    assert len(initial) == 1 and set(initial[0]) == {'#p', 'kinds'}, initial
                    assert initial[0]['kinds'] == [21059] and len(initial[0]['#p']) == 1, initial
                    print(f'{mode}: initial={json.dumps(initial)} reissued={json.dumps(again)}', flush=True)
                    return again == initial
                finally:
                    if proc.poll() is None:
                        proc.stdin.write(b'\n')
                        proc.stdin.flush()
                    try:
                        assert proc.wait(timeout=8) == 0
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        raise
        finally:
            relay.shutdown()
            thread.join()


if __name__ == '__main__':
    outcomes = {mode: refire(sys.argv[1], mode) for mode in ('reconnect', 'AUTH recovery')}
    for mode, ok in outcomes.items():
        if not ok:
            print(f'FAIL {mode}: kind-21059 filter changed on reissue', file=sys.stderr)
    sys.exit(0 if all(outcomes.values()) else 1)
