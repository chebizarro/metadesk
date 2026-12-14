#!/bin/sh
# The embedded/daemon FIPS pairings against a real fipsd and its TUN device
# (md-yqcl.4), without root and without touching the machine's network: a
# rootless Podman container with no network of its own (loopback only), which
# borrows this machine's /usr read-only and gets CAP_NET_ADMIN and /dev/net/tun
# inside its private network namespace. Both daemons, both metadesk processes,
# the private relay and the throwaway signers run in that namespace.
#
#   tools/e2e/fips-mixed-daemon.sh BUILD_DIR FIPSD [LIBRARY_PATH]
#
# BUILD_DIR   a metadesk build with the embedded node (-Dfips_embedded=enabled)
# FIPSD       nostrc's fipsd binary, same revision as the build's libfipsnode
# LIBRARY_PATH  where libfipsnode and nostrc's libraries are, if not installed
# PODMAN_IMAGE  any image matching this machine's distribution (default
#               docker.io/library/ubuntu:24.04); only /etc and /tmp come from it
set -eu
[ $# -ge 2 ] || { sed -n '2,16p' "$0"; exit 2; }
build=$(cd "$1" && pwd)
fipsd=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
libs=${3:-}
tests=$(cd "$(dirname "$0")/../../tests" && pwd)
# One argument per mount, so that paths may contain spaces.
set -- -v "$build:$build:ro" -v "$tests:$tests:ro" -v "$(dirname "$fipsd"):$(dirname "$fipsd"):ro"
rest=$libs
while [ -n "$rest" ]; do
    dir=${rest%%:*}
    [ "$rest" = "$dir" ] && rest= || rest=${rest#*:}
    [ -n "$dir" ] || continue
    [ -d "$dir" ] || { echo "no such library directory: $dir" >&2; exit 2; }
    set -- "$@" -v "$dir:$dir:ro"
done
exec podman run --rm --network none --cap-add NET_ADMIN --device /dev/net/tun \
    -v /usr:/usr:ro -v /etc/ld.so.cache:/etc/ld.so.cache:ro -v /etc/alternatives:/etc/alternatives:ro \
    "$@" -e LD_LIBRARY_PATH="$libs" -e HOME=/tmp/home -e PYTHONDONTWRITEBYTECODE=1 \
    "${PODMAN_IMAGE:-docker.io/library/ubuntu:24.04}" \
    sh -c 'mkdir -p /tmp/home && exec python3 "$0" "$@"' \
    "$tests/fips_embed_session.py" "$build/metadesk-host" "$build/metadesk-client" \
    "$build/access_signer_fixture" "$build/test_fips_embed" mixed-daemon "$fipsd"
