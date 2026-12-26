#!/bin/sh
# Install metadesk on Linux or macOS from its GitHub release packages.
#
#   curl -fsSL https://raw.githubusercontent.com/chebizarro/metadesk/master/install.sh | sh
#
# Run with --help for the options. Everything is downloaded over HTTPS and
# checked against the release's SHA256SUMS. The packages are not signed, so
# that proves the download is intact, not who made it.
set -eu

repo=chebizarro/metadesk
tag=   # the copy attached to a release names that release here

usage() {
    cat <<'USAGE'
Usage: install.sh [OPTIONS]

Installs metadesk for this computer:
  Ubuntu 24.04 and 26.04, Debian 13, and systems based on them
                           the .deb package (host and client), with sudo
  Fedora 44                the .rpm package (host and client), with sudo
  other Linux              the client only, in your home directory, no root
  macOS (Apple silicon)    Metadesk.app and Metadesk Manager.app

Options:
  --portable        Linux: install only the client, in ~/.local, without root
  --manager         Linux: also install the graphical Manager: a .deb on Ubuntu
                    and Debian, elsewhere a Flatpak for this user (downloads
                    the GNOME runtime if it is missing)
  --app-dir DIR     macOS: where to put the apps (default: /Applications, or
                    ~/Applications if you cannot write there)
  --version TAG     install this release, for example v0.1.0-alpha.4
  --from DIR        use release files already in DIR (with its SHA256SUMS)
  --dry-run         say what would be installed, and change nothing
  -h, --help        show this help
USAGE
}

say() { printf '%s\n' "$*"; }
die() { printf 'install.sh: %s\n' "$*" >&2; exit 1; }
have() { command -v "$1" > /dev/null 2>&1; }

cleanup() {
    [ -z "$mounted" ] || detach_image "$mounted" || true
    [ -z "$staged" ] || rm -rf "$staged"
    [ -z "$tmp" ] || rm -rf "$tmp"
}

# fetch URL FILE
fetch() {
    if have curl; then curl --proto '=https' --proto-redir '=https' -fsSL --retry 2 -o "$2" "$1"
    elif have wget; then wget -q -O "$2" "$1"
    else die 'needs curl or wget'; fi
}

sha256() {
    if have sha256sum; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1
}

# swap NEW TARGET OLD: put NEW at TARGET and leave what was there at OLD;
# on any failure TARGET is as before. Not interruptible between the two moves.
swap() {
    trap '' HUP INT TERM
    if [ -e "$2" ]; then mv "$2" "$3" || die "cannot replace $2"; fi
    if ! mv "$1" "$2"; then
        if [ -e "$3" ] && ! mv "$3" "$2"; then
            staged= # it holds the only copy
            die "cannot write $2; what was there is now at $3"
        fi
        die "cannot write $2"
    fi
    trap 'exit 1' HUP INT TERM
}

# The newest full release, or the newest pre-release while there is none.
find_release() {
    api=https://api.github.com/repos/$repo/releases
    fetch "$api/latest" "$tmp/release.json" 2> /dev/null ||
        fetch "$api?per_page=1" "$tmp/release.json" ||
        die 'cannot look up the latest release; name one with --version'
    tag=$(sed -n 's/.*"tag_name": *"\([^"]*\)".*/\1/p' "$tmp/release.json" | head -n 1)
    [ -n "$tag" ] || die 'no published release found; name one with --version'
}

load_release() {
    if [ -n "$from" ]; then
        [ -f "$from/SHA256SUMS" ] || die "$from has no SHA256SUMS"
        cp "$from/SHA256SUMS" "$tmp/SHA256SUMS"
        release="files in $from"
    else
        [ -n "$tag" ] || find_release
        printf '%s\n' "$tag" | grep -Eqx 'v[0-9]+(\.[0-9]+)+([.-][0-9A-Za-z]+)*' || die "not a release name: $tag"
        fetch "https://github.com/$repo/releases/download/$tag/SHA256SUMS" "$tmp/SHA256SUMS" ||
            die "cannot download the file list of release $tag"
        release="release $tag"
    fi
}

