#!/usr/bin/env bash
# shellcheck source=packaging/release/common.sh
source "$(dirname "$0")/common.sh"
# shellcheck source=packaging/release/macos-image.sh
source "$(dirname "$0")/macos-image.sh"
[[ $(uname -m) == arm64 ]] || { echo 'needs Apple silicon' >&2; exit 1; }
[[ $(jq -er '.[] | select(.name=="nostrc").commit' packaging/macos/deps.lock.json) == "$NOSTRC_REVISION" ]] || { echo 'the macOS source pins differ from the workflow' >&2; exit 1; }
[[ $(jq -er '.[] | select(.name=="nostrc-fips").commit' packaging/macos/deps.lock.json) == "$NOSTRC_FIPS_REVISION" ]] || { echo 'the macOS source pins differ from the workflow' >&2; exit 1; }
export MD_CODESIGN_IDENTITY=- MD_DMG=1 MD_DEPS_DOWNLOADS="$RUNNER_TEMP/md-downloads"
export MD_RELEASE_DEPS_DIR="$RUNNER_TEMP/md-macos-deps"
signing=ad-hoc
mountpoint=$work/mounted
keychain=$work/signing.keychain-db
cleanup() {
    if mount | grep -Fq " on $mountpoint ("; then detach_image "$mountpoint"; fi
    if [[ -f $keychain ]]; then security delete-keychain "$keychain"; fi
    rm -f "$work/certificate.p12" "$work/notary.p8"
}
trap cleanup EXIT

if [[ -n ${APPLE_CERTIFICATE:-} && -n ${APPLE_CERTIFICATE_PASSWORD:-} && -n ${APPLE_SIGN_IDENTITY:-} &&
      -n ${APPLE_NOTARY_KEY:-} && -n ${APPLE_NOTARY_KEY_ID:-} && -n ${APPLE_NOTARY_ISSUER:-} ]]; then
    password=$(openssl rand -hex 24)
    echo "::add-mask::$password"
    umask 077
    printf '%s' "$APPLE_CERTIFICATE" | base64 -D > "$work/certificate.p12"
    printf '%s' "$APPLE_NOTARY_KEY" | base64 -D > "$work/notary.p8"
    security create-keychain -p "$password" "$keychain"
    security set-keychain-settings "$keychain"
    security unlock-keychain -p "$password" "$keychain"
    security import "$work/certificate.p12" -k "$keychain" -P "$APPLE_CERTIFICATE_PASSWORD" -T /usr/bin/codesign
    security set-key-partition-list -S apple-tool:,apple: -s -k "$password" "$keychain"
    security list-keychains -d user -s "$keychain"
    rm "$work/certificate.p12"
    umask 022
    MD_CODESIGN_IDENTITY=$APPLE_SIGN_IDENTITY
    signing='Developer ID + notarized'
else
    echo 'Complete signing/notarization credentials unavailable: unsigned DMG with ad-hoc app signatures.'
fi
unset APPLE_CERTIFICATE APPLE_CERTIFICATE_PASSWORD APPLE_NOTARY_KEY
# Do not export notarization identifiers to the dependency build environment.
notary_id=${APPLE_NOTARY_KEY_ID:-} notary_issuer=${APPLE_NOTARY_ISSUER:-}
unset APPLE_NOTARY_KEY_ID APPLE_NOTARY_ISSUER APPLE_SIGN_IDENTITY

fetch_nostrc "$work/nostrc"
# The embedded node's revision, into the same repository the build reads.
git -C "$work/nostrc" fetch --depth=1 https://github.com/chebizarro/nostrc.git "$NOSTRC_FIPS_REVISION"
packaging/macos/build-release.sh "$work/nostrc" "$work/build"
name=Metadesk-$TAG-macos-arm64.dmg
if [[ $signing == ad-hoc ]]; then name=Metadesk-$TAG-macos-arm64-adhoc.dmg; fi
mv "$work/build/app/Metadesk-$version.dmg" "$upload/$name"
if [[ $signing != ad-hoc ]]; then
    xcrun notarytool submit "$upload/$name" --key "$work/notary.p8" \
        --key-id "$notary_id" --issuer "$notary_issuer" --wait
    xcrun stapler staple "$upload/$name"
    xcrun stapler validate "$upload/$name"
    spctl --assess --type open --context context:primary-signature --verbose=2 "$upload/$name"
