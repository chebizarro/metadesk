# shellcheck shell=bash
# Shared release orchestration. Sourced by Bash on a checked-out release SHA.
set -euo pipefail
src=$(git rev-parse --show-toplevel)
work=${RUNNER_TEMP:?}/md-release
upload=$work/upload
mkdir -p "$upload"
export SOURCE_DATE_EPOCH
SOURCE_DATE_EPOCH=$(git show -s --format=%ct HEAD)
version=$(sed -nE 's/^%global base_version ([^[:space:]]+)$/\1/p' "$src/packaging/linux/rpm/metadesk.spec")
# Explicit: macOS's bash 3.2 does not stop at a failed [[ ]] under set -e.
bad_tag() { echo "release tag $TAG does not fit version $version" >&2; exit 1; }
# One spelling per version: alpha-5 and alpha.5 would be the same package.
[[ $TAG =~ ^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z]+(\.[0-9A-Za-z]+)*)?$ ]] || bad_tag
[[ ${TAG#v} == "$version" || ${TAG#v} == "$version-"* ]] || bad_tag
# v0.1.0-alpha.5 is package version 0.1.0~alpha.5: newer than alpha.4, older
# than 0.1.0 itself, in both dpkg's and rpm's order (md-cn3o).
prerelease=${TAG#"v$version"}
prerelease=${prerelease#-}
package_version=$version${prerelease:+~$prerelease}
export MD_RELEASE_TAG=$TAG

fetch_nostrc() {
    local repo=$1 revision=${2:-$NOSTRC_REVISION}
    git init -q "$repo"
    git -C "$repo" fetch --depth=1 https://github.com/chebizarro/nostrc.git "$revision"
    git -C "$repo" checkout -q --detach "$revision"
}

# The nostrc revision the embedded FIPS node is built from (md-yqcl.5). It is
# pinned apart from NOSTRC_REVISION: the node's archive carries its own copy
# of the nostrc runtime.
fetch_fipsnode_source() {
    local repo=$1
    [[ ${NOSTRC_FIPS_REVISION:?} =~ ^[0-9a-f]{40}$ ]]
    fetch_nostrc "$repo" "$NOSTRC_FIPS_REVISION"
    git -C "$repo" submodule update --init --recursive --depth=1
    printf '%s\n' "$NOSTRC_FIPS_REVISION" > "$repo/.nostrc-commit"
}

# Fetch only bytes matching an existing producer lock. The caller chooses the
# path; never execute or extract anything before checking its digest.
locked_download() {
    local pin=$1 dest=$2 url sha
    url=$(jq -er .url <<< "$pin")
    sha=$(jq -er '.sha256 | select(test("^[0-9a-f]{64}$"))' <<< "$pin")
    if [[ ! -f $dest ]]; then
        curl --fail --location --proto '=https' --output "$dest.part" "$url"
        mv "$dest.part" "$dest"
    fi
    printf '%s  %s\n' "$sha" "$dest" | shasum -a 256 -c -
}

ffmpeg_receipt() {
    local archive=$1 records=$2 legal=$3 asset=$4 output
    output="$upload/$asset.ffmpeg"
    mkdir "$output"
    cp "$archive" "$output/"
    cp -R "$records" "$output/records"
    cp -R "$legal" "$output/notices"
    cp "$src/THIRD_PARTY_NOTICES.md" "$src/packaging/ffmpeg/README.md" \
        "$src/packaging/ffmpeg/build-minimal-lgpl.sh" "$src/packaging/ffmpeg/profile-encoders.sh" \
        "$src/packaging/ffmpeg/verify-codecs.c" "$output/"
}

copy_ffmpeg_records() {
    local build=$1 output=$2
    mkdir "$output"
    cp "$build/"configure*.txt "$build/profile.txt" "$build/encoders.txt" \
        "$build/build/"config*.h "$build/build/ffbuild/config.log" "$output/"
    if [[ -d $build/patches ]]; then
        cp -R "$build/patches" "$build/patches.txt" "$output/"
    fi
}

# Payload check (filesystem paths, including symlinks, not dependency strings
# or source/notice text referencing the optional runtime download).
reject_codecs() {
    local found
    found=$(find "$1" \( -type f -o -type l \) -iname '*openh264*' \
        -o \( -type f -o -type l \) \( -iname 'libx264*' -o -iname 'libx265*' \))
    [[ -z $found ]] || { printf 'Forbidden bundled codec:\n%s\n' "$found" >&2; return 1; }
}

record_asset() {
    # Last step after all package gates. Includes evidence inputs for the SBOM.
    local asset=$1 platform=$2 arch=$3 signing=$4 manifest=$5
    jq -n --arg asset "$asset" --arg platform "$platform" --arg arch "$arch" \
        --arg signing "$signing" --arg revision "$(git rev-parse HEAD)" \
        --arg nostrc "$NOSTRC_REVISION" --slurpfile inventory "$manifest" \
        '{asset:$asset, platform:$platform, arch:$arch, signing:$signing, revision:$revision,
          nostrc:$nostrc, inventory:$inventory[0]}
         # Only what the asset itself verified it carries (produce.py).
         + ($inventory[0].fips.fipsnode_nostrc_revision // null
            | if . then {nostrc_fipsnode: .} else {} end)' > "$upload/$asset.json"
}
