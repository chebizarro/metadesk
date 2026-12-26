#!/bin/sh
# Private armed test desktop for installed-package smokes (md-72z1.37).
# Derived from deploy/containers/reference/sway-session.sh (validated on this
# VM's rootless Podman): headless Sway, its own D-Bus session, PipeWire,
# WirePlumber and xdg-desktop-portal-wlr, all inside the container. The
# portal grants capture of ONLY the private HEADLESS-1 output without a
# chooser. Never point this at a real session bus or runtime directory.
#   desktop.sh WIDTHxHEIGHT BACKGROUND.png COMMAND...
set -eu
umask 077
if [ "${1:-}" != --private-session ]; then
    unset DISPLAY WAYLAND_DISPLAY SWAYSOCK DBUS_SESSION_BUS_ADDRESS AT_SPI_BUS_ADDRESS
    unset PIPEWIRE_REMOTE PIPEWIRE_RUNTIME_DIR PULSE_SERVER
    mkdir -p "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME"
    chmod 700 "$XDG_RUNTIME_DIR"
    exec dbus-run-session -- "$0" --private-session "$@"
fi
shift
[ "$#" -gt 2 ] || { echo 'usage: desktop.sh WIDTHxHEIGHT BACKGROUND.png COMMAND...' >&2; exit 2; }
mode=$1 background=$2
shift 2
libexec() {
    for dir in /usr/libexec /usr/lib; do
        [ ! -x "$dir/$1" ] || { echo "$dir/$1"; return; }
    done
    echo "$1 not found" >&2; return 1
}
xdpw=$(libexec xdg-desktop-portal-wlr) portal=$(libexec xdg-desktop-portal)
pids=''
cleanup() {
    trap - EXIT TERM INT
    for pid in $pids; do kill "$pid" 2>/dev/null || :; done
    for pid in $pids; do wait "$pid" 2>/dev/null || :; done
}
trap cleanup EXIT
trap 'exit 143' TERM
trap 'exit 130' INT
ready=$XDG_RUNTIME_DIR/sway-ready
mkfifo "$ready"
# Sway runs exec commands once its outputs and IPC socket exist, with
# WAYLAND_DISPLAY and SWAYSOCK set: that is the readiness signal.
cat > "$XDG_RUNTIME_DIR/signal-ready" <<'SIGNAL'
#!/bin/sh
printf 'export WAYLAND_DISPLAY=%s\nexport SWAYSOCK=%s\n' "$WAYLAND_DISPLAY" "$SWAYSOCK" > "$XDG_RUNTIME_DIR/sway-ready"
SIGNAL
chmod 700 "$XDG_RUNTIME_DIR/signal-ready"
cat > "$XDG_CONFIG_HOME/sway.conf" <<CONF
xwayland disable
output HEADLESS-1 mode --custom ${mode}@60Hz scale 1
output HEADLESS-1 bg $background center #000000
default_border none
seat seat0 fallback true
# A once-a-second clock, as on any real desktop: xdg-desktop-portal-wlr 0.8
# copies frames on damage only, so a fully static output never delivers the
# first frame the host waits for.
bar {
    position top
    status_command while date +%T; do sleep 1; done
}
exec $XDG_RUNTIME_DIR/signal-ready
CONF
mkdir -p "$XDG_CONFIG_HOME/xdg-desktop-portal" "$XDG_CONFIG_HOME/xdg-desktop-portal-wlr"
printf '[preferred]\ndefault=wlr\norg.freedesktop.impl.portal.ScreenCast=wlr\n' \
    > "$XDG_CONFIG_HOME/xdg-desktop-portal/portals.conf"
printf '[screencast]\nchooser_type=none\noutput_name=HEADLESS-1\nmax_fps=15\n' \
    > "$XDG_CONFIG_HOME/xdg-desktop-portal-wlr/config"
sway -d -c "$XDG_CONFIG_HOME/sway.conf" > "$XDG_RUNTIME_DIR/sway.log" 2>&1 &
pids="$! $pids"
timeout 20 cat "$ready" > "$XDG_RUNTIME_DIR/session.env" || { echo 'private Sway did not start; see sway.log' >&2; tail -20 "$XDG_RUNTIME_DIR/sway.log" >&2; exit 1; }
# shellcheck source=/dev/null
. "$XDG_RUNTIME_DIR/session.env"
export WAYLAND_DISPLAY SWAYSOCK
dbus-update-activation-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE XDG_RUNTIME_DIR
pipewire > "$XDG_RUNTIME_DIR/pipewire.log" 2>&1 &
pids="$! $pids"
# Bounded startup probe, as in the reference recipe (PipeWire has no
# readiness notification outside systemd).
python3 - <<'PY'
import subprocess, time
end = time.monotonic() + 15
while time.monotonic() < end:
    if subprocess.run(['pw-cli', 'info', '0'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
        break
    time.sleep(.05)
else:
    raise SystemExit('private PipeWire startup failed; see pipewire.log')
PY
wireplumber > "$XDG_RUNTIME_DIR/wireplumber.log" 2>&1 &
pids="$! $pids"
# A system-audio sink for audio-record to arm on (no sound hardware here).
pw-cli create-node adapter '{ factory.name=support.null-audio-sink node.name=md-qual-sink media.class=Audio/Sink object.linger=true audio.position=[FL FR] }' > /dev/null
"$xdpw" -l DEBUG > "$XDG_RUNTIME_DIR/xdpw.log" 2>&1 &
pids="$! $pids"
gdbus wait --session --timeout 20 org.freedesktop.impl.portal.desktop.wlr
"$portal" > "$XDG_RUNTIME_DIR/portal.log" 2>&1 &
pids="$! $pids"
gdbus wait --session --timeout 20 org.freedesktop.portal.Desktop
swaymsg -t get_outputs | python3 -c 'import json,sys; o=json.load(sys.stdin)[0]; m=o["current_mode"]; print("desktop: %s %dx%d scale %s" % (o["name"], m["width"], m["height"], o["scale"]))'
"$@" &
consumer=$!
pids="$consumer $pids"
wait "$consumer"