# asset REGEX: the one file of the release matching it, or nothing.
asset() {
    sed -n 's/^[0-9a-f]\{64\}  \([0-9A-Za-z][0-9A-Za-z._~+-]*\)$/\1/p' "$tmp/SHA256SUMS" | grep -Ex "$1" | head -n 1 || true
}

# get NAME: the verified file at $tmp/NAME.
get() {
    if [ -n "$from" ]; then
        cp "$from/$1" "$tmp/$1" || die "$from has no $1"
    else
        say "Downloading $1"
        fetch "https://github.com/$repo/releases/download/$tag/$1" "$tmp/$1" || die "cannot download $1"
    fi
    grep -Fqx "$(sha256 "$tmp/$1")  $1" "$tmp/SHA256SUMS" || die "$1 does not match SHA256SUMS; nothing was installed"
}

as_root() {
    if [ "$(id -u)" = 0 ]; then "$@"; else sudo "$@"; fi
}

# ---------------------------------------------------------------- Linux

install_deb() {
    get "$deb"
    [ -z "$manager_deb" ] || get "$manager_deb"
    # Up to v0.1.0-alpha.4 every package was version 0.1.0-1, which sorts after
    # the pre-releases that follow: ask for this file whatever apt thinks of it.
    # Never by removing something else.
    set -- install -y --no-remove --reinstall --allow-downgrades "$tmp/$deb" ${manager_deb:+"$tmp/$manager_deb"}
    if ! apt-get -s "$@" > /dev/null 2>&1; then
        say 'Updating the package lists (needs administrator rights)'
        as_root apt-get update || true
        apt-get -s "$@" > /dev/null 2>&1 || return 1
    fi
    say 'Installing the package (needs administrator rights)'
    as_root apt-get "$@" || die 'the package was not installed; --portable installs only the client, without root'
    remove="sudo apt-get remove metadesk${manager_deb:+ metadesk-manager}"
}

install_rpm() {
    get "$rpm"
    action=install
    # As above: the same version again has to be a reinstall.
    if [ "$(rpm -q metadesk 2> /dev/null || true)" = "$(rpm -qp "$tmp/$rpm" 2> /dev/null)" ]; then action=reinstall; fi
    say 'Installing the package (needs administrator rights)'
    as_root dnf -y "$action" "$tmp/$rpm" || die 'the package was not installed; --portable installs only the client, without root'
    remove='sudo dnf remove metadesk'
}

install_portable() {
    get "$appimage"
    data=${XDG_DATA_HOME:-$HOME/.local/share}
    bin=$HOME/.local/bin
    mkdir -p "$data" "$bin"
    # Unpacked rather than run as an AppImage: no FUSE needed, and /tmp may
    # not allow running programs. The old copy stays until the new one works.
    staged=$(mktemp -d "$data/metadesk-client.XXXXXX")
    mv "$tmp/$appimage" "$staged/image"
    chmod +x "$staged/image"
    if ! (cd "$staged" && ./image --appimage-extract > /dev/null 2> log &&
          squashfs-root/AppRun --help > /dev/null 2> log); then
        sed 's/^/  /' "$staged/log" | head -n 3 >&2
        if grep -q 'GLIBC_' "$staged/log"; then
            die 'this system is too old: metadesk needs glibc 2.39 or newer (Ubuntu 24.04, Debian 13, Fedora 40)'
        fi
        die 'the client does not run on this system; nothing was installed'
    fi
    chmod -R u+w "$staged/squashfs-root"
    swap "$staged/squashfs-root" "$data/metadesk-client" "$staged/old"
    quoted=$(printf '%s' "$data/metadesk-client/AppRun" | sed "s/'/'\\\\''/g")
    printf "#!/bin/sh\nexec '%s' \"\$@\"\n" "$quoted" > "$staged/launcher"
    chmod 755 "$staged/launcher"
    mv -f "$staged/launcher" "$bin/metadesk-client"
    remove="rm -r '$bin/metadesk-client' '$data/metadesk-client'"
}

