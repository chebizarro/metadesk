# shellcheck shell=bash
# Disk images for the release scripts (md-hpbe, md-acmd). macOS 27 deprecates
# the hdiutil verbs used here: `diskutil image create from` replaces
# `hdiutil create` (and `convert`), `diskutil image attach` replaces
# `hdiutil attach`, and `diskutil eject` detaches an attached image on every
# macOS the scripts run on. Before macOS 26 there is no `diskutil image`, so
# create and attach fall back to hdiutil there, where it is not deprecated.
# install.sh cannot source this file (it runs as `curl | sh`) and carries a
# POSIX copy of attach and eject; packaging/release/test_macos_image.py keeps
# the two in step.

# diskutil_image_has VERB OPTION: whether `diskutil image VERB` exists and
# takes OPTION. The help is captured, not piped into grep -q: under pipefail
# a closed pipe would make a supported diskutil look unsupported.
diskutil_image_has() {
    local help
    # shellcheck disable=SC2086 # VERB may be two words ("create from").
    help=$(diskutil image $1 --help 2>/dev/null) && [[ $help == *"$2"* ]]
}

# create_image FOLDER VOLUME IMAGE: a compressed (UDZO) APFS image of FOLDER.
create_image() {
    if diskutil_image_has 'create from' --volumeName; then
        diskutil image create from --format UDZO --volumeName "$2" "$1" "$3"
    else
        hdiutil create -volname "$2" -srcfolder "$1" -fs APFS -format UDZO "$3"
    fi
}

# attach_image IMAGE MOUNTPOINT: read-only, hidden from the Finder.
attach_image() {
    if diskutil_image_has attach --mountPoint; then
        diskutil image attach --readOnly --nobrowse --mountPoint "$2" "$1"
    else
        hdiutil attach -readonly -nobrowse -mountpoint "$2" "$1"
    fi
}

# detach_image MOUNTPOINT: ejects the whole image the volume belongs to.
detach_image() {
    diskutil eject "$1"
}
