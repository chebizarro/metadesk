#!/usr/bin/env python3
"""Bound-grant lease against a real, isolated AT-SPI launcher and dconf."""
from contextlib import contextmanager
import os
from pathlib import Path
import select
import resource
import shutil
import signal
import subprocess
import sys
import tempfile
from xml.sax.saxutils import escape


def line(p):
    if not select.select([p.stdout], [], [], 6)[0]:
        raise AssertionError(f"fixture {p.args} did not answer")
    result = p.stdout.readline().strip()
    assert result, (p.args, p.poll())
    return result


@contextmanager
def private_bus(root, *, deny_set=False, generic=False):
    root.mkdir(mode=0o700)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("GSETTINGS_", "DCONF_", "AT_SPI_", "DBUS_", "XDG_"))
           and k not in ("WAYLAND_DISPLAY", "DISPLAY", "XAUTHORITY", "NO_AT_BRIDGE", "GTK_A11Y", "GTK_MODULES")}
    env.update(HOME=str(root), GSETTINGS_BACKEND="dconf")
    for part in ("config", "data", "cache", "state", "runtime"):
        d = root / part
        d.mkdir(mode=0o700)
        env["XDG_" + ("RUNTIME_DIR" if part == "runtime" else part.upper() + "_HOME")] = str(d)
    service = next(p for p in (Path("/usr/share/dbus-1/services"), Path("/usr/local/share/dbus-1/services"))
                   if (p / "org.a11y.Bus.service").is_file())
    services = root / "services"
    services.mkdir(mode=0o700)
    for name in ("org.a11y.Bus", "ca.desrt.dconf"):
        entry = service / (name + ".service")
        if entry.is_file():
            shutil.copyfile(entry, services / entry.name)
    if generic:
        # The launcher needs a schema source, but no GNOME keys.
        schemas = root / "data/glib-2.0/schemas"
        schemas.mkdir(parents=True)
        (schemas / "fixture.gschema.xml").write_text(
            '<schemalist><schema id="org.metadesk.fixture" path="/org/metadesk/fixture/">'
            '<key name="flag" type="b"><default>false</default></key></schema></schemalist>')
        subprocess.run(["glib-compile-schemas", str(schemas)], check=True)
        env["XDG_DATA_DIRS"] = str(root / "data")
    profile = root / "dconf-profile"
    profile.write_text("user-db:user\n")
    env["DCONF_PROFILE"] = str(profile)
    config = root / "bus.conf"
    config.write_text('<busconfig><type>session</type><listen>unix:tmpdir=' +
                      escape(str(root)) + '</listen><auth>EXTERNAL</auth><servicedir>' +
                      escape(str(services)) + '</servicedir><policy context="default">'
                      '<allow send_destination="*"/><allow receive_sender="*"/><allow own="*"/>' +
                      ('<deny send_destination="org.a11y.Bus" send_interface="org.freedesktop.DBus.Properties" send_member="Set"/>' if deny_set else '') +
                      '</policy></busconfig>')
    # Registry and launcher are children of the private bus; kill only this
    # group on exit, never look up the real desktop's process or bus address.
    bus = subprocess.Popen(["dbus-daemon", "--nofork", "--print-address=1", f"--config-file={config}"],
                           env=env, stdout=subprocess.PIPE, text=True, start_new_session=True)
    try:
        env["DBUS_SESSION_BUS_ADDRESS"] = line(bus)
        assert env["DBUS_SESSION_BUS_ADDRESS"].startswith("unix:")
        yield env
    finally:
        os.killpg(bus.pid, signal.SIGTERM)
        bus.communicate(timeout=6)


@contextmanager
def driver(exe, env, *options, stderr=None):
    p = subprocess.Popen([exe, *options], env=env, text=True, stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=stderr)
    try:
        yield p
    finally:
        if p.poll() is None:
            p.stdin.close()
            try:
                assert p.wait(timeout=6) == 0
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
                raise
        p.stdout.close()


def send(p, command):
    p.stdin.write(command + "\n")
    p.stdin.flush()
    return line(p)


