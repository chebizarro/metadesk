# Source0: release source including packaging/linux. Source1: exact nostrc source.
# Offline builds: both archives and all submodules must be complete; no fetches.
# Bound GCC LTO workers as well as make/ninja on small shared builders.
%global _smp_build_ncpus 2
%global _smp_mflags -j2
%global _lto_cflags -flto=2 -ffat-lto-objects
%global nostrc_revision e61df5198abef58f079a22ff1e1b5b9971879eee
%global nostrc_fips_revision e61df5198abef58f079a22ff1e1b5b9971879eee
%global base_version 0.1.0
# A release build passes its tag's suffix: --define "prerelease alpha.5".
%bcond_with manager
Name:           metadesk
Version:        %{base_version}%{?prerelease:~%{prerelease}}
Release:        1%{?dist}
Summary:        Authenticated desktop host and video client
License:        MIT AND Apache-2.0 AND BSD-3-Clause
URL:            https://github.com/chebizarro/metadesk
Source0:        metadesk-%{version}.tar.gz
Source1:        nostrc-%{nostrc_revision}.tar.gz
# The nostrc revision the embedded FIPS node (libfipsnode) is built from.
Source2:        nostrc-fips-%{nostrc_fips_revision}.tar.gz
BuildRequires:  gcc gcc-c++ cmake meson ninja-build python3 binutils patchelf
BuildRequires:  pkgconfig(libavcodec) >= 60
BuildRequires:  pkgconfig(libavutil) >= 58
# The host ELF generates the libpng runtime Requires.
BuildRequires:  pkgconfig(libpng)
BuildRequires:  pkgconfig(vterm) >= 0.3.3
BuildRequires:  pkgconfig(libsystemd)
BuildRequires:  pkgconfig(opus) pkgconfig(ogg) pkgconfig(libswresample) pkgconfig(speexdsp)
BuildRequires:  pkgconfig(sdl2) pkgconfig(libpipewire-0.3) pkgconfig(atspi-2)
BuildRequires:  pkgconfig(glib-2.0) pkgconfig(gio-unix-2.0) pkgconfig(libsecret-1)
BuildRequires:  pkgconfig(xcb-xinput) >= 1.15
BuildRequires:  pkgconfig(xcb) >= 1.15
BuildRequires:  pkgconfig(xau)
BuildRequires:  pkgconfig(libei-1.0) >= 1.2
BuildRequires:  pkgconfig(xkbcommon) >= 1.0
BuildRequires:  pkgconfig(libudev) pkgconfig(dbus-1) pkgconfig(uuid)
BuildRequires:  pkgconfig(libcurl) pkgconfig(libwebsockets) pkgconfig(openssl)
BuildRequires:  pkgconfig(libsecp256k1) pkgconfig(jansson) pkgconfig(libcjson)
BuildRequires:  pkgconfig(libb2) libyuv-devel libsodium-devel bzip2-devel
BuildRequires:  pkgconfig(yaml-0.1)
BuildRequires:  systemd-rpm-macros
%if %{with manager}
BuildRequires:  pkgconfig(gtk4) >= 4.14
BuildRequires:  pkgconfig(libadwaita-1) >= 1.5
BuildRequires:  pkgconfig(gdk-pixbuf-2.0) pkgconfig(libqrencode) pkgconfig(zbar)
%endif
Provides:       bundled(nsync) = 1.30.0
Recommends:     pipewire xdg-desktop-portal
Suggests:       fipsd

%description
Desktop accessibility, authenticated remote control and low-latency video.
Uses system FFmpeg. Cisco OpenH264 is optional and loaded at runtime.
OpenH264 is never bundled.

%prep
%autosetup -n metadesk-%{version}
%{__tar} -xf %{SOURCE1} -C ..
# Supplied source archive must identify the exact upstream revision.
test "$(cat ../nostrc/.nostrc-commit)" = "%{nostrc_revision}"
%{__tar} -xf %{SOURCE2} -C ..
test "$(cat ../nostrc-fips/.nostrc-commit)" = "%{nostrc_fips_revision}"

