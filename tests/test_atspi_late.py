#!/usr/bin/env python3
"""An MCP snapshot populated before GTK registers must discover the new app."""
import ast
from contextlib import ExitStack
import json
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
from test_desktop_access import bus_call, enabled, line, private_bus

WINDOW = "Metadesk late registry fixture"
GTK_FIXTURE = """
import gi, sys
gi.require_version('Gtk', '4.0')
from gi.repository import GLib, Gtk
window = Gtk.Window(title=sys.argv[1])
window.set_child(Gtk.Button(label=sys.argv[1]))
window.present()
print('mapped', flush=True)
GLib.MainLoop().run()
"""


def stop(p):
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=6)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
            raise
    if p.stdout:
        p.stdout.close()


def test(host, env, stack):
    from gi.repository import Gio, GLib

    def spawn(args, **kwargs):
        p = subprocess.Popen(args, env=env, stdout=subprocess.PIPE, **kwargs)
        stack.callback(stop, p)
        return p

    assert not enabled(env)
    xvfb = spawn(["Xvfb", "-displayfd", "1", "-nolisten", "tcp",
                  "-screen", "0", "800x600x24"], text=True)
    env.update(DISPLAY=":" + line(xvfb), GDK_BACKEND="x11", XDG_SESSION_TYPE="x11")
    mcp = spawn([host, "--mcp", "--no-input"], stdin=subprocess.PIPE)
    fd = mcp.stdout.fileno()
    pending = bytearray()

    def receive():
        deadline = time.monotonic() + 6
        while b"\n" not in pending:
            assert select.select([fd], [], [], max(0, deadline-time.monotonic()))[0], "MCP timeout"
            chunk = os.read(fd, 65536)
            assert chunk, "MCP closed"
            pending.extend(chunk)
        index = pending.index(b"\n")
        response = json.loads(pending[:index])
        del pending[:index+1]
        return response

    def call(request_id, method, params):
        request = dict(jsonrpc="2.0", method=method, params=params)
        if request_id is not None:
            request["id"] = request_id
        mcp.stdin.write(json.dumps(request).encode() + b"\n")
        mcp.stdin.flush()
        if request_id is None:
            return
        while True:
            reply = receive()
            if reply.get("id") == request_id:
                return reply["result"]

    def windows(request_id):
        return call(request_id, "tools/call", dict(name="metadesk_windows", arguments={}))

    call(1, "initialize", dict(protocolVersion="2024-11-05", capabilities={},
                              clientInfo=dict(name="late-fixture", version="1")))
    call(None, "notifications/initialized", {})
    before = windows(2)
    assert json.loads(before["content"][0]["text"]) == [], before
    assert before["_meta"]["metadesk/desktop_accessibility"]["state"] == "enabled_by_host", before
    assert enabled(env)
    uri = "metadesk://ui-tree"
    call(3, "resources/subscribe", dict(uri=uri))
    address, = ast.literal_eval(bus_call(env, "org.a11y.Bus.GetAddress"))
    watch = Gio.DBusConnection.new_for_address_sync(address,
        Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
        None, None)
    stack.callback(watch.close_sync, None)
    loop = GLib.MainLoop()
    registered = []

    def added(_conn, _sender, _path, _iface, _signal, params, _userdata):
        if params.get_child_value(0).get_string() == "add":
            registered.append(True)
            loop.quit()

    watch.signal_subscribe("org.a11y.atspi.Registry", "org.a11y.atspi.Event.Object",
        "ChildrenChanged", "/org/a11y/atspi/accessible/root", None,
        Gio.DBusSignalFlags.NONE, added, None)
    watch.flush_sync(None)
    gtk = spawn([sys.executable, "-B", "-c", GTK_FIXTURE, WINDOW], text=True)
    assert line(gtk) == "mapped"
    watchdog = GLib.timeout_source_new_seconds(5)
    watchdog.set_callback(lambda *_: (loop.quit(), False)[1])
    watchdog.attach(loop.get_context())
    try:
        loop.run()
    finally:
        watchdog.destroy()
    assert registered, "GTK fixture did not register on the private AT-SPI bus"

    # Invalidation must come from the active MCP host, not another walker or
    # periodically refreshing the cached tree until it happens to be right.
    notification = receive()
    assert notification.get("method") == "notifications/resources/updated", notification
    assert notification["params"]["uri"] == uri, notification
    after = windows(4)
    assert any(window.get("label") == WINDOW for window in json.loads(after["content"][0]["text"])), after
    mcp.stdin.close()
    assert mcp.wait(timeout=6) == 0 and not enabled(env)
    print("PASS: empty MCP snapshot, GTK4 registered later, notification and new window, restore on stdio EOF")


def main():
    try:
        import gi
        gi.require_version("Gtk", "4.0")
    except (ImportError, ValueError):
        return 77
    if any(not shutil.which(x) for x in ("Xvfb", "gdbus", "gsettings", "dbus-daemon")) or not any(
        (Path(p) / "dbus-1/services/org.a11y.Bus.service").is_file()
        for p in ("/usr/share", "/usr/local/share")
    ):
        return 77
    host = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="md-al-") as tmp, ExitStack() as stack:
        env = stack.enter_context(private_bus(Path(tmp).resolve() / "bus"))
        if "org.gnome.desktop.interface" not in subprocess.check_output(
                ["gsettings", "list-schemas"], env=env, text=True).splitlines():
            return 77
        test(host, env, stack)
    return 0


if __name__ == "__main__":
    sys.exit(main())
