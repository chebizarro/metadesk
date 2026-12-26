#!/usr/bin/env python3
"""Actual Linux host, bearer POST and SSE, on a private AT-SPI session."""
from contextlib import ExitStack
import http.client
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
from test_atspi_late import stop
from test_desktop_access import enabled, key as gsetting, private_bus

TOKEN = "Bearer owned-http-fixture"
GRACE = 2  # seconds of idle grace after the last POST (md-3oxu)


def key(env):
    return gsetting(env, "get")


def run(host, root, stack):
    from gi.repository import Gio, GLib
    env = stack.enter_context(private_bus(root / "bus"))
    if "org.gnome.desktop.interface" not in subprocess.check_output(
            ["gsettings", "list-schemas"], env=env, text=True).splitlines():
        return 77
    assert not enabled(env)
    token = root / "token"
    token.write_text(TOKEN.split()[1] + "\n")
    token.chmod(0o600)
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    host = subprocess.Popen([host, "--mcp-http", str(port), "--mcp-http-bind", "127.0.0.1",
                             "--mcp-token-file", str(token), "--accessibility-grace", str(GRACE),
                             "--no-input"], env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    stack.callback(stop, host)
    for output in host.stdout:
        if "serving on HTTP" in output:
            break
    else:
        raise AssertionError("host exited before HTTP readiness")
    assert not enabled(env)

    watcher = Gio.DBusConnection.new_for_address_sync(env["DBUS_SESSION_BUS_ADDRESS"],
        Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
        None, None)
    stack.callback(watcher.close_sync, None)
    off = GLib.MainLoop()
    transitions = []
    def status(_conn, _sender, _path, _iface, _signal, payload, _user):
        _, values, _ = payload.unpack()
        if "IsEnabled" in values:
            transitions.append(values["IsEnabled"])
        if values.get("IsEnabled") is False:
            off.quit()

    watcher.signal_subscribe("org.a11y.Bus", "org.freedesktop.DBus.Properties", "PropertiesChanged",
        "/org/a11y/bus", "org.a11y.Status", Gio.DBusSignalFlags.NONE, status, None)
    watcher.flush_sync(None)

    def connect():
        return http.client.HTTPConnection("127.0.0.1", port, timeout=6)
    def post(method, params, auth=TOKEN):
        request = dict(jsonrpc="2.0", method=method, params=params)
        if not method.startswith("notifications/"):
            request["id"] = 1
        body = json.dumps(request)
        c = connect()
        c.request("POST", "/mcp", body, {"Authorization": auth, "Content-Type": "application/json"})
        response = c.getresponse()
        data = response.read()
        c.close()
        return response.status, json.loads(data) if response.status == 200 else data
    def open_sse():
        c = connect()
        c.request("GET", "/mcp", headers={"Authorization": TOKEN})
        r = c.getresponse()
        assert r.status == 200
        stack.callback(c.close)
        stack.callback(r.close)
        return c, r
    def close_sse(pair):
        pair[1].close()
        pair[0].close()
    def drain():
        context = off.get_context()
        while context.pending():
            context.iteration(False)
    def await_off(what):
        # The PropertiesChanged signal is the event; the watchdog only bounds it.
        watchdog = GLib.timeout_source_new_seconds(GRACE + 6)
        watchdog.set_callback(lambda *_: (off.quit(), False)[1])
        watchdog.attach(off.get_context())
        try:
            off.run()
        finally:
            watchdog.destroy()
        assert transitions[-1] is False and not enabled(env), what

    c = connect()
    c.request("GET", "/healthz")
    assert c.getresponse().status == 200
    c.close()
    assert post("tools/list", {}, auth="Bearer invalid")[0] == 401 and not enabled(env)
    def windows():
        code, response = post("tools/call", dict(name="metadesk_windows", arguments={}))
        assert code == 200 and "result" in response, response
        return response["result"]["_meta"]["metadesk/desktop_accessibility"]["state"]
    marker = root / "bus/state/metadesk/desktop-access.restore"
    # A burst of POSTs holds one lease: accessibility stays on throughout and
    # toggles exactly once each way, ending when the idle grace passes.
    assert post("initialize", dict(protocolVersion="2024-11-05", capabilities={},
        clientInfo=dict(name="fixture", version="1")))[0] == 200
    assert enabled(env) and marker.exists()
    assert post("notifications/initialized", {})[0] == 202
    for _ in range(8):
        assert windows() == "enabled_by_host" and enabled(env)
        assert key(env) == "true"
    await_off("the idle grace must restore the previous state")
    drain()
    assert transitions == [True, False], transitions
    assert not marker.exists() and key(env) == "false"

    a, b = open_sse(), open_sse()
    assert enabled(env) and windows() == "enabled_by_host"
    close_sse(a)
    assert enabled(env), "overlapping SSE must retain the lease"
    drain()
    assert transitions[-1] is True
    close_sse(b)
    await_off("last EOF and grace must restore without a broadcast")
    assert transitions == [True, False, True, False], transitions

    # SIGTERM during a stream and a POST's grace restores.
    c = open_sse()
    assert windows() == "enabled_by_host" and enabled(env)
    host.send_signal(signal.SIGTERM)
    assert host.wait(timeout=8) == 0 and not enabled(env)
    close_sse(c)
    print("PASS: idle/health/401 untouched, POST burst holds one lease until the idle grace, concurrent SSE, last EOF, shutdown in grace, live tool metadata")
    return 0


if __name__ == "__main__":
    try:
        from gi.repository import Gio  # noqa: F401
    except ImportError:
        sys.exit(77)
    if any(not shutil.which(x) for x in ("gdbus", "gsettings", "dbus-daemon")) or not (
        Path("/usr/share/dbus-1/services/org.a11y.Bus.service").is_file()
    ):
        sys.exit(77)
    with tempfile.TemporaryDirectory(prefix="md-hda-") as tmp, ExitStack() as stack:
        sys.exit(run(str(Path(sys.argv[1]).resolve()), Path(tmp), stack))
