#!/usr/bin/env bash
# Native CI adapters; package creation remains with the platform producers.
# shellcheck source=packaging/release/common.sh
source "$(dirname "$0")/common.sh"
arch=$(uname -m)
format=$2
# One .deb for each of these, built and checked in its own image.
declare -A deb_images=(
    [ubuntu24.04]=ubuntu@sha256:71ce974fca8456629225ce15108a7d8907a5a24da3afc1d45936d043dbf0d8eb
    [ubuntu26.04]=ubuntu@sha256:a8417def3fc37c2d8cf513fe69ef871d415a45a27847779fae461c5047710edd
    [debian13]=debian@sha256:3cda3ca472ce45507a5109c6a3907093e24d9ae67d55954c9a07a45665dafba2)
# The Arch-native archive and AUR package, built in Arch for each architecture
# (Arch Linux ARM for aarch64).
declare -A arch_images=(
    [x86_64]=archlinux@sha256:ff915a70e9b20e35d4bd0b596df4d5955ad252c3df03b9fcc8f71890ea5ae334
    [aarch64]=menci/archlinuxarm@sha256:d37970b72b937a3444142825a6688e06d68ecbe075a873cc877869340049e3e8)
modules=$src/packaging/flatpak/modules.json
ffmpeg_pin=$(jq -ce '.modules[] | select(.name=="ffmpeg-lgpl") | .sources[] | select(.type=="archive")' "$modules")
ffmpeg_archive=$work/$(jq -er '.url | split("/") | last' <<< "$ffmpeg_pin")

install_tools() {
    local apt_options=(-o Acquire::Retries=2 -o Acquire::http::Timeout=15 -o Acquire::https::Timeout=15)
    local packages
    # Shared with the .deb producer; the AppImage builds on the runner itself.
    read -r -d '' -a packages < packaging/linux/debian/build-packages.txt || true
    case $format in
        rpm|deb-*|arch) return ;; # built in containers
        appimage)
            packages+=(libva-dev libdrm-dev nasm squashfs-tools podman)
            if [[ $arch == x86_64 ]]; then packages+=(libvpl-dev); fi ;;
        # AppStream compose rasterizes the shipped SVG; the loader is only
        # a recommendation on Noble and differs across hosted image baselines.
        # binutils: readelf for the shipped-versus-loaded library gate.
        flatpak) packages=(flatpak flatpak-builder elfutils binutils appstream librsvg2-common) ;;
        *) return 2 ;;
    esac
    # Match the CI workaround for stalled EC2 mirrors (leave ports mirrors alone).
    sudo sed -Ei 's|://[a-z0-9-]+\.ec2\.archive\.ubuntu\.com/|://azure.archive.ubuntu.com/|g' \
        /etc/apt/sources.list.d/ubuntu.sources
    if [[ $format == appimage ]]; then
        sudo sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
    fi
    sudo apt-get "${apt_options[@]}" update --error-on=any
    sudo apt-get "${apt_options[@]}" install -y --no-install-recommends "${packages[@]}"
}

export_nostrc() {
    fetch_nostrc "$work/nostrc"
    git -C "$work/nostrc" submodule update --init --recursive --depth=1
    printf '%s\n' "$NOSTRC_REVISION" > "$work/nostrc/.nostrc-commit"
}

