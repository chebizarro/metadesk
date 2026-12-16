# shellcheck shell=sh
# Sourced by the producers that link the embedded FIPS node: build.sh here and
# ../flatpak/build-product.sh (AppImage and Flatpak clients). POSIX sh.

# use_fipsnode_prefix PREFIX: put the static node from build-fipsnode.sh on
# the pkg-config path. Refuses an archive that is not the one that script
# stamped. Sets fips_stamp and fips_archive.
use_fipsnode_prefix() {
    fips_prefix=$(realpath "$1")
    fips_pc=$(find "$fips_prefix" -name libfipsnode-static.pc | head -n 1)
    [ -f "$fips_pc" ] || { echo 'MD_FIPSNODE_PREFIX has no libfipsnode-static.pc' >&2; return 1; }
    PKG_CONFIG_PATH=$(dirname "$fips_pc")${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}
    export PKG_CONFIG_PATH
    fips_stamp=$fips_prefix/share/fipsnode
    fips_archive=$fips_prefix/$(cat "$fips_stamp/archive-path")
    (cd "$(dirname "$fips_archive")" && sha256sum -c --status "$fips_stamp/archive.sha256") ||
        { echo 'node archive does not match its provenance stamp' >&2; return 1; }
}

# keep_fipsnode_provenance BUILD: after meson setup, check that the stamped
# archive is the one on the link line (not merely one that was found), and
# leave its revision and notices in BUILD/fipsnode-provenance.
keep_fipsnode_provenance() {
    fips_linked=$(grep -o '[^ ]*/libfipsnode\.a' "$1/build.ninja" | sort -u)
    [ -n "$fips_linked" ] || { echo 'libmetadesk does not link a node archive' >&2; return 1; }
    for fips_a in $fips_linked; do
        [ "$(realpath "$fips_a")" = "$(realpath "$fips_archive")" ] ||
            { echo "links another node archive: $fips_a" >&2; return 1; }
    done
    cp -R "$fips_stamp" "$1/fipsnode-provenance"
}
