#!/usr/bin/env python3
"""Private GNOME Wayland: GTK3/4 counter action, native packet and MCP reply."""
import ast
from contextlib import ExitStack
import os
from pathlib import Path
import resource
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import uuid

sys.dont_write_bytecode = True
from test_atspi_late import stop
from test_desktop_access import bus_call, line, private_bus

GTK = """
import gi, sys
gi.require_version("Gtk", sys.argv[1])
from gi.repository import Gtk, Gdk, GLib
w = Gtk.Window(title=sys.argv[2])
assert Gdk.Display.get_default().__gtype__.name == "GdkWaylandDisplay"
w.set_default_size(420, 250)
box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=16)
button = Gtk.Button(label="Metadesk reply button")
counter = Gtk.Label(label="Metadesk reply counter 0")
def clicked(_):
    counter.set_text("Metadesk reply counter 1")
    print(f"clicked@{GLib.get_monotonic_time()//1000}", flush=True)
button.connect("clicked", clicked)
if sys.argv[1] == "3.0":
    w.add(box)
    box.pack_start(button, False, False, 8)
    box.pack_start(counter, False, False, 8)
    w.show_all()
else:
    w.set_child(box)
    box.append(button)
    box.append(counter)
    w.present()
def mapped(*_):
    print("mapped", flush=True)
    return False
w.add_tick_callback(mapped)
GLib.MainLoop().run()
"""


def run(probe, root, observe):
    from gi.repository import Gio, GLib
    with ExitStack() as stack:
        env = stack.enter_context(private_bus(root / "bus"))
        env.update(GSETTINGS_BACKEND="memory", XDG_SESSION_TYPE="wayland", GDK_BACKEND="wayland",
                   WAYLAND_DISPLAY="md-reply", LIBGL_ALWAYS_SOFTWARE="1",
                   DBUS_SYSTEM_BUS_ADDRESS=env["DBUS_SESSION_BUS_ADDRESS"],
                   GTK_IM_MODULE="simple", IBUS_ADDRESS="unix:path=" + str(root / "no-ibus"),
                   MUTTER_DEBUG_FORCE_KMS_MODE="simple")
        compositor = subprocess.Popen(["gnome-shell", "--headless", "--wayland", "--no-x11",
                                      "--virtual-monitor", "800x600", "--wayland-display", "md-reply"],
                                     env={**env, "NO_AT_BRIDGE": "1", "GTK_A11Y": "none"}, cwd=root)
        stack.callback(stop, compositor)
        path = Path(env["XDG_RUNTIME_DIR"]) / "md-reply"
        end = time.monotonic() + 10
        # Only compositor startup, not action delivery, uses a readiness poll.
        while True:
            with socket.socket(socket.AF_UNIX) as sock:
                try:
                    sock.connect(str(path))
                    break
                except (FileNotFoundError, ConnectionRefusedError):
                    assert compositor.poll() is None and time.monotonic() < end
                    time.sleep(.04)

        address, = ast.literal_eval(bus_call(env, "org.a11y.Bus.GetAddress"))
        subprocess.run(["gdbus", "call", "--address", address, "--timeout", "4",
                        "--dest", "org.a11y.atspi.Registry", "--object-path",
                        "/org/a11y/atspi/accessible/root", "--method",
                        "org.a11y.atspi.Accessible.GetChildren"],
                       env=env, check=True, stdout=subprocess.DEVNULL)
        watch = Gio.DBusConnection.new_for_address_sync(address,
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None, None)
        stack.callback(watch.close_sync, None)
        loop = GLib.MainLoop()
        receipt = []

        def registry(_conn, _sender, _path, _iface, _signal, params, _userdata):
            if params.get_child_value(0).get_string() != "add":
                return
            name = params.get_child_value(3).get_variant().get_child_value(0).get_string()
            try:
                pid, = watch.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                    "org.freedesktop.DBus", "GetConnectionUnixProcessID", GLib.Variant("(s)", (name,)),
                    GLib.VariantType.new("(u)"), Gio.DBusCallFlags.NONE, 1000, None).unpack()
            except GLib.Error:
                return
            if pid == app.pid:
                receipt.append(True)
                loop.quit()

        watch.signal_subscribe("org.a11y.atspi.Registry", "org.a11y.atspi.Event.Object",
            "ChildrenChanged", "/org/a11y/atspi/accessible/root", None,
            Gio.DBusSignalFlags.NONE, registry, None)
        watch.flush_sync(None)
        for gtk in ("3.0", "4.0"):
            for mode in ("wire", "mcp"):
                title = "Metadesk reply fixture " + str(uuid.uuid4())
                receipt.clear()
                app = subprocess.Popen([sys.executable, "-B", "-c", GTK, gtk, title],
                                       env=env, text=True, stdout=subprocess.PIPE)
                try:
                    assert line(app) == "mapped"
                    watchdog = GLib.timeout_source_new_seconds(5)
                    watchdog.set_callback(lambda *_: (loop.quit(), False)[1])
                    watchdog.attach(loop.get_context())
                    try:
                        loop.run()
                    finally:
                        watchdog.destroy()
                    assert receipt, "GTK app did not register on the private bus"
                    reply = subprocess.run([probe, mode, title], env=env, text=True,
                                           stdout=subprocess.PIPE, timeout=10)
                    clicked = line(app)
                    assert clicked.startswith("clicked@"), clicked
                    print(f"GTK{gtk} fixture receipt={clicked} {reply.stdout.strip()}", flush=True)
                    if not observe:
                        assert reply.returncode == 0, (gtk, mode, reply.stdout)
                finally:
                    stop(app)


def main():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    # Not a general Linux build dependency; opt in on the GNOME test VM.
    if os.environ.get("MD_TEST_PRIVATE_GNOME") != "1":
        return 77
    import gi
    gi.require_version("Gtk", "4.0")
    assert all(shutil.which(tool) for tool in ("gnome-shell", "dbus-daemon", "gdbus"))
    with tempfile.TemporaryDirectory(prefix="md-ar-") as tmp:
        run(str(Path(sys.argv[1]).resolve()), Path(tmp), "--observe" in sys.argv)
    return 0


if __name__ == "__main__":
    sys.exit(main())
