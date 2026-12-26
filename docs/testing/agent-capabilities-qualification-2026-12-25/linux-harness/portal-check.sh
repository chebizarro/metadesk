#!/bin/sh
# Document-portal FileChooser paths in the installed Flatpak (md-72z1.37), on a
# private D-Bus session with its own runtime directory, portal frontend,
# document portal and a scripted FileChooser backend. Never the live session.
#   portal-check.sh APP_ID NEW_WORK_DIR
set -eu
here=$(dirname "$(realpath "$0")")
case ${1-} in
--private-session)
    app=$2 work=$3 ;;
--namespace)
    # Inside podman's rootless user namespace (its uid 0 is this user) and a
    # mount namespace of its own: a tmpfs over /run/user gives the private
    # session the /run/user/UID runtime path that the portal's document paths
    # and flatpak's sandbox both assume, without touching the live session's.
    mount -t tmpfs -o mode=755 tmpfs /run/user
    XDG_RUNTIME_DIR=/run/user/$(id -u)
    export XDG_RUNTIME_DIR
    mkdir -m 700 "$XDG_RUNTIME_DIR"
    exec dbus-run-session -- "$0" --private-session "$2" "$3" ;;
*)
    [ "$#" = 2 ] || { sed -n 5p "$0" >&2; exit 2; }
    app=$1
    mkdir -m 700 "$2"
    work=$(realpath "$2")
    unset DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS AT_SPI_BUS_ADDRESS PIPEWIRE_REMOTE XDG_RUNTIME_DIR
    export XDG_CONFIG_HOME="$work/config" XDG_CURRENT_DESKTOP=mdqual XDG_DESKTOP_PORTAL_DIR="$work/portals"
    exec podman unshare unshare --mount --propagation private "$0" --namespace "$app" "$work" ;;
esac
mkdir -p "$XDG_DESKTOP_PORTAL_DIR" "$XDG_CONFIG_HOME/xdg-desktop-portal" "$work/saves" "$work/host"
printf '[portal]\nDBusName=org.freedesktop.impl.portal.desktop.mdqual\nInterfaces=org.freedesktop.impl.portal.FileChooser\nUseIn=mdqual\n' \
    > "$XDG_DESKTOP_PORTAL_DIR/mdqual.portal"
printf '[preferred]\ndefault=mdqual\n' > "$XDG_CONFIG_HOME/xdg-desktop-portal/mdqual-portals.conf"
printf 'upload payload %s\n' "$(od -An -N8 -tx1 /dev/urandom | tr -d ' ')" > "$work/host/upload.txt"
pids=''
trap 'for p in $pids; do kill $p 2>/dev/null || :; done; fusermount3 -u "$XDG_RUNTIME_DIR/doc" 2>/dev/null || :' EXIT
python3 "$here/portal_backend.py" "$work/saves" "$work/host/upload.txt" "$work/backend.log" > "$work/backend.out" 2>&1 &
pids="$! $pids"
gdbus wait --session --timeout 20 org.freedesktop.impl.portal.desktop.mdqual
/usr/libexec/xdg-desktop-portal > "$work/portal.log" 2>&1 &
pids="$! $pids"
gdbus wait --session --timeout 20 org.freedesktop.portal.Desktop
gdbus call --session --dest org.freedesktop.portal.Desktop --object-path /org/freedesktop/portal/desktop \
    --method org.freedesktop.DBus.Properties.Get org.freedesktop.portal.FileChooser version
payload="saved by sandbox $(od -An -N8 -tx1 /dev/urandom | tr -d ' ')"
flatpak run --user --command=python3 "$app" - qual-download.txt "$payload" "$work/host/upload.txt" \
    < "$here/portal_client.py" | tee "$work/client.out"
cat "$work/backend.log"
printf 'host file the backend chose for SaveFile: '
cat "$work/saves/qual-download.txt"; echo
[ "$(cat "$work/saves/qual-download.txt")" = "$payload" ]
grep -q '"open_read": "upload payload' "$work/client.out"
grep -q '"host_path_readable": false' "$work/client.out"
grep -q '"save_path": "/run/user/[0-9]*/doc/' "$work/client.out"
echo 'PASS: SaveFile and OpenFile go through the document portal into the installed sandbox'
