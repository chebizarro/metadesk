#!/bin/sh
# Build shared avcodec/avutil, desktop host resampling, and native H.264 decode/parser and platform encoders.
# Usage: build-minimal-lgpl.sh macos|windows|container|flatpak SOURCE OUTPUT
# SOURCE: clean, already extracted, pinned FFmpeg source (not downloaded here).
# OUTPUT: NEW absolute directory OUTSIDE SOURCE and the metadesk worktree.
# Installed libraries: OUTPUT/install; logs/config: OUTPUT/build, OUTPUT/*.txt.
# Native builds by default. Cross builds: MD_FFMPEG_TARGET_OS, MD_FFMPEG_ARCH,
# MD_FFMPEG_CROSS_PREFIX; CC/AR/PKG_CONFIG select the toolchain. Header/library
# search paths: MD_FFMPEG_CFLAGS / MD_FFMPEG_LDFLAGS. No arbitrary configure flags.
# Windows needs nv-codec-headers + AMF headers + Media Foundation SDK; oneVPL/QSV only on x86/x86_64.
# Linux needs nv-codec-headers + AMF headers + libva/libdrm; oneVPL/QSV only on x86/x86_64.
set -eu
fail() { echo "$*" >&2; exit 1; }
[ "$#" = 3 ] || fail "usage: $0 macos|windows|container|flatpak SOURCE OUTPUT"
profile=$1
source=$(cd "$2" && pwd -P)
[ -f "$source/configure" ] || fail "not an FFmpeg source directory: $source"
[ ! -e "$source/ffbuild/config.mak" ] || fail "use a clean, unconfigured source tree"
case "$3" in /*) ;; *) fail "OUTPUT must be absolute" ;; esac
[ ! -e "$3" ] || fail "OUTPUT must not exist: $3"
script_dir=$(cd "$(dirname "$0")" && pwd -P)
encoders=$("$script_dir/profile-encoders.sh" "$profile")
# Resolve the parent before creating anything (including symlink components).
parent=$(cd "$(dirname "$3")" && pwd -P)
out=$parent/$(basename "$3")
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
case "$out/" in "$source/"*|"$repo/"*) fail "OUTPUT must be outside both source trees" ;; esac
mkdir "$out"
mkdir "$out/build"
# Patch a private source copy, never the caller's pristine pinned source tree.
# Keep the applied patch alongside the build receipt for source redistribution.
build_source=$source
if [ "$profile" = macos ]; then
    cp -R "$source" "$out/source"
    mkdir "$out/patches"
    name=0002-vt-live-rate.patch
    cp "$script_dir/patches/$name" "$out/patches/"
    if ! patch --batch --forward --fuzz=0 -p1 -d "$out/source" \
        < "$out/patches/$name" > "$out/patches.txt" 2>&1; then
        cat "$out/patches.txt" >&2
        fail "VideoToolbox live rate patch failed; use the vetted FFmpeg revision or review the patch"
    fi
    build_source=$out/source
elif [ "$profile" = windows ]; then
    cp -R "$source" "$out/source"
    mkdir "$out/patches"
    cp "$repo/packaging/ffmpeg/patches/0001-mf-low-latency-vt-bool.patch" "$out/patches/"
    if ! patch --batch --forward --fuzz=0 -p1 -d "$out/source" \
        < "$out/patches/0001-mf-low-latency-vt-bool.patch" > "$out/patches.txt" 2>&1; then
        cat "$out/patches.txt" >&2
        fail "MF low-latency patch failed; use the vetted FFmpeg revision or review the patch"
    fi
    cp "$repo/packaging/ffmpeg/patches/0002-mf-live-mean-bitrate.patch" "$out/patches/"
    if ! patch --batch --forward --fuzz=0 -p1 -d "$out/source" \
        < "$out/patches/0002-mf-live-mean-bitrate.patch" >> "$out/patches.txt" 2>&1; then
        cat "$out/patches.txt" >&2
        fail "MF live bitrate patch failed; use the vetted FFmpeg revision or review the patch"
    fi
    build_source=$out/source
fi
prefix=$out/install
set -- --prefix="$prefix" --disable-everything --disable-autodetect \
    --disable-gpl --disable-nonfree --disable-version3 \
    --enable-shared --disable-static --disable-programs --disable-doc \
    --disable-avdevice --disable-avfilter --disable-avformat \
    --disable-swresample --disable-swscale --enable-avcodec --enable-avutil \
    --enable-decoder=h264 --enable-parser=h264 --enable-encoder="$encoders"
case "$profile" in
    macos) set -- "$@" --enable-swresample --enable-videotoolbox ;;
    windows) set -- "$@" --enable-swresample --enable-ffnvcodec --enable-nvenc --enable-amf \
        --enable-mediafoundation --enable-d3d11va ;;
    container|flatpak) set -- "$@" --enable-ffnvcodec --enable-nvenc --enable-amf \
        --enable-vaapi --enable-libdrm ;;
esac
case ",$encoders," in
    *,h264_qsv,*) set -- "$@" --enable-libvpl ;;
    *) set -- "$@" --disable-libvpl ;;
esac
[ -z "${MD_FFMPEG_TARGET_OS:-}" ] || set -- "$@" --target-os="$MD_FFMPEG_TARGET_OS"
[ -z "${MD_FFMPEG_ARCH:-}" ] || set -- "$@" --arch="$MD_FFMPEG_ARCH"
[ -z "${MD_FFMPEG_CROSS_PREFIX:-}" ] || set -- "$@" --enable-cross-compile --cross-prefix="$MD_FFMPEG_CROSS_PREFIX"
[ -z "${CC:-}" ] || set -- "$@" --cc="$CC"
[ -z "${AR:-}" ] || set -- "$@" --ar="$AR"
[ -z "${PKG_CONFIG:-}" ] || set -- "$@" --pkg-config="$PKG_CONFIG"
[ -z "${MD_FFMPEG_CFLAGS:-}" ] || set -- "$@" --extra-cflags="$MD_FFMPEG_CFLAGS"
[ -z "${MD_FFMPEG_LDFLAGS:-}" ] || set -- "$@" --extra-ldflags="$MD_FFMPEG_LDFLAGS"
# One argument per line, preserving paths with spaces; retain with source package.
printf '%s\n' "$build_source/configure" "$@" > "$out/configure-args.txt"
printf '%s\n' "$profile" > "$out/profile.txt"
printf '%s\n' "$encoders" > "$out/encoders.txt"
cd "$out/build"
if ! "$build_source/configure" "$@" > "$out/configure.txt" 2>&1; then
    cat "$out/configure.txt" >&2
    fail "configure failed; see $out/build/ffbuild/config.log"
fi
cat "$out/configure.txt"
grep -qx 'License: LGPL version 2.1 or later' "$out/configure.txt" || fail "not LGPL-2.1-or-later"
case "$profile" in
    macos|windows) grep -qx "#define CONFIG_SWRESAMPLE 1" config.h || fail "missing libswresample" ;;
esac
# FFmpeg may warn and silently disable an explicitly requested codec. Fail closed.
for feature in H264_DECODER H264_PARSER $(printf '%s' "$encoders" | tr ',' ' ' | tr '[:lower:]' '[:upper:]' | sed 's/[^ ]*/&_ENCODER/g'); do
    grep -qx "#define CONFIG_${feature} 1" config_components.h || fail "missing $feature"
done
for feature in GPL NONFREE VERSION3 LIBX264 LIBOPENH264; do
    grep -qx "#define CONFIG_${feature} 0" config.h || fail "unexpected $feature"
done
make -j "${MD_FFMPEG_JOBS:-2}" > "$out/build.txt" 2>&1 || { tail -60 "$out/build.txt" >&2; fail "build failed"; }
make install > "$out/install.txt" 2>&1 || { tail -60 "$out/install.txt" >&2; fail "install failed"; }
cp "$source/COPYING.LGPLv2.1" "$prefix/"
printf '\nBuilt %s: LGPL-2.1-or-later; decoder/parser=h264; encoders=%s\n' "$prefix" "$encoders"
