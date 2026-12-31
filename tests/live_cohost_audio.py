#!/usr/bin/env python3
"""Opt-in: first native audio clip after a screenshot on a fresh macOS co-host."""
import base64
import itertools
import io
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time
import wave

sys.dont_write_bytecode = True
from test_cohost import HOST_PK, Host, PrivateUnixServer, Relay, Signer, free_port


def main():
    if os.environ.get("MD_TEST_LIVE_COHOST_AUDIO") != "1":
        print("SKIP: set MD_TEST_LIVE_COHOST_AUDIO=1 in a Screen Recording-authorized session")
        return 77
    host, crypto = map(os.path.abspath, sys.argv[1:3])
    # The private signer/management Unix sockets need short paths; keep the
    # actual host HOME under the test's working directory.
    with tempfile.TemporaryDirectory(prefix="md-audio-", dir="/private/tmp") as sockdir, \
            tempfile.TemporaryDirectory(prefix=".md-audio-home-", dir=os.getcwd()) as home:
        root = Path(sockdir)
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("MD_", "NOSTR_", "GNOSTR_", "XDG_"))}
        env.update(HOME=home, XDG_CONFIG_HOME=str(Path(home) / "config"),
                   XDG_STATE_HOME=str(Path(home) / "state"), XDG_RUNTIME_DIR=sockdir,
                   NOSTR_SIGNER_SOCK=str(root / "signer.sock"),
                   MD_TEST_INSTANCE_LOCK_DIR=str(root.resolve()))
        policy = Path(home) / "policy.json"
        features = ["screenshot", "audio-record"]
        policy.write_text(json.dumps(dict(v=1, enabled=features, stdio=features,
                                          audio_source="system")))
        policy.chmod(0o600)
        relay = Relay()
        signer = PrivateUnixServer(env["NOSTR_SIGNER_SOCK"], Signer)
        signer.crypto, signer.role = crypto, "host"
        servers = [relay, signer]
        threads = [threading.Thread(target=s.serve_forever) for s in servers]
        for thread in threads:
            thread.start()
        try:
            for args in (["add", "nip5f", HOST_PK, "Audio fixture"],
                         ["bind-role", "host", "nip5f", HOST_PK]):
                subprocess.run([host, "account", *args], env=env, check=True, timeout=10)
            args = [host, "--managed", "--with-stream", "--mcp", "--no-input",
                    "--no-enable-accessibility", "--bind", "127.0.0.1", "--port", free_port(),
                    "--relay", f"ws://127.0.0.1:{relay.server_address[1]}",
                    "--management-socket", str(root / "host.sock"),
                    "--capability-policy", str(policy), "--capture-max-size", "1280x720"]
            with Host(args, env) as agent:
                agent.wait("co-host serving on stdio", agent.err)
                agent.initialize()
                names = {tool["name"] for tool in agent.tools()}
                assert {"metadesk_screenshot", "metadesk_audio_record"} <= names, (names, agent.err)
                ids = itertools.count(3)

                def call(tool, args):
                    rid = next(ids)
                    reply = agent.call(rid, tool, args)
                    # Do not retain or print screenshot pixels or recorded PCM.
                    with agent.changed:
                        agent.out[:] = [line for line in agent.out if json.loads(line).get("id") != rid]
                    assert "error" not in reply, (reply.get("error"), agent.err)
                    result = reply["result"]
                    state = json.loads(result["content"][0]["text"])
                    assert not result.get("isError"), (state, agent.err)
                    return state, result["content"][1:]

                def capture(tool, args):
                    state, _ = call(tool, args)
                    assert state["state"] == "pending", state
                    handle = state["handle"]
                    deadline = time.monotonic() + 5
                    while state["state"] == "pending":
                        assert time.monotonic() < deadline, (state, agent.err)
                        time.sleep(state.get("retry_after_ms", 100) / 1000)
                        state, media = call(tool + "_get", {"handle": handle})
                    assert state["state"] == "ready", (state, agent.err)
                    return media[0]

                assert capture("metadesk_screenshot", {})["mimeType"] == "image/png"
                audio = capture("metadesk_audio_record", {"duration_ms": 2000})
                assert audio["mimeType"] == "audio/wav"
                with wave.open(io.BytesIO(base64.b64decode(audio["data"]))) as wav:
                    assert (wav.getframerate(), wav.getnchannels(), wav.getnframes()) == (48000, 2, 96000)
                agent.p.send_signal(signal.SIGTERM)
                agent.finish(0)
            print("PASS: native screenshot then first 2 s, 48 kHz stereo clip; no viewer")
            return 0
        finally:
            for server in servers:
                server.shutdown()
                server.server_close()
            for thread in threads:
                thread.join()


if __name__ == "__main__":
    sys.exit(main())