install_manager() {
    get "$flatpak"
    flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
    # Another build replaces the installed one; only the very same one is refused.
    if ! LC_ALL=C flatpak install --user --noninteractive "$tmp/$flatpak" 2> "$tmp/flatpak.log"; then
        if ! grep -q 'already installed' "$tmp/flatpak.log"; then
            cat "$tmp/flatpak.log" >&2
            die 'the Manager was not installed (the rest was)'
        fi
        say 'This build of the Manager is already installed.'
    fi
}

# The Manager as a Flatpak: check that it can be installed before anything is.
want_flatpak() {
    manager_flatpak=yes
    have flatpak || die '--manager needs Flatpak: install the flatpak package first'
    [ "$(id -u)" != 0 ] || die '--manager installs for one user: run it as that user, not as root'
    [ -n "$flatpak" ] || die "$release has no Manager for $machine"
}

linux() {
    [ -z "$app_dir" ] || die '--app-dir is for macOS'
    machine=$(uname -m)
    case $machine in
        x86_64|amd64) machine=x86_64; debarch=amd64 ;;
        aarch64|arm64) machine=aarch64; debarch=arm64 ;;
        *) die "there is no metadesk package for $machine" ;;
    esac
    # Alpine and others without glibc: no package can run there.
    ! ls /lib/ld-musl-* > /dev/null 2>&1 || [ -e /lib64/ld-linux-x86-64.so.2 ] || [ -e /lib/ld-linux-aarch64.so.1 ] ||
        die 'metadesk needs a Linux with glibc; this one uses musl'
    os_id=$( (. /etc/os-release && printf '%s' "${ID:-}") 2> /dev/null || true)
    # The release a system is based on: Mint names Ubuntu's or Debian's here.
    base=$( (. /etc/os-release && printf '%s' "${UBUNTU_CODENAME:-${DEBIAN_CODENAME:-${VERSION_CODENAME:-}}}") 2> /dev/null || true)
    case $base in
        noble) base=ubuntu24.04 ;;
        resolute) base=ubuntu26.04 ;;
        trixie) base=debian13 ;;
        *) base=none ;;
    esac
    os_version=$( (. /etc/os-release && printf '%s' "${VERSION_ID:-}") 2> /dev/null || true)

    deb=$(asset "metadesk-v.*-$base-$debarch\.deb")
    rpm=$(asset "metadesk-v.*-fedora$os_version-$machine\.rpm")
    # Up to v0.1.0-alpha.4 the packages had other names.
    [ -n "$deb" ] || [ "$base" != ubuntu24.04 ] || deb=$(asset "metadesk_.*_$debarch\.deb")
    [ -n "$rpm" ] || rpm=$(asset "metadesk-[0-9].*\.fc$os_version\.$machine\.rpm")
    appimage=$(asset "Metadesk-.*-$machine\.AppImage")
    flatpak=$(asset "org\.metadesk\.Manager-.*-$machine\.flatpak")

    kind=portable
    if [ "$portable" = no ] && { [ "$(id -u)" = 0 ] || have sudo; } && [ ! -e /run/ostree-booted ]; then
        if [ -n "$deb" ] && have apt-get; then kind=deb
        elif [ -n "$rpm" ] && [ "$os_id" = fedora ] && have dnf; then kind=rpm; fi
    fi
    manager_deb= manager_here=no
    if [ "$kind" = deb ]; then
        case $(dpkg-query -W -f '${db:Status-Abbrev}' metadesk-manager 2> /dev/null || true) in ii*) manager_here=yes ;; esac
        [ "$manager$manager_here" = nono ] || manager_deb=$(asset "metadesk-manager-v.*-$base-$debarch\.deb")
        # The Manager fits only the metadesk it was built with.
        [ "$manager_here" = no ] || [ -n "$manager_deb" ] ||
            die "$release has no Manager package to go with it; first remove the one you have: sudo apt-get remove metadesk-manager"
    fi
    manager_flatpak=no
    if [ "$manager" = yes ] && [ -z "$manager_deb" ]; then want_flatpak; fi
    case $kind in
        deb) say "metadesk host and client: $deb from $release" ;;
        rpm) say "metadesk host and client: $rpm from $release" ;;
        portable)
            [ -n "$appimage" ] || die "$release has no client for $machine"
            say "metadesk client only, in your home directory: $appimage from $release" ;;
    esac
    [ -z "$manager_deb" ] || say "metadesk Manager: $manager_deb"
    [ "$manager_flatpak" = no ] || say "metadesk Manager, as a Flatpak for this user: $flatpak"
    [ "$dry_run" = no ] || exit 0

    if [ "$kind" = deb ] && ! install_deb; then
        say "This system cannot supply what the .deb needs; installing the client in your home directory instead."
        kind=portable
        [ -n "$appimage" ] || die "$release has no client for $machine"
        manager_deb=
        [ "$manager" = no ] || want_flatpak
    fi
    if [ "$kind" = rpm ]; then install_rpm; fi
    if [ "$kind" = portable ]; then install_portable; fi
    if [ "$manager_flatpak" = yes ]; then install_manager; fi

    say ''
    if [ "$kind" = portable ]; then
        say 'Installed: metadesk-client. Only the .deb and .rpm packages contain the host.'
        case ":$PATH:" in
            *":$bin:"*) ;;
            *) say "$bin is not on your PATH yet: log in again or add it." ;;
        esac
    else
        say 'Installed: metadesk-host and metadesk-client.'
        if [ -e "$HOME/.local/bin/metadesk-client" ]; then
            say "An earlier home-directory client is still at $HOME/.local/bin/metadesk-client and may be found first."
        fi
    fi
    say "To remove it: $remove"
    if [ -n "$manager_deb" ]; then
        say 'Manager: Metadesk Manager in your applications, or metadesk-manager'
        if have flatpak && flatpak info org.metadesk.Manager > /dev/null 2>&1; then
            say 'The Flatpak Manager is installed too, and your applications may open that one. To remove it:'
            say '  flatpak uninstall org.metadesk.Manager'
        fi
    fi
    if [ "$manager_flatpak" = yes ]; then
        say 'Manager: flatpak run org.metadesk.Manager'
        say 'To remove it: flatpak uninstall --user org.metadesk.Manager'
    fi
    say 'Start with: metadesk-client --help'
}

