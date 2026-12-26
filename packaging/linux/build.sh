#!/bin/sh
# Trusted sources/build inputs only. All outputs must initially be absent.
set -eu
[ "$#" = 5 ] || { echo 'usage: build.sh native|oci SOURCE NOSTRC_SOURCE NOSTRC_BUILD NEW_BUILD' >&2; exit 2; }
mode=$1 src=$(realpath "$2") nostrc=$(realpath "$3") nb=$(realpath "$4") build=$5
[ ! -e "$build" ] || { echo 'build must be new' >&2; exit 2; }
manager=false
case "$mode" in
  native) prefix=/usr; libdir=lib/metadesk; client=true; native_rpath=true
    # Installed by the OS package manager: local secrets go to the OS secure
    # store, with the owner-only file as fallback on hosts without one.
    storage=native
    screenshot=enabled
    shell=enabled
    audio=enabled
    # Without libei a host cannot be controlled in a Wayland session. Left on
    # auto, a producer that lacks it would drop that without a word.
    portal_input=enabled
    # The session's D-Bus signer (Grotto and others).
    nip55l=true
    manager=${MD_NATIVE_MANAGER:-false}
    case "$manager" in true|false) ;; *) exit 2 ;; esac
    # Full RELRO whatever the distribution's compiler defaults to (Arch's
    # adds only partial RELRO outside makepkg; md-njz4). produce.py checks it.
    export LDFLAGS="${LDFLAGS:+$LDFLAGS }-Wl,-z,relro,-z,now"
    ;;
  oci) prefix=/opt/metadesk; libdir=lib; client=false; native_rpath=false
    storage=portable
    screenshot=disabled
    shell=disabled
    audio=disabled
    portal_input=auto
    nip55l=false
    : "${MD_FFMPEG_PREFIX:?OCI requires private minimal LGPL FFmpeg}"
    export PKG_CONFIG_PATH="$MD_FFMPEG_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    export LD_LIBRARY_PATH="$MD_FFMPEG_PREFIX/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    python3 - "$src" "${build}-codec-probe" <<'PYCODE'
import shlex
import platform
import os
from pathlib import Path
import subprocess
import sys
prefix = Path(os.environ['MD_FFMPEG_PREFIX']).resolve()
for module in ('libavcodec', 'libavutil'):
    for variable, expected in (('prefix', prefix), ('libdir', prefix / 'lib'), ('includedir', prefix / 'include')):
        actual = Path(subprocess.check_output(['pkg-config', '--variable=' + variable, module], text=True).strip()).resolve()
        if actual != expected:
            raise ValueError(f'private {module} {variable}: {actual} != {expected}')
flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', '--libs', 'libavcodec', 'libavutil'], text=True))
subprocess.run(['cc', sys.argv[1] + '/packaging/ffmpeg/verify-codecs.c', *flags, '-o', sys.argv[2]], check=True)
encoders = subprocess.check_output([sys.argv[1] + '/packaging/ffmpeg/profile-encoders.sh', 'container', platform.machine()], text=True).strip().split(',')
subprocess.run([sys.argv[2], *encoders], check=True)
PYCODE
    ;;
  *) exit 2 ;;
esac
# The embedded FIPS node (md-yqcl.5): the static archive from
# build-fipsnode.sh, linked into libmetadesk, so the package runs FIPS
# sessions with no fipsd. Native packages always carry it.
fips=enabled
if [ -n "${MD_FIPSNODE_PREFIX:-}" ]; then
    # shellcheck source=packaging/linux/fipsnode-prefix.sh
    . "$src/packaging/linux/fipsnode-prefix.sh"
    use_fipsnode_prefix "$MD_FIPSNODE_PREFIX" || exit 2
elif [ "$mode" = oci ]; then
    # Host-only agent image: mesh is provided by the separate fipsd sidecar.
    fips=disabled
else
    echo 'native packages need MD_FIPSNODE_PREFIX (packaging/linux/build-fipsnode.sh)' >&2; exit 2
fi
meson setup "$build" "$src" --prefix="$prefix" --libdir="$libdir" \
  "-Drelease_tag=${MD_RELEASE_TAG:-}" \
  --buildtype=release -Dclient="$client" -Dmanager="$manager" -Dsigner_nip5f=true -Dsigner_nip46=true -Dsigner_nip55l="$nip55l" \
  -Dfips_embedded="$fips" -Dfips_embedded_link=static -Dportal_input="$portal_input" -Dscreenshot="$screenshot" -Dshell="$shell" -Daudio="$audio" \
  -Dlinux_package_rpath="$native_rpath" -Dstorage_profile="$storage" -Dnostrc_discovery=build-tree -Dnostrc_root="$nostrc" -Dnostrc_build_dir="$nb"
# produce.py takes the node's revision and notices from what this leaves.
[ "$fips" = disabled ] || keep_fipsnode_provenance "$build"
if [ "$client" = true ]; then
    set -- metadesk-host metadesk-client
    if [ "$manager" = true ]; then set -- "$@" metadesk-manager; fi
    meson compile -C "$build" -j2 "$@"
else
    meson compile -C "$build" -j2 metadesk-host
fi
