#!/bin/sh
# Build nostrc's embeddable FIPS node (libfipsnode) as one static archive and
# install it, with its pkg-config file, into a new prefix (md-yqcl.5).
#
# The node comes from its own pinned nostrc revision: the archive carries
# private copies of the nostrc runtime it needs, so it does not have to match
# the revision metadesk's own nostrc libraries are built from.
# No Bluetooth transport: metadesk's node uses UDP only.
# Trusted source only; both outputs must be absent.
set -eu
[ "$#" = 3 ] || { echo 'usage: build-fipsnode.sh NOSTRC_FIPS_SOURCE NEW_BUILD NEW_INSTALL_PREFIX' >&2; exit 2; }
src=$(realpath "$1") out=$2 prefix=$3
[ ! -e "$out" ] && [ ! -e "$prefix" ] || { echo 'build and prefix must be new' >&2; exit 2; }
[ -f "$src/fipsd/include/fips/node.h" ] || { echo 'source has no fipsd/include/fips/node.h' >&2; exit 2; }
cmake -S "$src" -B "$out" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DNOSTR_WITH_GLIB=OFF \
  -DBUILD_FIPS=ON -DBUILD_APPS=OFF -DBUILD_GNOSTR_APP=OFF -DBUILD_NOSTR_GOBJECT=OFF -DBUILD_NOSTR_GTK=OFF \
  -DBUILD_TESTING=OFF -DBUILD_TESTING_FRAMEWORK=OFF -DBUILD_SIGNER_TESTS=OFF -DBUILD_BENCHMARKS=OFF \
  -DBUILD_RELAYD=OFF -DBUILD_GROUNDHOG=OFF -DBUILD_LIBHANAMI=OFF -DBUILD_LIBBLOSSOM=OFF \
  -DBUILD_LIBMARMOT=OFF -DBUILD_LIBPORTHOME=OFF -DBUILD_LIBVAULT=OFF -DBUILD_LIBVAULT_MARMOT=OFF \
  -DBUILD_MARMOT_GOBJECT=OFF -DBUILD_VAULTCTL=OFF -DSIGNET_ENABLE=OFF -DNOSTR_ENABLE_GI=OFF \
  -DFIPSD_ENABLE_BLE_BLUEZ=OFF
cmake --build "$out" -j2 --target fipsnode fipsnode_static_archive
cmake --install "$out/fipsd" --component fipsnode --prefix "$(realpath -m "$prefix")"
# Packages link the archive only: no shared node library to ship or to find.
rm -f "$prefix"/lib*/libfipsnode.so* "$prefix"/lib*/*/libfipsnode.so* \
      "$prefix"/lib*/pkgconfig/libfipsnode.pc "$prefix"/lib*/*/pkgconfig/libfipsnode.pc
pc=$(find "$prefix" -name libfipsnode-static.pc)
[ -n "$pc" ] && grep -q '^#define FIPS_NODE_ABI_VERSION' "$prefix/include/fips/node.h"
echo "$pc"
