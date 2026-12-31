#!/usr/bin/env python3
"""md-ky28: the real viewer keeps live audio and a terminal open on a busy stream.

The host is the real host main() (test_host_binding --stream-fixture): changing
content offered at 60 fps and a synthetic audio source feeding the real encoder,
writer lane, audio service and PTY. The viewer runs the real metadesk-client
main loop (viewer_stream_fixture), which presses "Unmute host audio" and
"Open terminal" itself. SDL's dummy video driver with simulated
vsync paces its renders as a display does, without a window, and SDL's dummy
audio driver plays out in real time without a sound. Private NIP-17 relay and
NIP-5F signers, loopback TCP only. The terminal runs a private script, not the
account's login shell.

Before md-ky28 the viewer handled one packet per render and fell behind this
stream: its RTT climbed and the host's write-stall watchdog dropped the session
within seconds. Pass: for HOLD_S seconds after both features start there is no
reconnect and no disconnect on either side, audio is still playing, the
terminal is still open, the host's measured RTT stays small and keys typed into
the terminal echo promptly (md-z9jj). The viewer counts video packets on the
wire to check that the host delivers close to the source rate (md-rdn7).

Invoked by meson with HOST_BINDING VIEWER_FIXTURE CRYPTO.
"""
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
sys.dont_write_bytecode = True
from account_startup_fixture import Relay, PrivateUnixServer
from test_access_cli import Signer, HOST_PK, CLIENT_PK, HOST_NPUB
from test_client_startup import env_for
from direct_ip_session import Process

HOLD_S = 45
RTT_LIMIT_MS = 250
ECHO_P95_LIMIT_MS = 250
SOURCE_FPS = 60
VIDEO_FPS_TOLERANCE = 5
VIEWER_FAILURES = ("client: session closed", "client: connection lost", "reconnecting in",
                   "fixture: audio stopped", "fixture: terminal closed", "fixture: echo lost")
HOST_FAILURES = ("disconnected (sent", "reason=session_end")


def signed_allowlist(crypto, env):
    items = [["p", CLIENT_PK], ["metadesk-caps", CLIENT_PK, "v1:video"],
             ["metadesk-features", CLIENT_PK, "v1:audio-live,shell"]]
    encrypted = subprocess.run([crypto, "host"], input=json.dumps(
        {"method": "nip44_encrypt", "params": {"peer_pub": HOST_PK, "plaintext": json.dumps(items)}}),
        env=env, capture_output=True, text=True, timeout=15, check=True)
    event = {"kind": 30000, "pubkey": HOST_PK, "created_at": int(time.time()),
             "tags": [["d", "metadesk-allowlist"], ["metadesk-acl", "features-v1"]],
             "content": json.loads(encrypted.stdout)}
    signed = subprocess.run([crypto, "host"], input=json.dumps(
        {"method": "sign_event", "params": {"event": event}}),
        env=env, capture_output=True, text=True, timeout=15, check=True)
    return json.loads(signed.stdout)


def discovery_history(crypto, env, url):
    history = subprocess.run([crypto, "host", "--history"], env=env, capture_output=True,
                             text=True, timeout=15, check=True)
    events = [json.loads(line) for line in history.stdout.splitlines()]
    assert len(events) == 24
    for role, author in (("client", CLIENT_PK), ("host", HOST_PK)):
        for kind, key in ((10002, "r"), (10050, "relay")):
            event = dict(kind=kind, pubkey=author, created_at=int(time.time()),
                         tags=[[key, url]], content="")
            signed = subprocess.run([crypto, role], env=env, capture_output=True, text=True,
                timeout=15, check=True, input=json.dumps(dict(method="sign_event", params=dict(event=event))))
            events.append(json.loads(signed.stdout))
    return events


def first_failure(proc, markers):
    return next((line for line in proc.lines if any(m in line for m in markers)), None)


