#!/usr/bin/env python3
"""Windows mcp-proxy --key-file privacy (md-72z1.37).

The CRT reports a file's owner bits as group/other too, so the POSIX mode
check refused every key file. Windows uses the owner-only DACL rule of
--mcp-token-file: accepted only when the file and its directory are owned by
the current user with no grant to another SID."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HOST = sys.argv[1]
CLIENT_PREFIX = 'c6047f9441ed'  # pubkey of the test key 2
REFUSED = 'key file must be a current-user-owned regular file'


def current_sid():
    out = subprocess.check_output(['whoami', '/user', '/fo', 'csv', '/nh'], text=True)
    return out.strip().split(',')[-1].strip('"')


def icacls(path, *args):
    subprocess.run(['icacls', str(path), *args], check=True, capture_output=True, text=True)


def proxy(key):
    # Stdin EOF ends the proxy before any request; port 9 is never contacted.
    done = subprocess.run([HOST, 'mcp-proxy', '--key-file', str(key), '--no-sse',
                           'http://127.0.0.1:9/mcp'], input='', capture_output=True,
                          text=True, timeout=30)
    return done.returncode, done.stderr


def main():
    sid = '*' + current_sid()
    with tempfile.TemporaryDirectory(prefix='md-keyfile-', dir=os.getcwd()) as tmp:
        root = Path(tmp)
        private = root / 'private'
        private.mkdir()
        icacls(private, '/inheritance:r', '/grant:r', f'{sid}:(OI)(CI)F')
        icacls(private, '/setowner', sid)
        key = private / 'agent.key'
        key.write_text(f'{2:064x}\n')
        icacls(key, '/setowner', sid)

        code, err = proxy(key)
        assert code == 0 and f'signing as {CLIENT_PREFIX}' in err and REFUSED not in err, (code, err)
        print('PASS: owner-only key file in a private directory is accepted')

        icacls(key, '/grant', '*S-1-1-0:R')  # Everyone
        code, err = proxy(key)
        assert code == 1 and REFUSED in err and 'signing as' not in err, (code, err)
        print('PASS: a key file readable by another SID is refused')

        shared = root / 'shared.key'  # inherits the temp directory's grants
        shared.write_text(f'{2:064x}\n')
        code, err = proxy(shared)
        assert code == 1 and REFUSED in err, (code, err)
        print('PASS: a key file outside a private directory is refused')


if __name__ == '__main__':
    main()
