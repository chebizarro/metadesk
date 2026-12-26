#!/bin/sh
# Run the release AppImage producer (packaging/release/linux.sh build
# appimage) in a disposable Ubuntu 24.04 runner container (md-72z1.37).
#   appimage-build.sh REPO NEW_RUNNER_TEMP UBUNTU_IMAGE
# The producer's own cross-distro smoke (packaging/appimage/verify-container.sh)
# needs podman: the runner container's podman is a client of a temporary
# rootless podman service of this user, so that smoke still runs in its own
# Fedora container. REPO and RUNNER_TEMP are mounted at their own paths so the
# service resolves the bind mounts verify-container.sh asks for.
set -eu
[ "$#" = 3 ] || { sed -n 3,4p "$0" >&2; exit 2; }
repo=$(realpath "$1") image=$3
mkdir "$2"
rt=$(realpath "$2")
sock=$rt/podman.sock
podman system service --time=0 "unix://$sock" &
service=$!
trap 'kill $service; wait $service 2>/dev/null || :' EXIT
timeout 30 sh -c "until podman --remote --url unix://$sock version > /dev/null 2>&1; do sleep 0.1; done"
packages="$(tr '\n' ' ' < "$repo/packaging/linux/debian/build-packages.txt") libva-dev libdrm-dev nasm squashfs-tools podman"
podman run --rm --name md-72z1.37-appimage-build -v "$repo:$repo:ro" -v "$rt:$rt" \
    -e TAG -e NOSTRC_REVISION -e NOSTRC_FIPS_REVISION -e FEDORA -e MD_SMOKE_NAME=md-72z1.37-appimage-smoke \
    "$image" bash -euc "
export DEBIAN_FRONTEND=noninteractive
# As install_tools does for appimage: source packages for the closure offers.
sed -i 's/^Types: deb\$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
apt-get update --error-on=any
apt-get install -y --no-install-recommends git jq curl ca-certificates python3 file $packages
printf '#!/bin/sh\nexec /usr/bin/podman --remote --url unix://$sock \"\$@\"\n' > /usr/local/bin/podman
cat /usr/local/bin/podman
podman version --format '{{.Server.Version}}'
chmod 755 /usr/local/bin/podman
git config --global --add safe.directory '*'
cd $repo
RUNNER_TEMP=$rt bash packaging/release/linux.sh build appimage
"