fi

attach_image "$upload/$name" "$mountpoint"
deps=$MD_RELEASE_DEPS_DIR
copy_ffmpeg_records "$deps/build/ffmpeg" "$work/ffmpeg-records"
for bundle in Metadesk.app 'Metadesk Manager.app'; do
    app=$mountpoint/$bundle
    # Also exercises the Manager's real AppKit launch and quit from the mounted image.
    MD_MACOS_MIN=13.0 packaging/macos/verify-app.sh "$app"
    fw=$app/Contents/Frameworks
    reject_codecs "$fw"
    # Verify the node in the actual DMG payload, not just the build prefix.
    grep -aq 'embedded FIPS node running as' "$fw/libmetadesk.0.dylib" || {
        echo "$bundle was built without the embedded FIPS node" >&2; exit 1; }
    # Enumerate both copies from the mounted DMG, not the producer prefix.
    clang -I"$deps/prefix/include" packaging/ffmpeg/verify-codecs.c \
        "$fw"/libavcodec.*.dylib "$fw"/libavutil.*.dylib -Wl,-rpath,"$fw" -o "$work/verify-codecs"
    { printf '%s\n' "$bundle"; "$work/verify-codecs" h264_videotoolbox; } |
        tee -a "$work/ffmpeg-records/codec-inventory.txt"
done
cp "$deps/toolchain.txt" "$deps/deps.lock.json" "$work/ffmpeg-records/"
pin=$(jq -ce '.[] | select(.name=="ffmpeg")' "$deps/deps.lock.json")
archive=$(jq -er .archive <<< "$pin")
mkdir -p "$MD_DEPS_DOWNLOADS"
locked_download "$pin" "$MD_DEPS_DOWNLOADS/$archive"
ffmpeg_receipt "$MD_DEPS_DOWNLOADS/$archive" "$work/ffmpeg-records" "$deps/licenses/ffmpeg" "$name"
# The corresponding source of the LGPL GLib dylib, next to the image (md-yqcl.21).
closure=$upload/$name.closure
mkdir "$closure"
pin=$(jq -ce '.[] | select(.name=="glib")' "$deps/deps.lock.json")
archive=$(jq -er .archive <<< "$pin")
locked_download "$pin" "$MD_DEPS_DOWNLOADS/$archive"
cp "$MD_DEPS_DOWNLOADS/$archive" "$closure/glib-$(jq -er .version <<< "$pin").tar.xz"
pin=$(jq -ce '.[] | select(.name=="proxy-libintl")' "$deps/deps.lock.json")
commit=$(jq -er .commit <<< "$pin")
git init -q "$work/proxy-libintl"
git -C "$work/proxy-libintl" fetch -q --depth=1 "$(jq -er .url <<< "$pin")" "$commit"
git -C "$work/proxy-libintl" archive --format=tar "$commit" \
    > "$closure/proxy-libintl-$(jq -er .version <<< "$pin").tar"
cp packaging/macos/GLIB-SOURCE.md "$closure/README.md"
cp packaging/macos/build-deps.py packaging/macos/macos_ca.h \
    packaging/macos/libwebsockets-app-trust.patch packaging/git_source.py "$deps/deps.lock.json" "$closure/"

python3 packaging/macos/measure_dmg.py "$mountpoint" "$deps/deps.lock.json" > "$work/inventory.json"
# Enforce existing reviewed routes on the measured payload before recording it.
PYTHONPATH=packaging/release python3 - "$work/inventory.json" "$name" "$closure" <<'PY'
import json
from pathlib import Path
import sys
from source_offers import verify
inventory = json.loads(Path(sys.argv[1]).read_text())
verify({'platform': 'dmg', 'inventory': inventory}, Path(sys.argv[3]), sys.argv[2] + '.ffmpeg-source.tar.gz')
PY
record_asset "$name" dmg arm64 "$signing" "$work/inventory.json"
