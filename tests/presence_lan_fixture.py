#!/usr/bin/env python3
"""Inspect the production bridge's ephemeral traffic and client disk state."""
import json
import os
import sys
import tempfile
from pathlib import Path

from private_presence_refire_fixture import fixture, program


def disk_state(root):
    return {p.relative_to(root): (p.stat().st_mtime_ns, p.read_bytes())
            for p in root.rglob('*') if p.is_file()}


with tempfile.TemporaryDirectory(prefix='presence-lan-', dir=Path.cwd()) as tmp, fixture() as relay:
    host, client = Path(tmp) / 'host', Path(tmp) / 'client'
    host.mkdir(mode=0o700)
    client.mkdir(mode=0o700)
    env = dict(os.environ, HOME=tmp, XDG_STATE_HOME=str(Path(tmp) / 'state'))
    with program([sys.argv[1], relay.url, str(host), str(client)], env=env) as (line, command, _):
        line(b'READY')
        # The host and automatic client both have an established presence subscription.
        requests = [relay.requests.get(timeout=5) for _ in range(2)]
        assert requests[0][2][0]['#p'] != requests[1][2][0]['#p']
        before = disk_state(client)
        assert before and not relay.presence
        command(b'g')
        line(b'OBSERVED')
        assert disk_state(client) == before, 'presence observation changed the saved address book'
        with relay.lock:
            events = [event for event, _ in relay.presence]
        assert len(events) == 2 and all(e['kind'] == 21059 for e in events), events
        assert all('fips_node' not in json.dumps(e) for e in events)
        command(b'x')
    assert disk_state(client) == before, 'teardown persisted private presence state'
