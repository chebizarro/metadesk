#!/bin/sh
# md-kb7 macOS prototype: build metadesk, stage an install tree, bundle it into
# self-contained app bundles, verify them, and (optionally) wrap them in a .dmg.
#
#   packaging/macos/build-app.sh NOSTRC_ROOT NOSTRC_BUILD_DIR OUTPUT [MESON_OPTION...]
#
# OUTPUT must not exist and must be outside the source tree. NOSTRC_BUILD_DIR is
# a nostrc CMake build with the libraries metadesk links (docs/build-signers.md).
# Signing: MD_CODESIGN_IDENTITY (default '-' = ad-hoc). Setting a Developer ID
# identity enables the hardened runtime. MD_DMG=1 also produces a .dmg.
# MD_FFMPEG_PREFIX selects a build-minimal-lgpl.sh install prefix (optional).
# MD_BUILD_JOBS limits compile parallelism (default: Meson's).
set -eu
[ "$#" -ge 3 ] || { echo "usage: $0 NOSTRC_ROOT NOSTRC_BUILD_DIR OUTPUT [MESON_OPTION...]" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
nostrc=$(cd "$1" && pwd)
nostrc_build=$(cd "$2" && pwd)
[ ! -e "$3" ] || { echo "output must not exist: $3" >&2; exit 2; }
mkdir -p "$3"
out=$(cd "$3" && pwd)
# Meson refuses include directories inside its own source tree (nostrc_root).
case "$out/" in "$src"/*) echo "output must be outside the source tree" >&2; rmdir "$out"; exit 2 ;; esac
shift 3

# A private source-built closure takes precedence over every host pkg-config
# directory. MD_FFMPEG_PREFIX remains supported for the prototype profile.
if [ -n "${MD_DEPS_PREFIX:-}" ]; then
    [ -z "${MD_FFMPEG_PREFIX:-}" ] || { echo "do not mix MD_DEPS_PREFIX and MD_FFMPEG_PREFIX" >&2; exit 1; }
    unset CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH LIBRARY_PATH CPPFLAGS \
        DYLD_LIBRARY_PATH DYLD_FALLBACK_LIBRARY_PATH PKG_CONFIG_SYSROOT_DIR CMAKE_PREFIX_PATH
    MD_DEPS_PREFIX=$(cd "$MD_DEPS_PREFIX" && pwd -P)
    export PKG_CONFIG_PATH=
    export PKG_CONFIG_LIBDIR="$MD_DEPS_PREFIX/lib/pkgconfig"
    export MACOSX_DEPLOYMENT_TARGET=13.0 MD_MACOS_MIN=13.0
    export CFLAGS="-I$MD_DEPS_PREFIX/include -mmacosx-version-min=13.0"
    export CXXFLAGS="$CFLAGS"
    export OBJCFLAGS="$CFLAGS"
    export LDFLAGS="-L$MD_DEPS_PREFIX/lib"
    set -- "-Dmacos_deps_prefix=$MD_DEPS_PREFIX" "$@"
    [ -f "$MD_DEPS_PREFIX/lib/pkgconfig/libfipsnode-static.pc" ] || {
        echo 'the release dependency prefix must contain libfipsnode-static' >&2; exit 1;
    }
fi
if [ -n "${MD_FFMPEG_PREFIX:-}" ]; then
    MD_FFMPEG_PREFIX=$(cd "$MD_FFMPEG_PREFIX" && pwd -P)
    export PKG_CONFIG_PATH="$MD_FFMPEG_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    for lib in libavcodec libavutil libswresample; do
        selected=$(pkg-config --variable=prefix "$lib")
        [ "$selected" = "$MD_FFMPEG_PREFIX" ] || { echo "$lib not from MD_FFMPEG_PREFIX" >&2; exit 1; }
    done
fi

identity=${MD_CODESIGN_IDENTITY:--}
version=$(meson introspect --projectinfo "$src/meson.build" | python3 -c 'import json,sys; print(json.load(sys.stdin)["version"])')
rev=$(git -C "$src" rev-parse --short=12 HEAD)
git -C "$src" diff --quiet HEAD -- . ':!.beads' || rev="$rev-dirty"
if [ -f "$nostrc/SOURCE_REVISION" ]; then
    nostrc_rev=$(cat "$nostrc/SOURCE_REVISION")
else
    nostrc_rev=$(git -C "$nostrc" rev-parse --short=12 HEAD)
fi

meson setup "$out/build" "$src" --buildtype=release --prefix=/opt/metadesk \
    "-Drelease_tag=${MD_RELEASE_TAG:-}" \
    -Dclient=true -Dscreenshot=enabled -Dshell=enabled -Daudio=enabled -Dsigner_nip5f=true -Dsigner_nip46=true -Dstorage_profile=native \
    -Dnostrc_discovery=build-tree -Dnostrc_root="$nostrc" -Dnostrc_build_dir="$nostrc_build" "$@" \
    -Dfips_embedded=enabled -Dfips_embedded_link=static
meson compile -C "$out/build" ${MD_BUILD_JOBS:+-j "$MD_BUILD_JOBS"}
meson install -C "$out/build" --destdir "$out/stage" --quiet
MD_EXPECT_FIPS_NODE=1 "$here/check-install.sh" "$out/stage/opt/metadesk"

# Homebrew's sdl2 is sdl2-compat, which dlopens SDL3 at SDL_Init time. The
# link closure cannot see it, so it is declared explicitly (contract: enumerate
# dlopen features rather than trusting the linker view).
dlopen_args=
sdl2_lib=$(pkg-config --variable=libdir sdl2)/libSDL2-2.0.0.dylib
if [ -f "$sdl2_lib" ] && strings "$sdl2_lib" | grep -q '^@loader_path/libSDL3.dylib$'; then
    sdl3_lib=$(pkg-config --variable=libdir sdl3)/libSDL3.dylib
    [ -f "$sdl3_lib" ] || { echo "sdl2-compat needs SDL3, not found" >&2; exit 1; }
    dlopen_args="--dlopen libSDL3.dylib=$sdl3_lib"
fi

# Build-tree rpaths are the producer's link view; installed images lost them.
manager_build="$out/build/src/macos_manager"
set -- "$out/build/metadesk-client" "$out/build/metadesk-host" "$out/build/libmetadesk.0.dylib"
if [ -x "$manager_build/metadesk-macos-manager" ]; then
    set -- "$@" "$manager_build/metadesk-macos-manager"
fi
search_args=
for rp in $(otool -l "$@" |
            awk '/cmd LC_RPATH/{getline; getline; print $2}' | sort -u); do
    case "$rp" in @*) ;; *) search_args="$search_args --search $rp" ;; esac
done

hardened=
[ "$identity" = - ] || hardened=--hardened-runtime
build_bundle() {
    app=$1; shift
    # shellcheck disable=SC2086 # intentional word splitting of optional args
    python3 "$here/bundle_app.py" --stage "$out/stage/opt/metadesk" --out "$app" \
        --version "$version" --source-rev "$rev" --nostrc-rev "$nostrc_rev" \
        --sign-identity "$identity" $hardened $dlopen_args $search_args "$@"
    if [ -n "${MD_DEPS_PREFIX:-}" ]; then
        deps=$(dirname "$MD_DEPS_PREFIX")
        resources="$app/Contents/Resources"
        cp "$deps/deps.lock.json" "$resources/"
        cp -R "$deps/licenses" "$resources/"
        cp "$src/THIRD_PARTY_NOTICES.md" "$src/LICENSE" "$resources/"
        mkdir -p "$resources/licenses/imgui"
        cp "$src/imgui_vendor/LICENSE.txt" "$resources/licenses/imgui/"
        # Resources were added after bundling: re-seal using the same identity.
        if [ "$identity" = - ]; then
            codesign --force --sign "$identity" "$app"
        else
            codesign --force --sign "$identity" --options runtime --timestamp "$app"
        fi
    fi
    "$here/verify-app.sh" "$app"
}

set -- Metadesk.app
build_bundle "$out/$1"
python3 "$src/packaging/smoke-audio.py" "$out/$1/Contents/MacOS/metadesk-host"
if [ -x "$manager_build/metadesk-macos-manager" ]; then
    manager_name=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleName' "$manager_build/Info.plist").app
    build_bundle "$out/$manager_name" --manager-plist "$manager_build/Info.plist"
    set -- "$@" "$manager_name"
fi
if [ "${MD_DMG:-0}" = 1 ]; then
    "$here/make-dmg.sh" "$out/$1" "$out/Metadesk-$version.dmg" "${2:+$out/$2}"
fi
(cd "$out" && find "$@" -type f -print0 | sort -z | xargs -0 shasum -a 256 >SHA256SUMS
 [ ! -f "Metadesk-$version.dmg" ] || shasum -a 256 "Metadesk-$version.dmg" >>SHA256SUMS)
echo "Built $out/Metadesk.app ($rev, nostrc $nostrc_rev, signed with '$identity')"