# ---------------------------------------------------------------- macOS

# Disk images: a POSIX copy of packaging/release/macos-image.sh, which this
# script cannot source. macOS 27 deprecates `hdiutil attach` and `detach`;
# `diskutil image attach` (macOS 26 and later) and `diskutil eject` replace
# them. Older systems have no `diskutil image` and attach with hdiutil, where
# it is not deprecated. Only the device listings on stdout are dropped.

# attach_image IMAGE MOUNTPOINT: read-only, hidden from the Finder.
attach_image() {
    if image_help=$(diskutil image attach --help 2> /dev/null) &&
        case $image_help in *--mountPoint*) true ;; *) false ;; esac; then
        diskutil image attach --readOnly --nobrowse --mountPoint "$2" "$1" > /dev/null
    else
        hdiutil attach -readonly -nobrowse -mountpoint "$2" "$1" > /dev/null
    fi
}

# detach_image MOUNTPOINT: ejects the whole image, forcing it if it is busy;
# where diskutil cannot force an eject (before macOS 26), it forces the
# volumes off so the mount point can be removed.
detach_image() {
    diskutil eject "$1" > /dev/null ||
        diskutil eject force "$1" > /dev/null ||
        diskutil unmountDisk force "$1" > /dev/null
}

macos() {
    [ "$portable" = no ] || die '--portable is for Linux'
    # A shell running under Rosetta reports x86_64 on Apple silicon too.
    [ "$(uname -m)" = arm64 ] || [ "$(sysctl -n hw.optional.arm64 2> /dev/null || true)" = 1 ] ||
        die 'there is no metadesk build for Intel Macs yet'
    [ "$(sw_vers -productVersion | cut -d . -f 1)" -ge 13 ] || die 'metadesk needs macOS 13 or newer'
    dmg=$(asset 'Metadesk-.*-macos-arm64(-adhoc)?\.dmg')
    [ -n "$dmg" ] || die "$release has no macOS build"
    if [ -z "$app_dir" ]; then
        app_dir=/Applications
        [ -w "$app_dir" ] || app_dir=$HOME/Applications
    fi
    say "Metadesk.app and Metadesk Manager.app, in $app_dir: $dmg from $release"
    [ "$dry_run" = no ] || exit 0

    mkdir -p "$app_dir"
    app_dir=$(cd "$app_dir" && pwd -P)
    for app in Metadesk.app 'Metadesk Manager.app'; do
        # Fixed string: the path is data here, not a pattern.
        if ps -axo command= | grep -F "$app_dir/$app/Contents/" | grep -vqF 'grep -F'; then
            die "$app is running: quit it (and stop the host, if it runs) and try again"
        fi
    done
    get "$dmg"
    mkdir "$tmp/image"
    attach_image "$tmp/$dmg" "$tmp/image" || die "cannot open $dmg"
    mounted=$tmp/image
    staged=$(mktemp -d "$app_dir/.metadesk-install.XXXXXX")
    for app in Metadesk.app 'Metadesk Manager.app'; do
        ditto "$mounted/$app" "$staged/$app"
        codesign --verify --deep --strict "$staged/$app" || die "$app is damaged; nothing was installed"
    done
    for app in Metadesk.app 'Metadesk Manager.app'; do
        swap "$staged/$app" "$app_dir/$app" "$staged/old $app"
    done
    say ''
    say "Installed in $app_dir: Metadesk (host and client) and Metadesk Manager."
    say "Open Metadesk Manager to set up hosts, or run the command line tools:"
    say "  $app_dir/Metadesk.app/Contents/MacOS/metadesk-client --help"
    say 'After an update, macOS may ask again for screen recording and accessibility access for the host.'
    say "To remove them: move both apps from $app_dir to the Trash."
}

# The whole file is read before anything runs, so a cut-off download does nothing.
main() {
    portable=no manager=no dry_run=no app_dir='' from='' tmp='' mounted='' staged='' remove=''
    while [ "$#" -gt 0 ]; do
        case $1 in
            --portable) portable=yes ;;
            --manager) manager=yes ;;
            --dry-run) dry_run=yes ;;
            --app-dir|--version|--from)
                [ "$#" -ge 2 ] && [ -n "$2" ] || die "$1 needs a value"
                case $1 in
                    --app-dir) app_dir=$2 ;;
                    --version) tag=$2 ;;
                    --from) from=$2 ;;
                esac
                shift ;;
            -h|--help) usage; exit 0 ;;
            *) usage >&2; die "unknown option: $1" ;;
        esac
        shift
    done
    [ -n "${HOME:-}" ] || die 'HOME is not set'
    trap cleanup EXIT
    trap 'exit 1' HUP INT TERM
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/metadesk-install.XXXXXX")
    chmod 755 "$tmp" # apt reads the package as its own user
    case $(uname -s) in
        Linux) load_release; linux ;;
        Darwin) load_release; macos ;;
        *) die 'there is an installer for Linux and macOS only' ;;
    esac
}

{ main "$@"; }
