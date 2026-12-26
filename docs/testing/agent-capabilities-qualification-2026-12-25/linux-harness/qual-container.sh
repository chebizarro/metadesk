#!/bin/sh
# Install a built package in a clean distro container and run the installed
# smokes on a private armed desktop inside it (md-72z1.37).
#   qual-container.sh ubuntu|fedora|arch IMAGE PACKAGE_DIR REPO OUTPUT_DIR
# PACKAGE_DIR holds the package file(s) only; REPO is the source checkout the
# smoke scripts and the stdlib relay fixture are taken from.
set -eu
[ "$#" = 5 ] || { sed -n 2,6p "$0" >&2; exit 2; }
distro=$1 image=$2 packages=$(realpath "$3") repo=$(realpath "$4") out=$5
here=$(dirname "$(realpath "$0")")
mkdir "$out"
out=$(realpath "$out")
harness=$out/harness
mkdir "$harness"
cp "$here/desktop.sh" "$here/installed_smoke.py" "$here/nostr_event.py" \
   "$repo/packaging/smoke-audio.py" "$repo/packaging/smoke-screenshot.py" \
   "$repo/tests/account_startup_fixture.py" "$harness/"
case $distro in
    ubuntu) install='export DEBIAN_FRONTEND=noninteractive
        apt-get update --error-on=any
        apt-get install -y --no-install-recommends python3 /packages/*.deb
        clean_check
        apt-get install -y --no-install-recommends sway swaybg xdg-desktop-portal-wlr \
            xdg-desktop-portal pipewire wireplumber dbus-daemon libglib2.0-bin at-spi2-core \
            libgl1-mesa-dri libegl1 libgles2' ;;
    fedora) install='dnf -y --setopt=install_weak_deps=False install python3 /packages/*.rpm
        rpm -V metadesk
        clean_check
        dnf -y --setopt=install_weak_deps=False install sway swaybg xdg-desktop-portal-wlr \
            xdg-desktop-portal pipewire pipewire-utils wireplumber dbus-daemon glib2 util-linux shadow-utils at-spi2-core \
            mesa-dri-drivers mesa-libEGL libglvnd-gles
        # Fedora gives sway a cap_sys_nice file capability, outside the bounding set
        # of a rootless container, so exec fails with EPERM. A plain copy
        # (no xattrs) first on PATH runs without it; sway only loses realtime.
        install -m 755 /usr/bin/sway /usr/local/bin/sway' ;;
    arch) install='pacman --disable-sandbox -Syu --noconfirm --needed python
        pacman --disable-sandbox -U --noconfirm /packages/*.pkg.tar.*
        pacman -Qkk metadesk-bin
        clean_check
        pacman --disable-sandbox -S --noconfirm --needed sway swaybg xdg-desktop-portal-wlr xdg-desktop-portal \
            pipewire wireplumber dbus glib2 util-linux at-spi2-core mesa
        # The same cap_sys_nice file capability as on Fedora.
        install -m 755 /usr/bin/sway /usr/local/bin/sway' ;;
    *) exit 2 ;;
esac
# xdpw 0.7.1 rejects ScreenCast Start on pixman (no linux-dmabuf): give the
# compositor ONLY the render node and GLES2, as in
# deploy/containers/reference/video-validation.md. keep-id maps the desktop
# user to the VM user whose device ACL grants the node; nothing else is shared.
podman run --rm --init --userns=keep-id --user 0:0 --device /dev/dri/renderD128 --name "md-72z1.37-smoke-$distro" \
    -v "$packages:/packages:ro" -v "$harness:/harness:ro" -v "$out:/out" "$image" sh -euc "
clean_check() {
    # The package alone: closure resolves and the host runs.
    ldd /usr/bin/metadesk-host > /out/ldd-host.txt
    ldd /usr/bin/metadesk-client > /out/ldd-client.txt
    ! grep 'not found' /out/ldd-host.txt /out/ldd-client.txt
    metadesk-host --version
    metadesk-client --help > /dev/null 2>&1 || metadesk-client --help 2>&1 | head -3
}
$install
user=\$(getent passwd 1000 | cut -d: -f1)
install -d -o 1000 -g 1000 -m 0700 /run/qual /run/qual-home
status=0
runuser -u \"\$user\" -- env HOME=/run/qual-home XDG_RUNTIME_DIR=/run/qual XDG_CONFIG_HOME=/run/qual-home/.config \
    XDG_CURRENT_DESKTOP=sway XDG_SESSION_TYPE=wayland WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 \
    WLR_RENDERER=gles2 WLR_RENDER_DRM_DEVICE=/dev/dri/renderD128 sh -ec '
    python3 /harness/installed_smoke.py background /run/qual-home/background.png 1310 1330
    for phase in stdio http; do
        rm -rf /run/qual/* /run/qual-home/.config /run/qual-home/.local
        /harness/desktop.sh 1310x1330 /run/qual-home/background.png \
            python3 -B /harness/installed_smoke.py \$phase /usr/bin/metadesk-host /harness
        mkdir -p /out/\$phase && cp /run/qual/*.log /out/\$phase/
    done
' || status=\$?
cp /run/qual/*.log /out/ 2>/dev/null || :
chmod -R a+rX /out
exit \$status
"
