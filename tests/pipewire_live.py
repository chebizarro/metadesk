#!/usr/bin/env python3
"""Hermetic live PipeWire sink capture (md-72z1.21).

Runs `test_host_audio --live-pipewire-private` against a private PipeWire
daemon and WirePlumber, in a private XDG_RUNTIME_DIR/config/state tree, on a
private D-Bus session bus. Nothing reaches the desktop's own session graph or
WirePlumber state, and the session manager's hardware monitors are disabled.
The daemon reports readiness itself: after loading its modules (including the
listening socket) it runs context.exec, which writes to a FIFO the driver is
blocked on. No polling and no sleeps.
Exits 77 (skip) when PipeWire, WirePlumber or dbus-run-session is missing.
"""
import os
import select
import shutil
import signal
import subprocess
import sys
import tempfile

SKIP = 77
TEST_TIMEOUT_S = 120
READY_TIMEOUT_S = 30

PIPEWIRE_CONF = """
context.properties = {
    core.daemon = true
    core.name = pipewire-0
    support.dbus = false
    link.max-buffers = 16
    default.clock.rate = 48000
    default.clock.allowed-rates = [ 48000 ]
}
context.spa-libs = {
    audio.convert.* = audioconvert/libspa-audioconvert
    support.* = support/libspa-support
}
context.modules = [
    { name = libpipewire-module-protocol-native }
    { name = libpipewire-module-metadata }
    { name = libpipewire-module-spa-device-factory }
    { name = libpipewire-module-spa-node-factory }
    { name = libpipewire-module-client-node }
    { name = libpipewire-module-client-device }
    { name = libpipewire-module-access }
    { name = libpipewire-module-adapter }
    { name = libpipewire-module-link-factory }
    { name = libpipewire-module-session-manager }
]
context.objects = [
    { factory = spa-node-factory
        args = {
            factory.name = support.node.driver
            node.name = Dummy-Driver
            node.group = pipewire.dummy
            priority.driver = 20000
        }
    }
]
context.exec = [
    { path = "/bin/sh" args = "{ready_script}" }
]
"""

# WirePlumber 0.4 Lua fragments run in name order after the 50-* defaults.
WIREPLUMBER_MAIN = """
alsa_monitor.enabled = false
v4l2_monitor.enabled = false
libcamera_monitor.enabled = false
"""
WIREPLUMBER_BLUETOOTH = "bluez_monitor.enabled = false\n"


# A session bus with no service directories: nothing can be D-Bus activated
# (no gvfs, dconf or portal daemons start inside the private session).
DBUS_CONF = """<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:dir={runtime}</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
"""


def missing_tools():
    return [tool for tool in ("pipewire", "wireplumber", "dbus-run-session")
            if not shutil.which(tool)]


def private_env(root):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("PIPEWIRE_", "PULSE_", "XDG_", "WIREPLUMBER_", "SPA_"))
           and k not in ("DBUS_SESSION_BUS_ADDRESS", "DISPLAY", "WAYLAND_DISPLAY", "JACK_DEFAULT_SERVER")}
    dirs = {}
    for name in ("runtime", "config", "state", "data", "cache"):
        dirs[name] = os.path.join(root, name)
        os.mkdir(dirs[name], 0o700)
    env.update(XDG_RUNTIME_DIR=dirs["runtime"], PIPEWIRE_RUNTIME_DIR=dirs["runtime"],
               XDG_CONFIG_HOME=dirs["config"], XDG_STATE_HOME=dirs["state"],
               XDG_DATA_HOME=dirs["data"], XDG_CACHE_HOME=dirs["cache"],
               MD_PIPEWIRE_PRIVATE_RUNTIME=dirs["runtime"],
               GIO_USE_VFS="local", GSETTINGS_BACKEND="memory")
    ready_fifo = os.path.join(root, "pipewire-ready")
    os.mkfifo(ready_fifo, 0o600)
    ready_script = os.path.join(root, "pipewire-ready.sh")
    with open(ready_script, "w", encoding="utf-8") as f:
        f.write(f"echo ready > '{ready_fifo}'\n")
    pipewire_conf = os.path.join(root, "metadesk-test-pipewire.conf")
    with open(pipewire_conf, "w", encoding="utf-8") as f:
        f.write(PIPEWIRE_CONF.replace("{ready_script}", ready_script))
    for fragment, text in (("main.lua.d", WIREPLUMBER_MAIN), ("bluetooth.lua.d", WIREPLUMBER_BLUETOOTH)):
        path = os.path.join(dirs["config"], "wireplumber", fragment)
        os.makedirs(path, 0o700)
        with open(os.path.join(path, "51-metadesk-test-no-hardware.lua"), "w", encoding="utf-8") as f:
            f.write(text)
    dbus_conf = os.path.join(root, "metadesk-test-dbus.conf")
    with open(dbus_conf, "w", encoding="utf-8") as f:
        f.write(DBUS_CONF.format(runtime=dirs["runtime"]))
    return env, pipewire_conf, dbus_conf, ready_fifo


def wait_ready(fifo, daemon):
    """Blocks until the daemon's context.exec writes to the FIFO."""
    fd = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
    try:
        readable, _, _ = select.select([fd], [], [], READY_TIMEOUT_S)
        return bool(readable) and os.read(fd, 16).startswith(b"ready") and daemon.poll() is None
    finally:
        os.close(fd)


def stop(proc):
    if proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def inner(test, pipewire_conf, ready_fifo):
    """Runs on the private session bus with the private environment."""
    daemon = subprocess.Popen(["pipewire", "-c", pipewire_conf])
    if not wait_ready(ready_fifo, daemon):
        print("FAIL: private PipeWire daemon did not become ready", file=sys.stderr)
        stop(daemon)
        return 1
    manager = subprocess.Popen(["wireplumber"])
    try:
        result = subprocess.run([test, "--live-pipewire-private"], timeout=TEST_TIMEOUT_S)
        return result.returncode
    except subprocess.TimeoutExpired:
        print("FAIL: live PipeWire test exceeded its deadline", file=sys.stderr)
        return 1
    finally:
        stop(manager)
        stop(daemon)


def main(argv):
    if len(argv) == 5 and argv[1] == "--inner":
        return inner(argv[2], argv[3], argv[4])
    if len(argv) != 2:
        print(f"usage: {argv[0]} TEST_HOST_AUDIO", file=sys.stderr)
        return 2
    missing = missing_tools()
    if missing:
        print("SKIP: missing " + ", ".join(missing))
        return SKIP
    with tempfile.TemporaryDirectory(prefix="md-pipewire-") as root:
        env, pipewire_conf, dbus_conf, ready_fifo = private_env(root)
        cmd = ["dbus-run-session", "--config-file=" + dbus_conf, "--", sys.executable, "-B",
               os.path.abspath(__file__), "--inner", os.path.abspath(argv[1]), pipewire_conf, ready_fifo]
        return subprocess.run(cmd, env=env, cwd=root).returncode


if __name__ == "__main__":
    sys.exit(main(sys.argv))
