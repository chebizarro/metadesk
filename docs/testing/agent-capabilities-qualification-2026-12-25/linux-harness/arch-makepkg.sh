#!/bin/sh
# makepkg and namcap over packaging/linux/aur/PKGBUILD for one Arch-native
# release archive (md-72z1.37). As root in a disposable Arch Linux ARM container:
#   arch-makepkg.sh SOURCE ARCHIVE OUTPUT
# Installs the PKGBUILD's own depends (makepkg refuses to build without them),
# fills in the owner checksum (nothing else changes) and runs
# makepkg --verifysource, makepkg --cleanbuild and namcap.
set -eu
[ "$#" = 3 ] || { sed -n 3,4p "$0" >&2; exit 2; }
src=$(realpath "$1") archive=$(realpath "$2") out=$(realpath "$3")
pkgbuild=$src/packaging/linux/aur/PKGBUILD
deps=$(bash -c 'source "$1"; printf "%s\n" "${depends[@]%%[<>=]*}"' bash "$pkgbuild")
# shellcheck disable=SC2086 # one package name per word
pacman --disable-sandbox -Syu --noconfirm --needed base-devel namcap $deps
sum=$(sha256sum "$archive" | cut -d' ' -f1)
id builder >/dev/null 2>&1 || useradd -m builder
pkg=/home/builder/pkg
install -d -o builder "$pkg"
sed "s/OWNER_SHA256_AARCH64/$sum/" "$pkgbuild" > "$pkg/PKGBUILD"
diff "$pkgbuild" "$pkg/PKGBUILD" || :
# makepkg reuses a source already in place instead of downloading it.
cp "$archive" "$pkg/"
chown -R builder "$pkg"
runuser -u builder -- sh -ec "cd $pkg && makepkg --verifysource && makepkg --cleanbuild --noconfirm"
cp "$pkg"/metadesk-bin-*.pkg.tar.* "$out/"
namcap "$pkg/PKGBUILD" | tee "$out/namcap-PKGBUILD.txt"
namcap "$out"/metadesk-bin-*.pkg.tar.* | tee "$out/namcap-package.txt"
