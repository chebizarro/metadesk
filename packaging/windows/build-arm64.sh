#!/bin/bash
# Native MSYS2 CLANGARM64. Inputs are pinned, pristine source directories from
# fetch-sources.py; output must be NEW and outside all source trees.
set -euo pipefail
if [ "$#" -lt 2 ] || [ "$#" -gt 3 ] || { [ "$#" = 3 ] && [ "$3" != --compile-only ]; }; then
  echo "usage: $0 INPUTS NEW_OUTPUT [--compile-only]" >&2
  exit 2
fi
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
inputs=$(cd "$1" && pwd -P)
[ ! -e "$2" ] || { echo 'output exists' >&2; exit 2; }
out=$(realpath -m "$2")
case "$out/" in "$repo/"*|"$inputs/"*) echo 'output must be outside sources' >&2; exit 2;; esac
[ "${MSYSTEM:-}" = CLANGARM64 ] || { echo 'Use CLANGARM64 shell' >&2; exit 2; }
cmp "$inputs/sources.lock.json" "$repo/packaging/windows/sources.lock.json" || {
  echo 'inputs do not match the reviewed Windows source lock' >&2; exit 2;
}
mkdir -p "$out"
# The qualified private FFmpeg profile supplies swresample; these three
# libraries come from the version-checked MSYS2 runtime policy.
for lib in opus ogg speexdsp; do
  pkg-config --exists "$lib" || { echo "missing CLANGARM64 dependency: $lib" >&2; exit 1; }
done
# Copy inputs so CMake never writes generated headers into the pinned trees.
cp -R "$inputs/nostrc" "$out/nostrc"
# Both the SDK and fipsnode's private NIP-11 copy use the app-local trust file.
patch --batch --forward -p1 -d "$out/nostrc" < "$repo/packaging/windows/patches/0001-nip11-use-windows-ca.patch"
cp -R "$inputs/secp256k1" "$out/secp256k1"
cmake -S "$out/secp256k1" -B "$out/secp-build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$(cygpath -m "$out/secp-install")" \
  -DBUILD_SHARED_LIBS=OFF -DSECP256K1_ENABLE_MODULE_RECOVERY=ON \
  -DSECP256K1_BUILD_TESTS=OFF -DSECP256K1_BUILD_EXHAUSTIVE_TESTS=OFF \
  -DSECP256K1_BUILD_BENCHMARK=OFF -DSECP256K1_BUILD_EXAMPLES=OFF