%build
work=$(realpath ..)
./packaging/linux/build-nsync.sh "$work/nostrc" "$work/nsync-build" "$work/nsync-prefix"
export CFLAGS="%{optflags} -I$work/nsync-prefix/include"
export CXXFLAGS="%{optflags} -I$work/nsync-prefix/include"
export LDFLAGS="%{build_ldflags} -L$work/nsync-prefix/lib"
export LIBRARY_PATH="$work/nsync-prefix/lib"
export C_INCLUDE_PATH="$work/nsync-prefix/include"
export CMAKE_PREFIX_PATH="$work/nsync-prefix"
./packaging/linux/build-nostrc.sh "$work/nostrc" "$work/nostrc-build"
./packaging/linux/static-json.py "$work/nostrc-build" "$work/nostrc-static"
%if %{with manager}
export MD_NATIVE_MANAGER=true
%endif
# The node's archive is one partially linked object; with LTO objects that
# link leaves libgo's assembly context switch undefined. Build it without.
# Nor with -fexceptions: no C++ code calls into it, and on x86_64 its private
# copy of GCC's personality reference displaces the one libmetadesk needs.
(
nolto() { printf '%s\n' "$1" | sed -E 's/-flto(=[^ ]*)?//g; s/-ffat-lto-objects//g; s/-fexceptions//g'; }
CFLAGS=$(nolto "$CFLAGS"); CXXFLAGS=$(nolto "$CXXFLAGS"); LDFLAGS=$(nolto "$LDFLAGS")
export CFLAGS CXXFLAGS LDFLAGS
./packaging/linux/build-fipsnode.sh "$work/nostrc-fips" "$work/fipsnode-build" "$work/fipsnode-prefix"
)
export MD_FIPSNODE_PREFIX="$work/fipsnode-prefix"
export MD_RELEASE_TAG="v%{base_version}%{?prerelease:-%{prerelease}}"
./packaging/linux/build.sh native "$PWD" "$work/nostrc" "$work/nostrc-static" "$work/native-build"
./packaging/linux/produce.py native "$PWD" "$work/native-build" "$work/nostrc" "$work/native-output" --keep-debug \
  --fipsnode-revision "%{nostrc_fips_revision}"

%install
mkdir -p %{buildroot}
cp -a ../native-output/tree/usr %{buildroot}/

%check
LD_LIBRARY_PATH="../native-output/tree/usr/lib/metadesk" ../native-output/tree/usr/bin/metadesk-host --help
LD_LIBRARY_PATH="../native-output/tree/usr/lib/metadesk" ../native-output/tree/usr/bin/metadesk-client --help

%files
%license /usr/share/doc/metadesk/LICENSE
%doc /usr/share/doc/metadesk/THIRD_PARTY_NOTICES.md
%license /usr/share/doc/metadesk/*-LICENSE*
%license /usr/share/doc/metadesk/lwip-COPYING
%{_mandir}/man1/metadesk-*.1*
/usr/bin/metadesk-host
/usr/bin/metadesk-client
%if %{with manager}
/usr/bin/metadesk-manager
/usr/share/applications/org.metadesk.Manager.desktop
/usr/share/icons/hicolor/scalable/apps/org.metadesk.Manager.svg
/usr/share/metainfo/org.metadesk.Manager.metainfo.xml
/usr/share/glib-2.0/schemas/org.metadesk.Manager.gschema.xml
%endif
/usr/lib/metadesk/
/usr/lib/systemd/user/metadesk-host.service
%{_datadir}/metadesk/

%changelog
* Sun Nov 22 2026 Chris Daley <chebizarro@gmail.com> - 0.1.0-1
- Initial native package with system FFmpeg and pinned static nostrc.