def bus_call(env, method, *args):
    return subprocess.check_output(["gdbus", "call", "--session", "--timeout", "3",
                                    "--dest", "org.a11y.Bus", "--object-path", "/org/a11y/bus",
                                    "--method", method, *args], env=env, text=True).strip()


def enabled(env):
    result = bus_call(env, "org.freedesktop.DBus.Properties.Get", "org.a11y.Status", "IsEnabled")
    assert result in ("(<false>,)", "(<true>,)"), result
    return result == "(<true>,)"


def set_enabled(env, value):
    bus_call(env, "org.freedesktop.DBus.Properties.Set", "org.a11y.Status", "IsEnabled", f"<{value}>")


def key(env, command):
    return subprocess.check_output(["gsettings", command, "org.gnome.desktop.interface",
                                    "toolkit-accessibility"], env=env, text=True).strip()


def main(exe):
    if any(not shutil.which(x) for x in ("gdbus", "gsettings", "dbus-daemon", "glib-compile-schemas")) or not any(
        (Path(p) / "dbus-1/services/org.a11y.Bus.service").is_file()
        for p in ("/usr/share", "/usr/local/share")
    ):
        return 77
    with tempfile.TemporaryDirectory(prefix="md-da-") as tmp:
        root = Path(tmp).resolve()
        with private_bus(root / "settings") as env:
            if "org.gnome.desktop.interface" not in subprocess.check_output(
                    ["gsettings", "list-schemas"], env=env, text=True).splitlines():
                print("SKIP: GNOME GSettings schema is not installed")
                return 77
            assert not enabled(env) and key(env, "get") == "false"
            marker = root / "settings/state/metadesk/desktop-access.restore"
            with driver(exe, env) as p:
                assert line(p) == "idle"
                assert send(p, "video") == "idle" and not enabled(env) and not marker.exists()
                assert send(p, "agent") == "enabled_by_host" and enabled(env)
                with driver(exe, env) as contender:
                    assert line(contender) == "unavailable"
                    assert send(contender, "agent") == "unavailable" and enabled(env)
                assert marker.read_text() == "unset" and key(env, "get") == "true"
                assert send(p, "agent") == "enabled_by_host" and enabled(env)
                # Live downgrade / kick / disconnect map to the same grant transition.
                assert send(p, "video") == "idle" and not enabled(env) and not marker.exists()
                assert key(env, "get") == "false"
                assert send(p, "agent") == "enabled_by_host"
                assert send(p, "end") == "idle" and not enabled(env) and not marker.exists()
                assert send(p, "agent") == "enabled_by_host"
            assert not enabled(env) and not marker.exists(), "clean stop"
            set_enabled(env, "true")
            with driver(exe, env) as p:
                assert line(p) == "idle"
                assert send(p, "agent") == "already_enabled" and not marker.exists()
            assert enabled(env), "preexisting state was changed"
            set_enabled(env, "false")
            with driver(exe, env, "--no-enable") as p:
                assert line(p) == "idle"
                assert send(p, "agent") == "disabled" and not enabled(env) and not marker.exists()
            with driver(exe, env) as p:
                assert line(p) == "idle"
                assert send(p, "agent") == "enabled_by_host" and marker.read_text() == "false"
                p.kill()
                assert p.wait(timeout=6) == -signal.SIGKILL
            assert enabled(env) and marker.exists(), "unclean stop must leave a recoverable marker"
            with driver(exe, env, "--no-enable") as p:
                assert line(p) == "idle" and enabled(env) and marker.exists()
            with driver(exe, env) as p:
                assert line(p) == "idle" and not enabled(env) and not marker.exists()
        with private_bus(root / "grace") as env:
            # md-3oxu: MCP HTTP requests share one lease across a burst; the
            # idle grace ends it, and the user's own changes still win.
            marker = root / "grace/state/metadesk/desktop-access.restore"
            assert not enabled(env) and key(env, "get") == "false"
            with driver(exe, env) as p:
                assert line(p) == "idle"
                for _ in range(5):
                    assert send(p, "request") == "enabled_by_host"
                    assert enabled(env) and key(env, "get") == "true" and marker.exists()
                assert send(p, "expire") == "idle" and not enabled(env) and not marker.exists()
                assert key(env, "get") == "false"
                # A screen reader started during the grace keeps accessibility on.
                assert send(p, "request") == "enabled_by_host" and enabled(env)
                bus_call(env, "org.freedesktop.DBus.Properties.Set", "org.a11y.Status",
                         "ScreenReaderEnabled", "<true>")
                assert send(p, "request") == "enabled_by_host"
                assert send(p, "expire") == "idle" and enabled(env) and not marker.exists()
                bus_call(env, "org.freedesktop.DBus.Properties.Set", "org.a11y.Status",
                         "ScreenReaderEnabled", "<false>")
                set_enabled(env, "false")
                subprocess.run(["gsettings", "reset", "org.gnome.desktop.interface",
                                "toolkit-accessibility"], env=env, check=True)
                # Turned off by the user mid-lease: later requests in the
                # same lease do not turn it back on.
                assert send(p, "request") == "enabled_by_host" and enabled(env)
                set_enabled(env, "false")
                assert send(p, "request") == "enabled_by_host" and not enabled(env)
                assert send(p, "expire") == "idle" and not enabled(env) and not marker.exists()
                assert key(env, "get") == "false"
                # Revocation and grant loss during the grace restore at once.
                assert send(p, "request") == "enabled_by_host" and enabled(env)
                assert send(p, "revoke") == "idle" and not enabled(env) and not marker.exists()
                assert send(p, "request") == "enabled_by_host" and enabled(env)
                assert send(p, "end") == "idle" and not enabled(env) and not marker.exists()
                # Host stop during the grace.
                assert send(p, "request") == "enabled_by_host" and enabled(env)
            assert not enabled(env) and not marker.exists() and key(env, "get") == "false"
        with private_bus(root / "logs") as env:
            # md-j65y: every MCP HTTP request activates the lease. Unchanged
            # statuses repeat at DEBUG; the first line and real changes stay INFO.
            env.pop("MD_LOG_LEVEL", None)
            log = root / "logs.stderr"
            with open(log, "w") as err, driver(exe, env, stderr=err) as p:
                assert line(p) == "idle"
                for _ in range(3):
                    assert send(p, "agent") == "enabled_by_host" and enabled(env)
                    assert send(p, "end") == "idle" and not enabled(env)
                set_enabled(env, "true")
                for _ in range(2):
                    assert send(p, "agent") == "already_enabled"
                    assert send(p, "end") == "idle" and enabled(env)
                set_enabled(env, "false")
                assert send(p, "agent") == "enabled_by_host"
                assert send(p, "end") == "idle" and not enabled(env)
            info = [l.split("desktop accessibility: ", 1)[1].split(": ", 1)[0]
                    for l in log.read_text().splitlines() if l.startswith("INFO: desktop-access: ")]
            assert info == ["enabled_by_host", "restored previous off state", "already_enabled",
                            "enabled_by_host", "restored previous off state"], info
        with private_bus(root / "denied", deny_set=True) as env:
            with driver(exe, env) as p:
                assert line(p) == "idle"
                assert send(p, "agent") == "unavailable" and not enabled(env)
                assert not (root / "denied/state/metadesk/desktop-access.restore").exists()
        with private_bus(root / "generic", generic=True) as env:
            with driver(exe, env) as p:
                assert line(p) == "idle" and not enabled(env)
                assert send(p, "agent") == "enabled_by_host" and enabled(env)
                marker = root / "generic/state/metadesk/desktop-access.restore"
                assert marker.read_text().startswith("bus:")
                assert send(p, "end") == "idle" and not enabled(env) and not marker.exists()
        print("PASS: private launcher: video, grant enable/loss, clean stop, already on, opt-out, crash recovery, request burst and idle grace (screen reader, user off, revoke, stop), status logged on change only, denied setter, no GNOME schema")
    return 0


if __name__ == "__main__":
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    sys.exit(main(sys.argv[1]))
