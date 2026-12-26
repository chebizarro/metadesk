#!/bin/sh
# As root in a disposable Arch Linux (x86_64) or Arch Linux ARM (aarch64)
# container: the Arch-native release archive and the AUR package built from it
# (md-njz4). The archive links that Arch's own libraries, so it is built where
# it is packaged, never repacked from another distribution's tree.
#   build-in-container.sh SOURCE NOSTRC NOSTRC_FIPS FIPS_REVISION TAG PKGVER NEW_WORK
# NEW_WORK/out receives the archive the PKGBUILD downloads
# (metadesk-TAG-archlinux-ARCH.tar.gz), the package makepkg built from it, the
# PKGBUILD with only pkgver, _tag and this architecture's checksum filled in,
# the package's dependencies and namcap's reports on recipe and package.
set -eu
[ "$#" = 7 ] || { sed -n 6p "$0" >&2; exit 2; }
src=$(realpath "$1") nostrc=$(realpath "$2") fips=$(realpath "$3") fips_rev=$4 tag=$5 pkgver=$6 work=$7
: "${SOURCE_DATE_EPOCH:?}"
mkdir "$work"
work=$(realpath "$work")
arch=$(uname -m)
aur=$src/packaging/linux/aur
# makepkg needs the recipe's own depends installed before package() runs.
deps=$(bash -c 'source "$1"; printf "%s\n" "${depends[@]%%[<>=]*}"' bash "$aur/PKGBUILD")
# pacman 7's Landlock download sandbox fails in rootless containers.
# shellcheck disable=SC2046,SC2086 # lists of package names
pacman --disable-sandbox -Syu --noconfirm --needed $(cat "$aur/build-packages.txt") $deps
# The checkout belongs to the caller, not to this root.
git config --global --add safe.directory '*'
linux=$src/packaging/linux
"$linux/build-nostrc.sh" "$nostrc" "$work/nostrc-build"
"$linux/static-json.py" "$work/nostrc-build" "$work/nostrc-static"
"$linux/build-fipsnode.sh" "$fips" "$work/fipsnode-build" "$work/fipsnode-prefix"
MD_RELEASE_TAG=$tag MD_FIPSNODE_PREFIX="$work/fipsnode-prefix" \
    "$linux/build.sh" native "$src" "$nostrc" "$work/nostrc-static" "$work/build"
"$linux/produce.py" native "$src" "$work/build" "$nostrc" "$work/native" --fipsnode-revision "$fips_rev"
out=$work/out
mkdir "$out"
archive=metadesk-$tag-archlinux-$arch.tar.gz
# One command, so set -e sees a failed read as well as a failed write.
tar -C "$work/native" --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$SOURCE_DATE_EPOCH" \
    --use-compress-program='gzip -n' -cf "$out/$archive" tree
cp "$work/native/tree/usr/share/metadesk/metadesk-bundle.json" "$out/"

# makepkg refuses root; the builder's directory stays inside the container.
id builder > /dev/null 2>&1 || useradd -m builder
pkg=/home/builder/pkg
install -d -o builder "$pkg"
sum=$(sha256sum "$out/$archive" | cut -d ' ' -f 1)
upper=$(printf '%s' "$arch" | tr '[:lower:]' '[:upper:]')
sed -e "s/^pkgver=.*/pkgver=$pkgver/" -e "s/^_tag=.*/_tag=$tag/" -e "s/OWNER_SHA256_$upper/$sum/" \
    "$aur/PKGBUILD" > "$pkg/PKGBUILD"
# Those three lines carry these values (pkgver may already match the
# template's) and nothing else differs from the template.
grep -v -e '^pkgver=' -e '^_tag=' -e "OWNER_SHA256_$upper" "$aur/PKGBUILD" > "$work/PKGBUILD.template-rest"
grep -v -e '^pkgver=' -e '^_tag=' -e "^sha256sums_$arch=" "$pkg/PKGBUILD" > "$work/PKGBUILD.rendered-rest"
cmp "$work/PKGBUILD.template-rest" "$work/PKGBUILD.rendered-rest"
grep -qx "pkgver=$pkgver" "$pkg/PKGBUILD"
grep -qx "_tag=$tag" "$pkg/PKGBUILD"
grep -qx "sha256sums_$arch=('$sum')" "$pkg/PKGBUILD"
# makepkg uses a source already in place instead of downloading it.
cp "$out/$archive" "$pkg/"
chown -R builder "$pkg"
runuser -u builder -- sh -ec "cd $pkg && makepkg --verifysource && makepkg --cleanbuild --noconfirm"
cp "$pkg/PKGBUILD" "$pkg"/metadesk-bin-*.pkg.tar.* "$out/"
pacman -Qip "$out"/metadesk-bin-*.pkg.tar.* | sed -n 's/^Depends On *: //p' > "$out/requires.txt"
namcap "$pkg/PKGBUILD" > "$out/namcap-PKGBUILD.txt"
# namcap/sitecustomize.py makes namcap's library lookup work on aarch64 too.
PYTHONPATH=$aur/namcap namcap -i "$out"/metadesk-bin-*.pkg.tar.* > "$out/namcap-package.txt"
cat "$out/namcap-PKGBUILD.txt" "$out/namcap-package.txt"
# The recipe is clean. The package has no namcap error (among them a linked
# library whose package depends lacks), no architecture literal and no ELF
# file without full RELRO, and namcap could resolve every library it links.
[ ! -s "$out/namcap-PKGBUILD.txt" ]
# (if, not "! grep": set -e ignores a negated command.)
if grep -E ' E: |specific-host-type-used|lacks FULL RELRO|uninstalled dependency' "$out/namcap-package.txt"; then
    exit 1
fi
chmod -R a+rX "$out"
