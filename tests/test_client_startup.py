#!/usr/bin/env python3
"""metadesk-client process contracts without a TTY or display (md-rk4, md-33e).

1. stdout is a pipe: progress lines arrive while the client runs, not at exit.
2. GUI mode with only a headless SDL driver fails closed (exit 1) before it
   connects; it never degrades to an invisible window or decode-only.
3. Direct TCP without a host identity is refused before opening a socket.
4. --send-file / --receive-file usage errors and local refusals exit with
   their documented codes before connecting, and a scripted transfer stopped
   before its session starts exits 7, not 0.

Every wait reads the client's pipe; deadlines only bound failure.
"""
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
sys.dont_write_bytecode = True
from test_access_cli import HOST_NPUB
from account_startup_fixture import Relay, Peer


def env_for(home):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("NOSTR_", "GNOSTR_", "MD_", "SDL_"))
           and k not in ("DBUS_SESSION_BUS_ADDRESS", "WAYLAND_DISPLAY", "DISPLAY", "XDG_RUNTIME_DIR")}
    env.update(HOME=home, XDG_CONFIG_HOME=os.path.join(home, ".config"),
               DBUS_SESSION_BUS_ADDRESS="unix:path=" + os.path.join(home, "no-bus"))
    return env


class PendingSessionPeer(Peer):
    def dispatch(self, msg):
        super().dispatch(msg)
        if msg[0] == "EVENT" and msg[1]["kind"] == 1059:
            self.server.request_published.set()