build_deb() {
    local distro=${format#deb-}
    local image=${deb_images[$distro]:?unknown .deb target}
    export_nostrc
    fetch_fipsnode_source "$work/nostrc-fips"
    docker run --rm -e SOURCE_DATE_EPOCH -e MD_RELEASE_TAG -v "$src:/src:ro" -v "$work:/work" "$image" \
        /src/packaging/linux/debian/build-in-container.sh /src /work/nostrc /work/nostrc-fips \
        "$NOSTRC_FIPS_REVISION" "$package_version-1~$distro" /work/deb-build
    local deb=("$work/deb-build/deb/"metadesk_*.deb) manager=("$work/deb-build/deb/"metadesk-manager_*.deb) name
    [[ ${#deb[@]} == 1 && -f ${deb[0]} && ${#manager[@]} == 1 && -f ${manager[0]} ]]
    dpkg-deb -x "${deb[0]}" "$work/deb-payload"
    dpkg-deb -x "${manager[0]}" "$work/manager-payload"
    reject_codecs "$work/manager-payload"
    reject_codecs "$work/deb-payload"
    [[ -z $(find "$work/deb-payload" -iname 'libavcodec*' -o -iname 'libavutil*') ]]
    mkdir "$work/native-smoke"
    cp "$src/packaging/smoke-audio.py" "$work/native-smoke/"
    cp "${deb[0]}" "$work/native-smoke/metadesk.deb"
    cp "${manager[0]}" "$work/native-smoke/metadesk-manager.deb"
    docker run --rm -v "$work/native-smoke:/packages:ro" "$image" sh -ec '
        apt-get update --error-on=any
        apt-get install -y --no-install-recommends python3 /packages/metadesk.deb
        metadesk-host --help
        python3 /packages/smoke-audio.py /usr/bin/metadesk-host
        metadesk-client --help
        ldd /usr/bin/metadesk-host > /tmp/closure
        if grep "not found" /tmp/closure; then exit 1; fi
        # The embedded node is in the package: asked for, the host gets as
        # far as wanting a signer; a build without the node refuses the mode.
        metadesk-host --no-capture --no-input --fips-mode embedded --fips-stun stun:192.0.2.1:3478 > /tmp/embedded 2>&1 || true
        grep -F "requires a signer" /tmp/embedded
        if grep -F "no embedded FIPS node" /tmp/embedded; then exit 1; fi
        # No bus here: proof that it looks for one is enough (md-e1yo).
        timeout 30 metadesk-host --no-capture --no-input --dbus-signer > /tmp/dbus 2>&1 || true
        grep -F "no session bus" /tmp/dbus
        # The host alone needs no GTK; the Manager is its own package.
        if dpkg-query -W libgtk-4-1 2>/dev/null; then exit 1; fi
        apt-get install -y --no-install-recommends /packages/metadesk-manager.deb
        metadesk-manager --help
        ldd /usr/bin/metadesk-manager > /tmp/closure
        if grep "not found" /tmp/closure; then exit 1; fi
        test -s /usr/share/glib-2.0/schemas/gschemas.compiled'
    # Named for the release: GitHub rewrites the "~" of a package file name.
    name=metadesk-$TAG-$distro-$(dpkg-deb -f "${deb[0]}" Architecture).deb
    dpkg-deb -f "${deb[0]}" Depends > "$work/requires.txt"
    jq --rawfile requires "$work/requires.txt" '. + {system_dependencies: $requires}' \
        "$work/deb-payload/usr/share/metadesk/metadesk-bundle.json" > "$work/inventory.json"
    cp "${deb[0]}" "$upload/$name"
    record_asset "$name" "$format" "$arch" unsigned "$work/inventory.json"
    name=metadesk-manager-${name#metadesk-}
    dpkg-deb -f "${manager[0]}" Depends > "$work/requires.txt"
    jq --rawfile requires "$work/requires.txt" '.system_dependencies = $requires | del(.fips)' \
        "$work/inventory.json" > "$work/manager-inventory.json"
    cp "${manager[0]}" "$upload/$name"
    record_asset "$name" "$format-manager" "$arch" unsigned "$work/manager-inventory.json"
}

build_rpm() {
    export_nostrc
    mkdir -p "$work/rpmbuild/SOURCES"
    git rev-parse HEAD > "$work/.metadesk-commit"
    git archive --format=tar --prefix="metadesk-$package_version/" --add-file="$work/.metadesk-commit" HEAD | \
        gzip -n > "$work/rpmbuild/SOURCES/metadesk-$package_version.tar.gz"
    tar -C "$work" --exclude=.git -czf "$work/rpmbuild/SOURCES/nostrc-$NOSTRC_REVISION.tar.gz" nostrc
    fetch_fipsnode_source "$work/nostrc-fips"
    grep -qx "%global nostrc_fips_revision $NOSTRC_FIPS_REVISION" "$src/packaging/linux/rpm/metadesk.spec"
    tar -C "$work" --exclude=.git -czf "$work/rpmbuild/SOURCES/nostrc-fips-$NOSTRC_FIPS_REVISION.tar.gz" nostrc-fips
    docker run --rm -e SOURCE_DATE_EPOCH -e PRERELEASE="$prerelease" \
        -v "$work:/work" -v "$src/packaging/linux/rpm:/spec:ro" "$FEDORA" bash -eu -o pipefail -c '
        dnf -y install rpm-build rpmlint dnf5-plugins cpio
        pre=(); if [ -n "$PRERELEASE" ]; then pre=(--define "prerelease $PRERELEASE"); fi
        dnf -y builddep /spec/metadesk.spec
        rpmbuild -ba "${pre[@]}" --define "_topdir /work/rpmbuild" /spec/metadesk.spec
        cd /work/rpmbuild
        rpmlint RPMS/*/*.rpm SRPMS/*.rpm
        rpmfile=$(printf "%s\n" RPMS/*/metadesk-[0-9]*.rpm)
        rpm -qpl "$rpmfile" > /work/rpm-files.txt
        rpm -qpR "$rpmfile" > /work/requires.txt
        rpm2cpio "$rpmfile" | cpio --quiet -i --to-stdout ./usr/share/metadesk/metadesk-bundle.json > /work/rpm-manifest.json'
    if grep -Ei '/[^/]*(openh264|libx264|libx265|libavcodec|libavutil)[^/]*$' "$work/rpm-files.txt"; then
        echo 'Unexpected codec in native RPM payload' >&2
        return 1
    fi
    local rpm=("$work/rpmbuild/RPMS/$arch/"metadesk-[0-9]*.rpm) name
    [[ ${#rpm[@]} == 1 && -f ${rpm[0]} ]]
    mkdir "$work/native-smoke"
    cp "$src/packaging/smoke-audio.py" "$work/native-smoke/"
    cp "${rpm[0]}" "$work/native-smoke/metadesk.rpm"
    docker run --rm -v "$work/native-smoke:/packages:ro" "$FEDORA" bash -euc '
        dnf -y --setopt=install_weak_deps=False install python3 /packages/metadesk.rpm
        rpm -V metadesk
        metadesk-host --help
        python3 /packages/smoke-audio.py /usr/bin/metadesk-host
        metadesk-client --help
        metadesk-host --no-capture --no-input --fips-mode embedded --fips-stun stun:192.0.2.1:3478 > /tmp/embedded 2>&1 || true
        grep -F "requires a signer" /tmp/embedded
        if grep -F "no embedded FIPS node" /tmp/embedded; then exit 1; fi
        timeout 30 metadesk-host --no-capture --no-input --dbus-signer > /tmp/dbus 2>&1 || true
        grep -F "no session bus" /tmp/dbus'
    name=$(basename "${rpm[0]}")
    [[ $name =~ \.fc([0-9]+)\. ]]
    name=metadesk-$TAG-fedora${BASH_REMATCH[1]}-$arch.rpm
    jq --rawfile requires "$work/requires.txt" '. + {system_dependencies: $requires}' \
        "$work/rpm-manifest.json" \
        > "$work/inventory.json"
    cp "${rpm[0]}" "$upload/$name"
    record_asset "$name" rpm "$arch" unsigned "$work/inventory.json"
}

build_arch() {
    local image=${arch_images[$arch]:?no Arch image for this architecture}
    export_nostrc
    fetch_fipsnode_source "$work/nostrc-fips"
    # v0.1.0-alpha.6 is pkgver 0.1.0alpha.6: pacman orders it before 0.1.0.
    docker run --rm -e SOURCE_DATE_EPOCH -v "$src:/src:ro" -v "$work:/work" "$image" \
        /src/packaging/linux/aur/build-in-container.sh /src /work/nostrc /work/nostrc-fips \
        "$NOSTRC_FIPS_REVISION" "$TAG" "${package_version//\~/}" /work/arch-build
    # The archive is the release asset: it is what the AUR recipe downloads.
    local out=$work/arch-build/out name=metadesk-$TAG-archlinux-$arch.tar.gz
    local pkg=("$out/"metadesk-bin-*.pkg.tar.*)
    [[ -f $out/$name && ${#pkg[@]} == 1 && -f ${pkg[0]} ]]
    mkdir "$work/arch-payload"
    tar -xzf "$out/$name" -C "$work/arch-payload"
    reject_codecs "$work/arch-payload"
    [[ -z $(find "$work/arch-payload" -iname 'libavcodec*' -o -iname 'libavutil*') ]]
    mkdir "$work/native-smoke"
    cp "$src/packaging/smoke-audio.py" "${pkg[0]}" "$work/native-smoke/"
    docker run --rm -v "$work/native-smoke:/packages:ro" "$image" bash -euc '
        pacman --disable-sandbox -Syu --noconfirm --needed python
        pacman --disable-sandbox -U --noconfirm /packages/metadesk-bin-*.pkg.tar.*
        pacman -Qkk metadesk-bin
        metadesk-host --help
        python3 /packages/smoke-audio.py /usr/bin/metadesk-host
        metadesk-client --help
        ldd /usr/bin/metadesk-host /usr/bin/metadesk-client > /tmp/closure
        if grep "not found" /tmp/closure; then exit 1; fi
        metadesk-host --no-capture --no-input --fips-mode embedded --fips-stun stun:192.0.2.1:3478 > /tmp/embedded 2>&1 || true
        grep -F "requires a signer" /tmp/embedded
        if grep -F "no embedded FIPS node" /tmp/embedded; then exit 1; fi
        timeout 30 metadesk-host --no-capture --no-input --dbus-signer > /tmp/dbus 2>&1 || true
        grep -F "no session bus" /tmp/dbus'
    jq --rawfile requires "$out/requires.txt" '. + {system_dependencies: $requires}' \
        "$out/metadesk-bundle.json" > "$work/inventory.json"
    cp "$out/$name" "$upload/$name"
    record_asset "$name" arch "$arch" unsigned "$work/inventory.json"
}

build_appimage() {
    export_nostrc
    local dep pin url rev name
    mkdir "$work/headers"
    for dep in nv-codec-headers amf-headers; do
        pin=$(jq -ce --arg dep "$dep" '.modules[] | select(.name==$dep) | .sources[0]' "$modules")
        url=$(jq -er .url <<< "$pin"); rev=$(jq -er .commit <<< "$pin")
        git init -q "$work/$dep"
        git -C "$work/$dep" remote add origin "$url"
        if [[ $dep == amf-headers ]]; then
            # The AMF repository also ships large, unrelated SDK binaries.
            git -C "$work/$dep" sparse-checkout set amf/public/include
            git -C "$work/$dep" fetch --depth=1 --filter=blob:none origin "$rev"
        else
            git -C "$work/$dep" fetch --depth=1 origin "$rev"
        fi
        git -C "$work/$dep" checkout -q --detach "$rev"
    done
    make -C "$work/nv-codec-headers" PREFIX="$work/headers" install
    cp -R "$work/amf-headers/amf/public/include" "$work/headers/include/AMF"
    locked_download "$ffmpeg_pin" "$ffmpeg_archive"
    mkdir "$work/ffmpeg-source"
    tar -xJf "$ffmpeg_archive" --strip-components=1 -C "$work/ffmpeg-source"
    if [[ ! -d $work/ffmpeg ]]; then
        PKG_CONFIG_PATH="$work/headers/lib/pkgconfig" MD_FFMPEG_CFLAGS="-I$work/headers/include" \
            packaging/ffmpeg/build-minimal-lgpl.sh container "$work/ffmpeg-source" "$work/ffmpeg"
    fi
    packaging/linux/build-nostrc.sh "$work/nostrc" "$work/nostrc-build" "$work/nostrc-prefix"
    fetch_fipsnode_source "$work/nostrc-fips"
    packaging/linux/build-fipsnode.sh "$work/nostrc-fips" "$work/fipsnode-build" "$work/fipsnode-prefix"
    PKG_CONFIG_PATH="$work/ffmpeg/install/lib/pkgconfig" \
        LD_LIBRARY_PATH="$work/ffmpeg/install/lib:$work/nostrc-prefix/lib" \
        MD_FIPSNODE_PREFIX="$work/fipsnode-prefix" \
        packaging/flatpak/build-product.sh "$src" "$work/nostrc-prefix" "$work/build" "$work/client" client
    packaging/appimage/assemble.py "$work/client" "$work/ffmpeg/install" "$work/AppDir" --arch "$arch"
    reject_codecs "$work/AppDir"
    jq -e --arg rev "$NOSTRC_FIPS_REVISION" '.fips.fipsnode_nostrc_revision == $rev' "$work/AppDir/bundle.json"
    local lock=$src/packaging/appimage/tools.lock.json
    pin=$(jq -ce --arg suffix "appimagetool-$arch.AppImage" '.[] | select(.url | endswith($suffix))' "$lock")
    locked_download "$pin" "$work/appimagetool"
    pin=$(jq -ce --arg suffix "runtime-$arch" '.[] | select(.url | endswith($suffix))' "$lock")
    locked_download "$pin" "$work/runtime"
    chmod +x "$work/appimagetool"
    name=Metadesk-$TAG-$arch.AppImage
    python3 packaging/release/source_offers.py "$work/AppDir" "$upload/$name.closure" "$work/runtime"
    packaging/appimage/make-image.sh "$work/AppDir" "$upload/$name" "$work/appimagetool" "$work/runtime"
    podman pull "$FEDORA"
    packaging/appimage/verify-container.sh "$upload/$name" "$FEDORA" "$arch" | tee "$work/codec-inventory.txt"
    copy_ffmpeg_records "$work/ffmpeg" "$work/ffmpeg-records"
    mv "$work/codec-inventory.txt" "$work/ffmpeg-records/"
    cp "$modules" "$work/ffmpeg-records/flatpak-module-pins.json"
    cc --version > "$work/ffmpeg-records/toolchain.txt"
    mkdir "$work/legal"
    cp "$work/ffmpeg-source/COPYING.LGPLv2.1" "$work/ffmpeg-source/LICENSE.md" "$work/legal/"
    cp "$work/amf-headers/LICENSE.txt" "$work/legal/AMF-LICENSE.txt"
    cp "$work/nv-codec-headers/include/ffnvcodec/nvEncodeAPI.h" "$work/legal/NVENC-header-notice.h"
    ffmpeg_receipt "$ffmpeg_archive" "$work/ffmpeg-records" "$work/legal" "$name"
    record_asset "$name" appimage "$arch" unsigned "$work/AppDir/bundle.json"
}

build_flatpak() {
    [[ $(jq -er '.modules[] | select(.name=="nostrc").sources[0].commit' "$modules") == "$NOSTRC_REVISION" ]]
    [[ $(jq -er '.modules[] | select(.name=="nostrc-fips").sources[0].commit' "$modules") == "$NOSTRC_FIPS_REVISION" ]]
    flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
    flatpak install --user --noninteractive --no-related flathub org.gnome.Platform//51 org.gnome.Sdk//51
    locked_download "$ffmpeg_pin" "$ffmpeg_archive"
    local product id root name encoders manifest
    encoders=$(packaging/ffmpeg/profile-encoders.sh flatpak "$arch" | tr ',' ' ')
    for product in Manager Client; do
        id=org.metadesk.$product
        manifest=$src/packaging/flatpak/$id.json
        appstreamcli validate --no-net "packaging/flatpak/assets/$id.metainfo.xml"
        root=$work/$product
        packaging/flatpak/build.sh "$product" "$root"
        if [[ $product == Manager ]]; then
            flatpak run --user --command=/app/bin/metadesk-client "$id" --help
        fi
        local deployed
        deployed=$(flatpak info --user --show-location "$id")/files
        reject_codecs "$deployed"
        # What the sandbox loads, not only what it ships: every library we
        # ship must be the one that resolves (md-50ig).
        python3 packaging/flatpak/check-loaded-libraries.py "$deployed" "$id" > "$work/loaded-libraries.json"
        local node_revision
        node_revision=$(< "$deployed/share/metadesk/fipsnode-nostrc-revision")
        [[ $node_revision == "$NOSTRC_FIPS_REVISION" ]]
        name=$id-$TAG-$arch.flatpak
        cp "$root/$id.flatpak" "$upload/$name"
        ffmpeg_receipt "$ffmpeg_archive" "$deployed/share/metadesk/ffmpeg-build" "$deployed/share/licenses/ffmpeg" "$name"
        # shellcheck disable=SC2086 # the encoder selector emits a vetted space-delimited list
        flatpak run --user --command=/app/libexec/metadesk/verify-codecs "$id" $encoders \
            > "$upload/$name.ffmpeg/records/codec-inventory.txt"
        cp "$modules" "$src/packaging/flatpak/build-ffmpeg.sh" "$upload/$name.ffmpeg/records/"
        flatpak list --user --columns=ref:f,active:f > "$work/runtime-refs.txt"
        (cd "$deployed" && find . -type f -name '*.so*' -exec sha256sum {} +) | \
            jq -Rn '[inputs | capture("^(?<sha256>[0-9a-f]{64})  \\./(?<key>.+)$") | {key,value:{sha256}}] | from_entries' \
            > "$work/libraries.json"
        # Include the frontend module (which also builds the Manager's client).
        # Keep common module records verbatim for the reviewed-source verifier.
        jq -e --slurpfile common "$modules" --rawfile refs "$work/runtime-refs.txt" \
            --slurpfile libs "$work/libraries.json" --slurpfile loaded "$work/loaded-libraries.json" --arg app_commit "$(flatpak info --user --show-commit "$id")" \
            --arg node "$node_revision" '
            {modules: [.modules[] | if . == "modules.json" then $common[0].modules[] else . end],
             flatpak_refs:$refs, app_commit:$app_commit, libraries:$libs[0], loaded_libraries:$loaded[0],
             fips:{embedded_node:"static in libmetadesk", fipsnode_nostrc_revision:$node}}
            | if all(.modules[]; type == "object") then . else error("unexpanded Flatpak module include") end
            ' "$manifest" > "$work/inventory.json"
        record_asset "$name" "flatpak-$product" "$arch" unsigned "$work/inventory.json"
        rm -rf "$root" # Only this job's private builder state; keep disk for the next app.
    done
}

case $1 in
    install) install_tools ;;
    build)
        case $format in
            deb-*) build_deb ;;
            rpm) build_rpm ;;
            arch) build_arch ;;
            appimage) build_appimage ;;
            flatpak) build_flatpak ;;
            *) exit 2 ;;
        esac ;;
    *) exit 2 ;;
esac