def run(binding, viewer, crypto, *, case=None):
    hold = HOLD_S if case is None else 13
    cache_mode = os.environ.get("MD_PERF_RELAY_CACHE") if case else None
    assert cache_mode in (None, "cold", "warm")
    metal = bool(case and sys.platform == "darwin" and os.environ.get("MD_PERF_METAL") == "1")
    with tempfile.TemporaryDirectory(prefix="md-ky28-") as tmp:
        root = Path(tmp).resolve()
        config = "Library/Application Support" if sys.platform == "darwin" else ".config"
        (root / config).mkdir(mode=0o700, parents=True)
        (root / ".config").mkdir(mode=0o700, exist_ok=True)
        env = dict(env_for(str(root)), XDG_STATE_HOME=str(root / "state"))
        if sys.platform != "darwin":
            # Keep other Linux runtime files private as well.
            (root / "run").mkdir(mode=0o700)
            env["XDG_RUNTIME_DIR"] = str(root / "run")
        # Keep the correctness guard independent of benchmark controls.
        for key in ("MD_PERF_REPORT", "MD_STREAM_FIXTURE_SIZE", "MD_STREAM_FIXTURE_STATIC"):
            env.pop(key, None)
        host_env = dict(env, MD_TEST_INSTANCE_LOCK_DIR=str(root))
        if case:
            size, static = case
            host_env.update(MD_STREAM_FIXTURE_SIZE=size, MD_PERF_REPORT=str(root / "host.json"))
            if static:
                host_env["MD_STREAM_FIXTURE_STATIC"] = "1"
        shell = root / "terminal.sh"
        shell.write_text("#!/bin/sh\ni=0\nwhile :; do i=$((i+1)); echo \"fixture terminal line $i\"; "
                         "sleep 0.2; done\n")
        shell.chmod(0o700)
        policy = root / "policy.json"
        policy.write_text(json.dumps({
            "v": 1, "enabled": ["audio-live", "shell"],
            "audio_source": "system" if sys.platform == "darwin" else "default",
            "shell_executable": str(shell), "shell_cwd": str(root)}))
        policy.chmod(0o600)

        relay = Relay()
        url = f"ws://127.0.0.1:{relay.server_address[1]}"
        event = signed_allowlist(crypto, env)
        relay.events[event["id"]] = event
        if cache_mode:
            relay.events.update((ev["id"], ev) for ev in discovery_history(crypto, env, url))
        initial_events = dict(relay.events)
        signers = [PrivateUnixServer(str(root / (role + ".sock")), Signer) for role in ("host", "client")]
        rpc_samples = {"host": [], "client": []}
        audit_delay = int(os.environ.get("MD_PERF_HOST_AUDIT_DELAY_MS", "0")) / 1000 if case else 0
        for server, role in zip(signers, ("host", "client")):
            server.crypto, server.role = crypto, role
            server.persistent = os.environ.get("MD_PERF_SIGNER", "persistent") != "spawn" or not case
            if case:
                def observe_start(rpc, role=role):
                    rpc["_fixture_started_ns"] = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
                    event = (rpc.get("params") or {}).get("event", {})
                    if audit_delay and role == "host" and ["t", "metadesk-session-log"] in event.get("tags", []):
                        time.sleep(audit_delay)  # Controlled signer service latency, not test synchronization.

                def observe_result(rpc, value, role=role):
                    params = rpc.get("params") or {}
                    event = params.get("event", {})
                    audit = None
                    if ["t", "metadesk-session-log"] in event.get("tags", []):
                        audit = json.loads(event["content"])["event"]
                    rpc_samples[role].append(dict(method=rpc["method"], kind=event.get("kind"),
                        audit=audit, start_ns=rpc["_fixture_started_ns"], end_ns=time.clock_gettime_ns(time.CLOCK_MONOTONIC)))

                server.observe_start, server.observe_result = observe_start, observe_result
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = str(probe.getsockname()[1])
        servers = [relay, *signers]
        threads = [threading.Thread(target=s.serve_forever) for s in servers]
        for thread in threads:
            thread.start()
        children = []
        try:
            viewer_env = dict(env, SDL_VIDEODRIVER="dummy", SDL_RENDER_VSYNC="1",
                              SDL_AUDIODRIVER="dummy")
            if case:
                viewer_env["MD_PERF_REPORT"] = str(root / "viewer.json")
                if metal:
                    viewer_env.update(SDL_VIDEODRIVER="cocoa", SDL_RENDER_DRIVER="metal",
                                      SDL_RENDER_VSYNC="0")
                for option in ("MD_PERF_UNPOOLED_VIDEO", "MD_PERF_TRACE_AV_HOLD"):
                    if os.environ.get(option) == "1":
                        viewer_env[option] = "1"
            viewer_args = [viewer, "--host", "127.0.0.1", "--port", port, "--npub", HOST_NPUB,
                              "--relay", url, "--timeout", "10000",
                              "--socket-signer", str(root / "client.sock"),
                              "--feature", "audio-live", "--feature", "shell"]
            if cache_mode == "warm":
                seed_env = dict(viewer_env)
                seed_env.pop("MD_PERF_REPORT")
                seed = Process(viewer_args + ["--no-display"], seed_env)
                try:
                    seed.wait("session DM acknowledged")
                finally:
                    seed.stop()
                assert seed.p.returncode == 0, seed.lines
                assert list((root / "state" / "metadesk" / "relay-discovery").glob("[0-9a-f]" * 64))
                with relay.lock:
                    relay.events = dict(initial_events)
                rpc_samples["client"].clear()
            host = Process([binding, "--stream-fixture", "--attended",
                            "--management-socket", str(root / "management.sock"),
                            "--bind", "127.0.0.1", "--port", port, "--no-input",
                            "--no-enable-accessibility", "--relay", url,
                            "--socket-signer", str(root / "host.sock"),
                            "--capability-policy", str(policy)], host_env)
            children.append(host)
            host.wait("nostr bridge ready, waiting for session requests")
            client = Process(viewer_args, viewer_env)
            children.append(client)
            if metal:
                client.wait("render: SDL renderer 'metal' (accelerated)")
            client.wait("client: receiving stream")
            host.wait("host: streaming to client #1")
            client.wait("fixture: audio playing")
            client.wait("fixture: terminal open")
            host.wait("host[pty]: open")
            print("PASS: the viewer unmuted host audio and opened a terminal on a video stream")

            if case:
                client.wait(f"client: decoded frame size {size}")
            # Cache A/B measures setup only; the default benchmark and the
            # correctness guard below still exercise steady-state delivery.
            rates, rtts, p95 = [], [], None
            if not cache_mode:
                started = time.monotonic()
                def failed():
                    return (first_failure(client, VIEWER_FAILURES) or first_failure(host, HOST_FAILURES) or
                            client.p.poll() is not None or host.p.poll() is not None)
                with client.changed:
                    client.changed.wait_for(failed, timeout=hold)
                held = time.monotonic() - started
                assert host.p.poll() is None and client.p.poll() is None, (host.lines, client.lines)
                assert not first_failure(client, VIEWER_FAILURES), first_failure(client, VIEWER_FAILURES)
                assert not first_failure(host, HOST_FAILURES), first_failure(host, HOST_FAILURES)
                assert held >= hold - 1, held
                rtts = [int(m.group(1)) for line in host.lines
                        for m in [re.search(r"\brtt=(\d+)ms", line)] if m]
                assert len(rtts) >= hold // 5 - 1, rtts
                assert max(rtts[-(hold // 5):]) < RTT_LIMIT_MS, rtts
                print(f"PASS: {held:.0f} s with live audio and a terminal: no reconnect, no disconnect, "
                      f"host RTT {min(rtts)}-{max(rtts)} ms")
                rates = [float(m.group(1)) for line in client.lines
                         for m in [re.search(r"fixture: delivered video ([0-9.]+) fps", line)] if m]
                assert len(rates) == 1 or (case and not rates), f"missing or repeated stream FPS sample: {rates}"
                if rates:
                    print(f"Delivered video: {rates[0]:.2f} fps (source: {SOURCE_FPS} fps)")
                if not case:
                    assert abs(rates[0] - SOURCE_FPS) <= VIDEO_FPS_TOLERANCE, rates[0]
                echoes = sorted(float(m.group(1)) for line in client.lines
                                for m in [re.search(r"fixture: echo ([0-9.]+) ms", line)] if m)
                assert len(echoes) >= hold, echoes
                p50, p95 = echoes[len(echoes) // 2], echoes[(len(echoes) * 95 + 99) // 100 - 1]
                print(f"keystroke-to-echo over {len(echoes)} keys: median {p50:.1f} ms, "
                      f"p95 {p95:.1f} ms, max {echoes[-1]:.1f} ms")
                assert p95 < ECHO_P95_LIMIT_MS, echoes
                print(f"PASS: typed keys echo within {ECHO_P95_LIMIT_MS} ms (p95)")
        finally:
            for child in reversed(children):
                child.stop()
            for server in servers:
                server.shutdown()
                server.server_close()
            for thread in threads:
                thread.join(timeout=5)
                assert not thread.is_alive()
            for name, child in zip(("host", "viewer"), children):
                print(f"--- {name} ---\n{''.join(child.lines[-80:])}")

        if case:
            reports = {role: json.loads((root / f"{role}.json").read_text())
                       for role in ("host", "viewer")}
            assert host.p.returncode == client.p.returncode == 0, (host.p.returncode, client.p.returncode)
            assert reports["host"]["stages"]["video_send"]["count"]
            assert reports["viewer"]["stages"]["first_frame"]["count"]
            if not cache_mode:
                assert reports["viewer"]["stages"]["capture_to_present"]["count"]
            return dict(reports, signer_mode="persistent" if signers[0].persistent else "spawn",
                        signer_rpc=rpc_samples, relay_cache=cache_mode, wire_fps=rates[0] if rates else None,
                        rtt_max_ms=max(rtts) if rtts else None, terminal_echo_p95_ms=p95)


if __name__ == "__main__":
    run(*map(os.path.abspath, sys.argv[1:4]))