def pending_shutdown(client, env, extra=(), code=0, diagnostic=None):
    relay = Relay()
    relay.RequestHandlerClass = PendingSessionPeer
    relay.request_published = threading.Event()
    thread = threading.Thread(target=relay.serve_forever, daemon=True)
    thread.start()
    process = subprocess.Popen([client, "--host", "127.0.0.1", "--npub", HOST_NPUB,
                                "--relay", f"ws://127.0.0.1:{relay.server_address[1]}",
                                "--timeout", "180000", "--no-display", *extra],
                               env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        assert relay.request_published.wait(20), "pending request never published"
        start = time.monotonic()
        process.terminate()
        out, err = process.communicate(timeout=5)
        assert process.returncode == code, (process.returncode, out, err)
        assert "client: done. decoded 0 frames" in out, (out, err)
        assert diagnostic is None or diagnostic in err, (out, err)
        assert time.monotonic() - start < 5
        mode = f" with {extra[0]}" if extra else ""
        print(f"PASS: SIGTERM during pending session{mode} exits {code} in <5s")
    finally:
        if process.poll() is None:
            process.kill()
            process.communicate()
        relay.shutdown()
        relay.server_close()
        thread.join()


def file_transfer_cli(client, env, home, listener, port):
    """--send-file / --receive-file usage errors and local refusals exit with
    their documented codes before any connection; nothing is overwritten."""
    existing = os.path.join(home, "existing.bin")
    with open(existing, "wb") as f:
        f.write(b"keep")
    fresh = os.path.join(home, "fresh.bin")
    base = [client, "--host", "127.0.0.1", "--port", port, "--npub", HOST_NPUB, "--timeout", "5000"]
    for args, code, diagnostic in (
        (["--send-file", existing], 1, "--send-file LOCAL and --to ROOT_ID[/NAME] go together"),
        (["--to", "drop"], 1, "--send-file LOCAL and --to ROOT_ID[/NAME] go together"),
        (["--send-file", existing, "--to", "drop", "--receive-file", "export/a", "--save-as", fresh], 1,
         "not both"),
        (["--receive-file", "export", "--save-as", fresh], 1, "needs ROOT_ID/PATH"),
        (["--receive-file", "export/a.bin"], 1, "--receive-file ROOT_ID/PATH and --save-as LOCAL go together"),
        (["--send-file", existing, "--send-file", existing, "--to", "drop"], 1, "unknown or incomplete option"),
        (["--receive-file", "export/a.bin", "--save-as", existing], 3,
         '"existing.bin" already exists. metadesk never overwrites files'),
        (["--send-file", home, "--to", "drop"], 6, "at most 64 MiB"),
        (["--send-file", os.path.join(home, "missing.bin"), "--to", "drop"], 6, "at most 64 MiB"),
    ):
        r = subprocess.run(base + args, env=env, capture_output=True, text=True, timeout=10)
        assert r.returncode == code and diagnostic in r.stderr, (args, r.returncode, r.stdout, r.stderr)
        assert "signer ready" not in r.stdout and "connecting" not in r.stdout, r
        if code == 3:
            assert '"existing (1).bin"' in r.stderr, r.stderr
        try:
            listener.accept()[0].close()
            raise AssertionError(f"file CLI connected despite {args}")
        except BlockingIOError:
            pass
    with open(existing, "rb") as f:
        assert f.read() == b"keep"
    assert not os.path.exists(fresh)
    print("PASS: file CLI usage errors (1), existing --save-as (3) and unreadable upload (6) "
          "exit before connecting")
    return fresh


def main():
    client = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory(prefix="md-client-startup-") as tmp, \
            socket.socket() as listener:
        home = os.path.realpath(tmp)
        os.chmod(home, 0o700)
        # Private, empty config root: direct-IP mode restores no account.
        config = "Library/Application Support" if sys.platform == "darwin" else ".config"
        os.makedirs(os.path.join(home, config), mode=0o700)
        env = env_for(home)
        listener.bind(("127.0.0.1", 0))
        listener.listen(4)
        listener.setblocking(False)
        port = str(listener.getsockname()[1])

        # GUI mode with a headless driver: refused before any connection.
        for driver in ("dummy", "offscreen"):
            r = subprocess.run([client, "--host", "127.0.0.1", "--npub", HOST_NPUB,
                                "--port", port, "--timeout", "5000"],
                               env=dict(env, SDL_VIDEODRIVER=driver), capture_output=True,
                               text=True, timeout=30)
            assert r.returncode == 1, (driver, r.returncode, r.stdout, r.stderr)
            assert "no usable display for the GUI client" in r.stderr, r.stderr
            # Either SDL lacks the driver, or it was selected and refused.
            assert (f"SDL video driver '{driver}' has no visible output" in r.stderr
                    or "SDL_Init failed" in r.stderr), r.stderr
            assert "decode-only mode" not in r.stderr and "connecting to" not in r.stdout, r
            try:
                listener.accept()[0].close()
                raise AssertionError(f"GUI client with {driver} connected despite no display")
            except BlockingIOError:
                pass
            print(f"PASS: GUI mode with SDL_VIDEODRIVER={driver} fails closed before connecting")

        for endpoint in (["127.0.0.1"], ["--host", "127.0.0.1"]):
            r = subprocess.run([client, *endpoint, "--port", port, "--no-display"],
                               env=env, capture_output=True, text=True, timeout=10)
            assert r.returncode == 1 and "--npub host identity required" in r.stderr, r
            try:
                listener.accept()[0].close()
                raise AssertionError("identity-free client opened TCP")
            except BlockingIOError:
                pass
        print("PASS: named and positional direct endpoints require host identity before TCP")
        for args, diagnostic in (
            (["--managed", "alice@127.0.0.1"], "no relays configured"),
            (["--pin", "f" * 64, HOST_NPUB], "host key does not match the pin"),
            (["alice@127.0.0.1"], "NIP-05 refused an unsafe destination"),
        ):
            result = subprocess.run([client, "--no-display", *args], env=env,
                                    capture_output=True, text=True, timeout=10)
            assert result.returncode == 1 and diagnostic in result.stderr, result
            assert "signer ready" not in result.stdout, result
        print("PASS: managed no-relay, pin mismatch and unsafe NIP-05 fail before signaling")
        for secret, options in (
            ("NSeC1fixture-secret", ["--npub", "alice@127.0.0.1"]),
            ("nCRYPTsec1fixture-secret", ["--npub", "alice@127.0.0.1", "--host"]),
            ("nostr:NSEC1fixture-secret", ["--npub"]),
        ):
            result = subprocess.run([client, "--no-display", *options, secret], env=env,
                                    capture_output=True, text=True, timeout=10)
            assert result.returncode == 1 and "secret keys are not valid host" in result.stderr, result
            assert not result.stdout and secret not in result.stderr and "NIP-05" not in result.stderr, result
        print("PASS: secret-like host arguments refused without echo or lookup")
        fresh = file_transfer_cli(client, env, home, listener, port)
        pending_shutdown(client, env)
        pending_shutdown(client, env, ("--receive-file", "export/a.bin", "--save-as", fresh), 7,
                         "stopped before the session started (exit 7)")
        assert not os.path.exists(fresh)


if __name__ == "__main__":
    main()
