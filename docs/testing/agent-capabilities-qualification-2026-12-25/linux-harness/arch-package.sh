#!/bin/sh
# Arch-native metadesk-bin package from the repo's own producers (md-72z1.37).
# As root in a disposable Arch Linux ARM container:
#   arch-package.sh SOURCE NOSTRC NEW_OUTPUT VERSION
# Builds the native tree with packaging/linux (build-nostrc, static-json,
# build-fipsnode, build.sh native, produce.py native), tars it as the
# Arch-native release archive packaging/linux/README.md describes and hands
# it to arch-makepkg.sh.
set -eu
[ "$#" = 4 ] || { sed -n 3,4p "$0" >&2; exit 2; }
src=$(realpath "$1") nostrc=$(realpath "$2") out=$3 version=$4
mkdir "$out"
out=$(realpath "$out")
work=/work
mkdir "$work"
pacman --disable-sandbox -Syu --noconfirm --needed base-devel git python cmake meson ninja pkgconf \
    patchelf namcap glib2-devel libyaml ffmpeg libyuv sdl2 pipewire at-spi2-core systemd-libs dbus libxcb libxau \
    libx11 glib2 libsecret util-linux-libs curl libwebsockets openssl libsecp256k1 jansson bzip2 cjson \
    libb2 nsync libsodium libevent libei libxkbcommon libpng libvterm opus libogg speexdsp
git config --global --add safe.directory '*'
linux=$src/packaging/linux
"$linux/build-nostrc.sh" "$nostrc" "$work/nostrc-build"
"$linux/static-json.py" "$work/nostrc-build" "$work/nostrc-static"
"$linux/build-fipsnode.sh" "$nostrc" "$work/fipsnode-build" "$work/fipsnode-prefix"
MD_RELEASE_TAG="v$version" MD_FIPSNODE_PREFIX="$work/fipsnode-prefix" \
    "$linux/build.sh" native "$src" "$nostrc" "$work/nostrc-static" "$work/build"
"$linux/produce.py" native "$src" "$work/build" "$nostrc" "$work/native" \
    --fipsnode-revision "$(cat "$nostrc/.nostrc-commit")"
base=${version%%-*}
archive=metadesk-$base-archlinux-$(uname -m).tar.gz
tar -C "$work/native" --owner=0 --group=0 --numeric-owner -czf "$out/$archive" tree
cp "$work/native/tree/usr/share/metadesk/metadesk-bundle.json" "$out/"
"$(dirname "$0")/arch-makepkg.sh" "$src" "$out/$archive" "$out"
