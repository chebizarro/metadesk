# shellcheck shell=bash
# Read-only disk image mounts for the release adapter (md-hpbe). macOS 27
# deprecates `hdiutil attach` and `hdiutil detach`: `diskutil image attach`
# (macOS 26 and later) replaces attach, and `diskutil eject` detaches an
# attached image on every macOS the adapter runs on. Older runners have no
# `diskutil image`, so attach falls back to hdiutil there, where it is not
# deprecated.

# attach_image IMAGE MOUNTPOINT: read-only, hidden from the Finder.
attach_image() {
    local help
    # Captured, not piped into grep -q: under pipefail a closed pipe would
    # make a supported diskutil look unsupported.
    if help=$(diskutil image attach --help 2>/dev/null) && [[ $help == *--mountPoint* ]]; then
        diskutil image attach --readOnly --nobrowse --mountPoint "$2" "$1"
    else
        hdiutil attach -readonly -nobrowse -mountpoint "$2" "$1"
    fi
}

# detach_image MOUNTPOINT: ejects the whole image the volume belongs to.
detach_image() {
    diskutil eject "$1"
}
