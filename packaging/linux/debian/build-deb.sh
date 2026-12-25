#!/bin/sh
# Stage is produce.py native OUTPUT/tree. Requires dpkg-dev, binutils, gzip.
# Makes metadesk (host and client) and, if the stage has the Manager,
# metadesk-manager: a machine that only hosts needs no GTK.
set -eu
[ "$#" = 3 ] || { echo 'usage: build-deb.sh TREE VERSION NEW_OUTPUT' >&2; exit 2; }
tree=$(realpath "$1") version=$2 out=$3
[ ! -e "$out" ] || { echo 'output must be new' >&2; exit 2; }
case "$version" in *[!0-9A-Za-z.+~-]*|'') exit 2;; esac
mkdir -p "$out"
out=$(realpath "$out")
root="$out/root"
cp -a "$tree" "$root"
rm -f "$root/SHA256SUMS" # of the whole stage; each package gets its md5sums
mkdir "$out/debian"
printf 'Source: metadesk\n' > "$out/debian/control"
cd "$out"
arch=$(dpkg --print-architecture)

# shlibs ELF...: the libraries they need, as package dependencies. From
# dpkg's distro shlibs/symbols database; never hard-code SONAME packages.
shlibs() {
    deps=$(dpkg-shlibdeps -O -l"$root/usr/lib/metadesk" "$@" | sed -n 's/^shlibs:Depends=//p')
    [ -n "$deps" ] || { echo 'empty shlibs dependencies' >&2; exit 1; }
}

# pack ROOT NAME: control fields specific to the package come on stdin.
pack() {
    doc=$1/usr/share/doc/$2
    mkdir -p "$1/DEBIAN" "$doc"
    # Copyright includes the complete project license and dependency boundary.
    mv "$doc/LICENSE" "$doc/copyright"
    printf 'metadesk (%s) unstable; urgency=medium\n\n  * Local native packaging build.\n\n -- Chris Daley <chebizarro@gmail.com>  Sun, 22 Nov 2026 00:00:00 +0000\n' "$version" | gzip -n -9 > "$doc/changelog.Debian.gz"
    for page in "$1"/usr/share/man/man1/*.1; do gzip -n -9 "$page"; done
    {
        printf 'Package: %s\nVersion: %s\nArchitecture: %s\n' "$2" "$version" "$arch"
        [ "$2" = metadesk ] || printf 'Source: metadesk\n'
        printf 'Maintainer: Chris Daley <chebizarro@gmail.com>\nPriority: optional\n'
        printf 'Homepage: https://github.com/chebizarro/metadesk\nInstalled-Size: %s\n' "$(du -sk "$1/usr" | cut -f1)"
        cat
    } > "$1/DEBIAN/control"
    (cd "$1" && find . -path ./DEBIAN -prune -o -type f -printf '%P\0' | sort -z | xargs -0 md5sum) > "$1/DEBIAN/md5sums"
    chmod -R go-w "$1"
    dpkg-deb --root-owner-group --build "$1" "$out/${2}_${version}_${arch}.deb"
}

if [ -x "$root/usr/bin/metadesk-manager" ]; then
    mroot=$out/manager-root
    for file in bin/metadesk-manager share/man/man1/metadesk-manager.1 \
        share/applications/org.metadesk.Manager.desktop share/metainfo/org.metadesk.Manager.metainfo.xml \
        share/icons/hicolor/scalable/apps/org.metadesk.Manager.svg \
        share/glib-2.0/schemas/org.metadesk.Manager.gschema.xml; do
        mkdir -p "$(dirname "$mroot/usr/$file")"
        mv "$root/usr/$file" "$mroot/usr/$file"
    done
    find "$root/usr/share" -depth -type d -empty -delete
    mkdir -p "$mroot/usr/share/doc/metadesk-manager"
    cp "$root/usr/share/doc/metadesk/LICENSE" "$mroot/usr/share/doc/metadesk-manager/"
    # The Manager uses libmetadesk's private interfaces: same build only.
    printf 'libmetadesk 0 metadesk (= %s)\n' "$version" > "$out/debian/shlibs.local"
    shlibs -e"$mroot/usr/bin/metadesk-manager"
    rm "$out/debian/shlibs.local"
    pack "$mroot" metadesk-manager <<EOF
Section: gnome
Depends: $deps
Breaks: metadesk (<< 0.1.0~alpha.6~)
Replaces: metadesk (<< 0.1.0~alpha.6~)
Description: Graphical manager for Metadesk hosts, accounts and access
 Connect to saved hosts, choose signer accounts and relays, and approve or
 end remote sessions on this computer.
EOF
fi

mkdir "$root/DEBIAN" # tells dpkg-shlibdeps that libmetadesk is in this package
shlibs -e"$root/usr/bin/metadesk-host" -e"$root/usr/bin/metadesk-client" \
    -e"$root/usr/lib/metadesk/libmetadesk.so.0.1.0"
# Require the host ELF to contribute the distro-native PNG dependency
# (e.g. libpng16-16 or libpng16-16t64).
printf '%s\n' "$deps" | grep -Eq '(^|, )libpng16-16(t64)?([ ,]|$)' || {
    echo "missing libpng runtime dependency in metadesk control" >&2; exit 1;
}
printf '%s\n' "$deps" | grep -Eq '(^|, )libvterm0([ ,]|$)' || {
    echo "missing libvterm runtime dependency in metadesk control" >&2; exit 1;
}
for audio_dep in 'libopus0' 'libogg0' 'libswresample[0-9]+(t64)?' 'libspeexdsp1'; do
    printf '%s\n' "$deps" | grep -Eq "(^|, )${audio_dep}([ ,]|$)" || {
        echo "missing audio runtime dependency matching $audio_dep in metadesk control" >&2; exit 1;
    }
done
pack "$root" metadesk <<EOF
Section: net
Depends: $deps
Recommends: pipewire, xdg-desktop-portal
Suggests: metadesk-manager, fipsd
Description: Nostr-native desktop host and video client
 Desktop accessibility, authenticated remote control and low-latency video.
 Uses system FFmpeg; Cisco OpenH264 is optional and never bundled.
EOF