cmake --build "$out/secp-build" -j2
cmake --install "$out/secp-build"
# libvterm (MIT) for the host PTY service and viewer terminal pane: built
# privately from the same reviewed archive as the macOS and Flatpak producers
# and linked statically, so the build does not depend on the VM's packages.
# The release archive carries its generated encoding tables; no libtool/perl.
mkdir -p "$out/vterm-obj" "$out/vterm-install/include" "$out/vterm-install/lib/pkgconfig"
for src in "$inputs"/libvterm/src/*.c; do
  cc -O2 -std=c99 -Wall -I"$inputs/libvterm/include" -c "$src" -o "$out/vterm-obj/$(basename "$src" .c).o"
done
llvm-ar rcs "$out/vterm-install/lib/libvterm.a" "$out"/vterm-obj/*.o
cp "$inputs/libvterm/include/vterm.h" "$inputs/libvterm/include/vterm_keycodes.h" "$out/vterm-install/include/"
sed -e "s|@LIBDIR@|$(cygpath -m "$out/vterm-install/lib")|" -e "s|@INCDIR@|$(cygpath -m "$out/vterm-install/include")|" \
  "$inputs/libvterm/vterm.pc.in" > "$out/vterm-install/lib/pkgconfig/vterm.pc"
mkdir -p "$out/headers"
cp -R "$inputs/amf/amf/public/include" "$out/headers/AMF"
cp -R "$inputs/nv-codec-headers" "$out/nv-codec-headers"
make -C "$out/nv-codec-headers" PREFIX="$out/headers" install
CC=cc AR=llvm-ar MD_FFMPEG_JOBS=2 MD_FFMPEG_ARCH=aarch64 MD_FFMPEG_TARGET_OS=mingw32 \
  PKG_CONFIG_PATH="$out/headers/lib/pkgconfig" MD_FFMPEG_CFLAGS="-I$out/headers" \
  sh "$repo/packaging/ffmpeg/build-minimal-lgpl.sh" windows "$inputs/ffmpeg" "$out/ffmpeg"
export PKG_CONFIG_PATH="$out/secp-install/lib/pkgconfig:$out/ffmpeg/install/lib/pkgconfig:$out/vterm-install/lib/pkgconfig"
cmake -S "$out/nostrc" -B "$out/nostrc/build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
  -DCMAKE_C_FLAGS=-DSECP256K1_STATIC -DCMAKE_CXX_FLAGS=-DSECP256K1_STATIC \
  -DCMAKE_PREFIX_PATH="$(cygpath -m "$out/secp-install")" \
  -DBUILD_TESTING=OFF -DBUILD_TESTING_FRAMEWORK=OFF \
  -DBUILD_SIGNER_TESTS=OFF -DLIBNOSTR_BUILD_TESTS=OFF \
  -DBUILD_APPS=OFF -DBUILD_NOSTR_GOBJECT=OFF -DBUILD_NOSTR_GTK=OFF \
  -DBUILD_LIBBLOSSOM=OFF -DBUILD_LIBPORTHOME=OFF \
  -DBUILD_LIBVAULT=OFF -DBUILD_LIBVAULT_MARMOT=OFF \
  -DBUILD_NATIVE_HOST=OFF -DBUILD_WINDOWS_INSTALLER=OFF \
  -DBUILD_LIBMARMOT=OFF -DBUILD_MARMOT_GOBJECT=OFF -DBUILD_LIBHANAMI=OFF \
  -DBUILD_GNOSTR_APP=OFF -DBUILD_GROUNDHOG=OFF -DBUILD_RELAYD=OFF \
  -DBUILD_FIPS=ON -DFIPSD_BUILD_FIPSTOP=OFF -DSIGNET_ENABLE=OFF \
  -DENABLE_NIP46=ON -DENABLE_NIP04=ON \
  -DENABLE_NIP55L=OFF -DENABLE_NIP5F=OFF -DENABLE_NIP57=OFF -DENABLE_NIP78=ON \
  -DWITH_NOSTRDB=OFF -DLIBNOSTR_WITH_NOSTRDB=OFF
cmake --build "$out/nostrc/build" --target nostr nostr_json go_fiber \
  fipsnode fipsnode_static_archive nostr_nip46_core nip04 nostr_nip44_core nip19 nostr_nip51_core nostr_nip78_core nostr_nip98 nip11 nostr_nip17_core nip05 nip65 -j2
# Use the isolated static node archive from this exact nostrc build.
cmake --install "$out/nostrc/build/fipsd" --component fipsnode --prefix "$(cygpath -m "$out/fipsnode")"
export PKG_CONFIG_PATH="$out/fipsnode/lib/pkgconfig:$PKG_CONFIG_PATH"
meson setup "$out/product" "$repo" --buildtype=release -Dstorage_profile=native -Dsigner_nip46=true -Dscreenshot=enabled -Dshell=enabled -Daudio=enabled \
  -Dfips_embedded=enabled -Dfips_embedded_link=static \
  "-Drelease_tag=${MD_RELEASE_TAG:-}" \
  -Dnostrc_discovery=build-tree -Dnostrc_root="$(cygpath -m "$out/nostrc")" \
  -Dnostrc_build_dir="$(cygpath -m "$out/nostrc/build")" -Dtools=true \
  "-Dc_args=['-DSECP256K1_STATIC','-I$(cygpath -m "$out/secp-install/include")']" \
  "-Dcpp_args=['-DSECP256K1_STATIC','-I$(cygpath -m "$out/secp-install/include")']" \
  "-Dc_link_args=['-L$(cygpath -m "$out/secp-install/lib")']" \
  "-Dcpp_link_args=['-L$(cygpath -m "$out/secp-install/lib")']"
if [ "${3:-}" = --compile-only ]; then
  meson compile -C "$out/product" -j2 metadesk-host metadesk-client
  exit 0
fi
meson compile -C "$out/product" -j2
python "$repo/packaging/windows/stage.py" --repo "$(cygpath -m "$repo")" \
  --build "$(cygpath -m "$out/product")" --nostrc "$(cygpath -m "$out/nostrc")" \
  --secp "$(cygpath -m "$out/secp256k1")" --ffmpeg "$(cygpath -m "$out/ffmpeg")" \
  --vterm "$(cygpath -m "$out/vterm-install/lib/libvterm.a")" \
  --fipsnode "$(cygpath -m "$(pkg-config --variable=libdir libfipsnode-static)/fipsnode-static/libfipsnode.a")" \
  --inputs "$(cygpath -m "$inputs")" --prefix "$(cygpath -m /clangarm64)" --output "$(cygpath -m "$out/stage")"
python "$repo/packaging/smoke-audio.py" "$(cygpath -m "$out/stage/metadesk-host.exe")"
# shellcheck disable=SC2046 # pkg-config emits individual compiler/linker arguments.
cc "$repo/packaging/ffmpeg/verify-codecs.c" $(pkg-config --cflags --libs libavcodec libavutil) -o "$out/stage/verify-codecs.exe"
IFS=, read -r -a encoders <<< "$(sh "$repo/packaging/ffmpeg/profile-encoders.sh" windows aarch64)"
"$out/stage/verify-codecs.exe" "${encoders[@]}" > "$out/codec-inventory.txt"
rm "$out/stage/verify-codecs.exe"
pacman -Q > "$out/msys2-packages.txt"
clang --version > "$out/toolchain.txt"
cmake --version >> "$out/toolchain.txt"
meson --version >> "$out/toolchain.txt"
echo "PASS: ARM64 product, private runtime closure and exact LGPL FFmpeg inventory: $out/stage"
