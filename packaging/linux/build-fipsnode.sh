#!/bin/sh
# Build nostrc's embeddable FIPS node (libfipsnode) as one static archive and
# install it, with its pkg-config file, into a new prefix (md-yqcl.5).
#
# The node comes from its own pinned nostrc revision: the archive carries
# private copies of the nostrc runtime it needs, so it does not have to match
# the revision metadesk's own nostrc libraries are built from.
# The BlueZ backend stays at nostrc's default (on where gio is found): at this
# revision fipsd's own sources get their GLib include path only through it.
# Trusted source only; both outputs must be absent.
set -eu
[ "$#" = 3 ] || { echo 'usage: build-fipsnode.sh NOSTRC_FIPS_SOURCE NEW_BUILD NEW_INSTALL_PREFIX' >&2; exit 2; }
src=$(realpath "$1") out=$2 prefix=$3
[ ! -e "$out" ] && [ ! -e "$prefix" ] || { echo 'build and prefix must be new' >&2; exit 2; }
[ -f "$src/fipsd/include/fips/node.h" ] || { echo 'source has no fipsd/include/fips/node.h' >&2; exit 2; }
# The source names its own revision; the prefix is stamped with it below.
rev=$(cat "$src/.nostrc-commit" 2>/dev/null || true)
printf '%s\n' "$rev" | grep -Eqx '[a-f0-9]{40}' || { echo 'source needs .nostrc-commit with a full git revision' >&2; exit 2; }
for notice in LICENSE third_party/lwip/COPYING tools/fips-vectors/LICENSE.upstream; do
    [ -f "$src/$notice" ] || { echo "source has no $notice" >&2; exit 2; }
done
cmake -S "$src" -B "$out" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DNOSTR_WITH_GLIB=OFF \
  -DBUILD_FIPS=ON -DBUILD_APPS=OFF -DBUILD_GNOSTR_APP=OFF -DBUILD_NOSTR_GOBJECT=OFF -DBUILD_NOSTR_GTK=OFF \
  -DBUILD_TESTING=OFF -DBUILD_TESTING_FRAMEWORK=OFF -DBUILD_SIGNER_TESTS=OFF -DBUILD_BENCHMARKS=OFF \
  -DBUILD_RELAYD=OFF -DBUILD_GROUNDHOG=OFF -DBUILD_LIBHANAMI=OFF -DBUILD_LIBBLOSSOM=OFF \
  -DBUILD_LIBMARMOT=OFF -DBUILD_LIBPORTHOME=OFF -DBUILD_LIBVAULT=OFF -DBUILD_LIBVAULT_MARMOT=OFF \
  -DBUILD_MARMOT_GOBJECT=OFF -DBUILD_VAULTCTL=OFF -DSIGNET_ENABLE=OFF -DNOSTR_ENABLE_GI=OFF
cmake --build "$out" -j2 --target fipsnode fipsnode_static_archive
cmake --install "$out/fipsd" --component fipsnode --prefix "$(realpath -m "$prefix")"
# Packages link the archive only: no shared node library to ship or to find.
rm -f "$prefix"/lib*/libfipsnode.so* "$prefix"/lib*/*/libfipsnode.so* \
      "$prefix"/lib*/pkgconfig/libfipsnode.pc "$prefix"/lib*/*/pkgconfig/libfipsnode.pc
pc=$(find "$prefix" -name libfipsnode-static.pc)
[ -f "$pc" ] || { echo 'install produced no single libfipsnode-static.pc' >&2; exit 1; }
grep -q '^#define FIPS_NODE_ABI_VERSION' "$prefix/include/fips/node.h" || { echo 'installed node.h names no ABI version' >&2; exit 1; }
archive=$(PKG_CONFIG_PATH=$(dirname "$pc") pkg-config --variable=libdir libfipsnode-static)/fipsnode-static/libfipsnode.a
[ -f "$archive" ] || archive=$(find "$prefix" -name 'libfipsnode*.a' | head -n 1)
[ -f "$archive" ] || { echo 'install produced no node archive' >&2; exit 1; }
PKG_CONFIG_PATH=$(dirname "$pc") pkg-config --static --libs libfipsnode-static > /dev/null
# Provenance travels with the prefix: the revision, the archive it names and
# the notices of what the archive contains. build.sh and produce.py read
# these, never a source tree named separately.
stamp="$prefix/share/fipsnode"
mkdir -p "$stamp"
printf '%s\n' "$rev" > "$stamp/nostrc-revision"
(cd "$(dirname "$archive")" && sha256sum "$(basename "$archive")") > "$stamp/archive.sha256"
realpath --relative-to="$prefix" "$archive" > "$stamp/archive-path"
cp "$src/LICENSE" "$stamp/nostrc-fipsnode-LICENSE"
cp "$src/third_party/lwip/COPYING" "$stamp/lwip-COPYING"
# libfips-core is a C port of github.com/jmcorgan/fips (MIT).
cp "$src/tools/fips-vectors/LICENSE.upstream" "$stamp/fips-upstream-LICENSE"
echo "$pc"
