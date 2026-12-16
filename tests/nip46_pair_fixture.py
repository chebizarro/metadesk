#!/usr/bin/env python3
"""Run test_nip46_pair against the private loopback relay, in a throwaway HOME."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
sys.dont_write_bytecode = True
from account_startup_fixture import Relay

with tempfile.TemporaryDirectory(prefix="md-nip46-pair-") as tmp:
    root = Path(tmp).resolve()
    (root / "accounts").mkdir(mode=0o700)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NOSTR_", "GNOSTR_", "MD_", "XDG_"))}
    env.update(HOME=str(root), DBUS_SESSION_BUS_ADDRESS="unix:path=/nonexistent")
    relay = Relay()
    thread = threading.Thread(target=relay.serve_forever, daemon=True)
    thread.start()
    try:
        url = f"ws://127.0.0.1:{relay.server_address[1]}/"
        result = subprocess.run([sys.argv[1], url, str(root / "accounts")], env=env, timeout=100)
    finally:
        relay.shutdown()
        relay.server_close()
sys.exit(result.returncode)
