#!/bin/sh
# As root in a disposable container of the Debian or Ubuntu release the package
# is for: a .deb links that release's own FFmpeg and other libraries, so one
# release's package does not fit another (md-ecrc).
set -eu
[ "$#" = 6 ] || { echo 'usage: build-in-container.sh SOURCE NOSTRC NOSTRC_FIPS FIPS_REVISION VERSION NEW_WORK' >&2; exit 2; }
src=$(realpath "$1") nostrc=$(realpath "$2") fips=$(realpath "$3") fips_rev=$4 version=$5 work=$6
mkdir "$work"
export DEBIAN_FRONTEND=noninteractive
apt-get update --error-on=any
# shellcheck disable=SC2046 # a list of package names
apt-get install -y --no-install-recommends git python3 dpkg-dev lintian \
    libgtk-4-dev libadwaita-1-dev libgdk-pixbuf-2.0-dev libqrencode-dev libzbar-dev \
    $(cat "$src/packaging/linux/debian/build-packages.txt")
# The checkout belongs to the caller, not to this root.
git config --global --add safe.directory '*'
linux=$src/packaging/linux
"$linux/build-nostrc.sh" "$nostrc" "$work/nostrc-build"
"$linux/static-json.py" "$work/nostrc-build" "$work/nostrc-static"
"$linux/build-fipsnode.sh" "$fips" "$work/fipsnode-build" "$work/fipsnode-prefix"
MD_NATIVE_MANAGER=true MD_FIPSNODE_PREFIX="$work/fipsnode-prefix" \
    "$linux/build.sh" native "$src" "$nostrc" "$work/nostrc-static" "$work/build"
"$linux/produce.py" native "$src" "$work/build" "$nostrc" "$work/native" --fipsnode-revision "$fips_rev"
"$linux/debian/build-deb.sh" "$work/native/tree" "$version" "$work/deb"
lintian --allow-root "$work/deb/"*.deb
