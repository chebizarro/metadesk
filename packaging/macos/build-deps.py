#!/usr/bin/env python3
"""Build the pinned native arm64 macOS 13 dependency closure, without Homebrew libraries.

Usage: build-deps.py NEW_ABSOLUTE_OUTPUT [--downloads CACHE]
OUTPUT is outside the source tree or in a Git-ignored directory of it.
Build tools (CMake, Meson, Ninja, pkg-config, make, Perl) must already be installed.
Archives, exact commands, logs, license texts and build trees are retained in OUTPUT.
No system-wide installs. This is a source-pinned recipe, not a bit-identical-build claim.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess
import sys
import tarfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent


sys.path.insert(0, str(HERE.parent))
from git_source import export_git_source
from output_dir import output_allowed


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('output', type=Path)
    ap.add_argument('--downloads', type=Path)
    ap.add_argument('--nostrc-repo', type=Path, required=True, help='read-only git repository containing the pinned nostrc and nostrc-fips commits')
    a = ap.parse_args()
    if platform.system() != 'Darwin' or platform.machine() != 'arm64':
        ap.error('this profile is native arm64 macOS only; x86_64/universal2 is follow-up work')
    out = a.output.resolve()
    if not a.output.is_absolute() or out.exists() or not output_allowed(REPO, out):
        ap.error('OUTPUT must be new, absolute and outside the source tree or Git-ignored')
    out.mkdir(parents=True)
    prefix = out / 'prefix'
    downloads = a.downloads.resolve() if a.downloads else out / 'downloads'
    downloads.mkdir(parents=True, exist_ok=True)
    for d in ('sources', 'build', 'logs', 'licenses'):
        (out / d).mkdir()
    prefix.mkdir()
    env = os.environ.copy()
    # Tools may come from Homebrew; target libraries and headers may not.
    for key in ('CPATH', 'C_INCLUDE_PATH', 'CPLUS_INCLUDE_PATH', 'LIBRARY_PATH',
                'DYLD_LIBRARY_PATH', 'DYLD_FALLBACK_LIBRARY_PATH', 'CMAKE_PREFIX_PATH',
                'CMAKE_LIBRARY_PATH', 'CMAKE_INCLUDE_PATH', 'CMAKE_TOOLCHAIN_FILE',
                'PKG_CONFIG_SYSROOT_DIR', 'PKG_CONFIG'):
        env.pop(key, None)
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    env.update(MACOSX_DEPLOYMENT_TARGET='13.0', CC='/usr/bin/clang', CXX='/usr/bin/clang++',
               SDKROOT=sdk, PKG_CONFIG_PATH='', PKG_CONFIG_LIBDIR=str(prefix / 'lib/pkgconfig'),
               CFLAGS=f'-O2 -arch arm64 -mmacosx-version-min=13.0 -isysroot {sdk}',
               CXXFLAGS=f'-O2 -arch arm64 -mmacosx-version-min=13.0 -isysroot {sdk}',
               CPPFLAGS=f'-I{prefix}/include', LDFLAGS=f'-L{prefix}/lib')
    jobs = os.environ.get('MD_DEPS_JOBS', '4')
    pins = json.loads((HERE / 'deps.lock.json').read_text())
    (out / 'deps.lock.json').write_text(json.dumps(pins, indent=2) + '\n')
    (out / 'toolchain.txt').write_text(subprocess.check_output(['clang', '--version'], text=True) +
        subprocess.check_output(['xcodebuild', '-version'], text=True) +
        f'SDKROOT={sdk}\nMACOSX_DEPLOYMENT_TARGET=13.0\n' +
        '\n'.join(f'{k}={v}' for k, v in sorted(env.items()) if k in
            ('CFLAGS', 'CXXFLAGS', 'CPPFLAGS', 'LDFLAGS', 'PKG_CONFIG_LIBDIR')) + '\n')

    def run(name, args, cwd=None):
        print(name + ': ' + shlex.join(map(str, args)), flush=True)
        with (out / 'logs' / (name + '.log')).open('a') as log:
            log.write('$ ' + shlex.join(map(str, args)) + '\n'); log.flush()
            subprocess.run(list(map(str, args)), cwd=cwd, env=env, stdout=log,
                           stderr=subprocess.STDOUT, check=True)

    sources = {}
    for pin in pins:
        name = pin['name']
        dest = out / 'sources' / name
        if pin['type'] == 'git':
            export_git_source(pin, dest, local_repo=a.nostrc_repo if name in ('nostrc', 'nostrc-fips') else None)
        elif pin['type'] == 'archive':
            archive = downloads / pin['archive']
            if not archive.exists():
                partial = archive.with_suffix(archive.suffix + '.partial')
                run('download-' + name, ['/usr/bin/curl', '--fail', '--location', '--proto', '=https',
                                        '--tlsv1.2', '--output', partial, pin['url']])
                partial.rename(archive)
            if hashlib.sha256(archive.read_bytes()).hexdigest() != pin['sha256']:
                raise SystemExit(f'SHA256 mismatch: {archive}')
            dest.mkdir()
            with tarfile.open(archive) as tar:
                for member in tar.getmembers():
                    member.name = member.name.partition('/')[2]
                    if member.name:
                        tar.extract(member, dest, filter='data')
        else:
            raise ValueError(f"{name}: unknown source type {pin['type']}")
        sources[name] = dest
        legal = out / 'licenses' / name
        legal.mkdir()
        for f in dest.iterdir():
            if f.is_file() and f.name.upper().startswith(('LICENSE', 'LICENCE', 'COPYING', 'NOTICE', 'PATENTS', 'AUTHORS')):
                shutil.copy2(f, legal / f.name)
        if not list(legal.iterdir()):
            raise SystemExit('missing upstream license files: ' + name)

    def cmake(name, *options, targets=None, install=True):
        build = out / 'build' / name
        run(name, ['cmake', '-S', sources[name], '-B', build, '-G', 'Ninja',
            '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_POLICY_VERSION_MINIMUM=3.5',
            '-DPKG_CONFIG_EXECUTABLE=' + shutil.which('pkg-config'),
            '-DPKG_CONFIG_USE_CMAKE_PREFIX_PATH=FALSE',
            '-DCMAKE_INSTALL_PREFIX=' + str(prefix), '-DCMAKE_INSTALL_LIBDIR=lib',
            '-DCMAKE_PREFIX_PATH=' + str(prefix), '-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew;/usr/local;/opt/local',
            '-DCMAKE_OSX_DEPLOYMENT_TARGET=13.0', '-DCMAKE_OSX_ARCHITECTURES=arm64',
            '-DCMAKE_OSX_SYSROOT=' + sdk, '-DCMAKE_INSTALL_RPATH=' + str(prefix / 'lib'),
            '-DBUILD_SHARED_LIBS=ON', *options])
        run(name, ['cmake', '--build', build, '--parallel', jobs] + (['--target', *targets] if targets else []))
        if install:
            run(name, ['cmake', '--install', build])

    def configure(name, *options):
        build = out / 'build' / name
        build.mkdir()
        run(name, [sources[name] / 'configure', '--prefix=' + str(prefix),
                   '--disable-static', '--enable-shared', *options], build)
        run(name, ['make', '-j', jobs], build)
        run(name, ['make', 'install'], build)

    build = out / 'build' / 'openssl'
    build.mkdir()
    run('openssl', [sources['openssl'] / 'Configure', 'darwin64-arm64-cc', 'shared',
                   'no-tests', 'no-module', '--prefix=' + str(prefix), '--libdir=lib'], build)
    run('openssl', ['make', '-j', jobs], build)
    run('openssl', ['make', 'install_sw'], build)
    # System libcurl can augment CURLOPT_CAINFO with Keychain roots. Use
    # the pinned OpenSSL for discovery so the packaged PEM is authoritative.
    cmake('curl', '-DBUILD_CURL_EXE=OFF', '-DBUILD_TESTING=OFF',
          '-DBUILD_LIBCURL_DOCS=OFF', '-DBUILD_MISC_DOCS=OFF', '-DCURL_DISABLE_LDAP=ON',
          '-DENABLE_THREADED_RESOLVER=ON', '-DCURL_USE_OPENSSL=ON',
          '-DOPENSSL_ROOT_DIR=' + str(prefix), '-DUSE_APPLE_SECTRUST=OFF',
          '-DCURL_CA_BUNDLE=/etc/ssl/cert.pem', '-DCURL_CA_PATH=none', '-DCURL_CA_FALLBACK=OFF',
          '-DCURL_USE_LIBPSL=OFF', '-DCURL_USE_LIBSSH2=OFF', '-DUSE_NGHTTP2=OFF',
          '-DCURL_BROTLI=OFF', '-DCURL_ZSTD=OFF')
    # Apple clang 21 compiles this configure probe (a deliberate wild write
    # under a SIGSEGV handler) into a program that never returns. The answer
    # on macOS is yes.
    configure('libsodium', 'ax_cv_check_cCATCHABLE_SEGV=yes')
    # Apple's libffi and zlib: GLib's build asks pkg-config.
    for pc, description, version, flags in (
            ('libffi', 'Apple SDK libffi (OS-owned, not redistributed)', '3.4', f'Libs: -lffi\nCflags: -I{sdk}/usr/include/ffi'),
            ('zlib', 'Apple SDK zlib (OS-owned, not redistributed)', '1.2.12', f'Libs: -lz\nCflags: -I{sdk}/usr/include')):
        (prefix / f'lib/pkgconfig/{pc}.pc').write_text(f'Name: {pc}\nDescription: {description}\nVersion: {version}\n{flags}\n')
    # The screenshot encoder is private to the host; zlib comes from the SDK.
    cmake('opus', '-DOPUS_BUILD_PROGRAMS=OFF', '-DOPUS_BUILD_TESTING=OFF')
    cmake('libogg', '-DBUILD_TESTING=OFF')
    configure('speexdsp')
    cmake('libpng', '-DPNG_SHARED=ON', '-DPNG_STATIC=OFF', '-DPNG_FRAMEWORK=OFF',
          '-DPNG_TESTS=OFF', '-DPNG_TOOLS=OFF', '-DZLIB_ROOT=' + sdk + '/usr')
    vterm = sources['libvterm']
    vterm_make = ['make', 'PREFIX=' + str(prefix), 'CC=' + env['CC'],
                  'CFLAGS=' + env['CFLAGS'], 'LDFLAGS=' + env['LDFLAGS']]
    run('libvterm', [*vterm_make, '-j', jobs, 'libvterm.la'], vterm)
    run('libvterm', [*vterm_make, 'install-inc', 'install-lib'], vterm)
    configure('libb2', '--disable-native', '--disable-openmp')
    cmake('cjson', '-DENABLE_CJSON_TEST=OFF', '-DENABLE_CJSON_UTILS=OFF')
    cmake('jansson', '-DJANSSON_BUILD_DOCS=OFF', '-DJANSSON_BUILD_SHARED_LIBS=ON', '-DJANSSON_WITHOUT_TESTS=ON')
    cmake('secp256k1', '-DSECP256K1_BUILD_BENCHMARK=OFF', '-DSECP256K1_BUILD_TESTS=OFF',
          '-DSECP256K1_BUILD_EXHAUSTIVE_TESTS=OFF', '-DSECP256K1_BUILD_CTIME_TESTS=OFF',
          '-DSECP256K1_ENABLE_MODULE_RECOVERY=ON')
    cmake('nsync', '-DNSYNC_ENABLE_TESTS=OFF')
    # The pinned nostrc SDK supplies no CA path to its shared LWS context.
    # Apply the app trust policy at the OpenSSL client context, after source
    # pin validation and before building any consumer of libwebsockets.
    tls = sources['libwebsockets'] / 'lib/tls/openssl/openssl-client.c'
    shutil.copyfile(HERE / 'macos_ca.h', tls.with_name('macos_ca.h'))
    run('libwebsockets-app-trust', ['patch', '-p1', '-F', '0', '-i',
                                    HERE / 'libwebsockets-app-trust.patch'], cwd=sources['libwebsockets'])
    cmake('libwebsockets', '-DLWS_WITHOUT_TESTAPPS=ON', '-DLWS_WITH_STATIC=OFF',
          '-DLWS_WITH_SHARED=ON', '-DLWS_WITH_HTTP3=OFF', '-DLWS_ROLE_QUIC=OFF',
          '-DLWS_WITH_GNUTLS=OFF', '-DLWS_WITH_LIBUV=OFF', '-DLWS_WITH_LIBEVENT=OFF',
          '-DLWS_WITH_GLIB=OFF', '-DLWS_WITH_ZLIB=OFF', '-DLWS_WITH_EXTERNAL_POLL=ON',
          '-DOPENSSL_ROOT_DIR=' + str(prefix))
    cmake('sdl2', '-DSDL_SHARED=ON', '-DSDL_STATIC=OFF', '-DSDL_TEST=OFF', '-DSDL_TESTS=OFF')
    cmake('libyuv', '-DLIBYUV_DISABLE_JPEG=ON', targets=['yuv', 'yuv_shared'], install=False)
    shutil.copytree(sources['libyuv'] / 'include', prefix / 'include', dirs_exist_ok=True)
    shutil.copy2(out / 'build/libyuv/libyuv.dylib', prefix / 'lib/libyuv.dylib')
    # Upstream libyuv has no pkg-config file; keep headers and the @rpath dylib
    # in this prefix so consumers do not fall back to an unversioned local copy.
    (prefix / 'lib/pkgconfig/libyuv.pc').write_text(f'''prefix={prefix}
libdir=${{prefix}}/lib
includedir=${{prefix}}/include
Name: libyuv
Description: pinned libyuv without JPEG
Version: 0.0.0
Libs: -L${{libdir}} -lyuv
Cflags: -I${{includedir}}
''')
    ffout = out / 'build/ffmpeg'
    env.update(MD_FFMPEG_JOBS=jobs, MD_FFMPEG_ARCH='arm64',
               MD_FFMPEG_CFLAGS=env['CFLAGS'], MD_FFMPEG_LDFLAGS=env['LDFLAGS'])
    run('ffmpeg', [REPO / 'packaging/ffmpeg/build-minimal-lgpl.sh', 'macos', sources['ffmpeg'], ffout])
    for sub in ('include', 'lib'):
        shutil.copytree(ffout / 'install' / sub, prefix / sub, dirs_exist_ok=True, symlinks=True)
    pc_dir = prefix / 'lib/pkgconfig'
    for pc in [*pc_dir.glob('libav*.pc'), pc_dir / 'libswresample.pc']:
        pc.write_text(pc.read_text().replace(str(ffout / 'install'), str(prefix)))
    codec_flags = shlex.split(subprocess.check_output(
        ['pkg-config', '--cflags', '--libs', 'libavcodec', 'libavutil'], env=env, text=True))
    run('codec-inventory', [env['CC'], *shlex.split(env['CFLAGS']),
        REPO / 'packaging/ffmpeg/verify-codecs.c', '-o', out / 'build/verify-codecs', *codec_flags])
    run('codec-inventory', [out / 'build/verify-codecs', 'h264_videotoolbox'])
    (sources['nostrc'] / 'SOURCE_REVISION').write_text(next(p['commit'] for p in pins if p['name'] == 'nostrc') + '\n')
    # Keep a targeted, GLib-free build: the full install also builds NIP-55L,
    # whose Keychain implementation at this pin requires GLib headers.
    cmake('nostrc', '-DBUILD_SHARED_LIBS=OFF', '-DNOSTR_WITH_GLIB=OFF',
          '-DNOSTR_USE_SYSTEM_NSYNC=ON', '-DBUILD_TESTING=OFF', '-DBUILD_TESTING_FRAMEWORK=OFF',
          '-DWITH_NOSTRDB=OFF', '-DLIBNOSTR_WITH_NOSTRDB=OFF', '-DBUILD_APPS=OFF',
          '-DBUILD_FIPS=OFF', '-DBUILD_RELAYD=OFF', '-DBUILD_LIBHANAMI=OFF',
          '-DBUILD_LIBMARMOT=OFF', '-DBUILD_LIBBLOSSOM=OFF', '-DBUILD_LIBPORTHOME=OFF',
          '-DBUILD_LIBVAULT=OFF', '-DBUILD_LIBVAULT_MARMOT=OFF', '-DBUILD_MARMOT_GOBJECT=OFF',
          '-DBUILD_NOSTR_GOBJECT=OFF', '-DBUILD_NOSTR_GTK=OFF', '-DSIGNET_ENABLE=OFF',
          '-DENABLE_NIP04=ON', '-DENABLE_NIP06=ON', '-DENABLE_NIP11=ON', '-DENABLE_NIP17=ON',
          '-DENABLE_NIP19=ON', '-DENABLE_NIP44=ON', '-DENABLE_NIP46=ON', '-DENABLE_NIP49=OFF',
          '-DENABLE_NIP51=ON', '-DENABLE_NIP78=ON', '-DENABLE_NIP55L=OFF', '-DENABLE_NIP5F=ON', '-DENABLE_NIP98=ON',
          '-DOPENSSL_ROOT_DIR=' + str(prefix),
          targets=['nostr', 'nostr_json', 'nostrgo', 'go_fiber', 'nip04', 'nip06', 'nip19',
                   'nip11', 'nostr_nip44_core', 'nostr_nip46_core', 'nostr_nip5f_core',
                   'nostr_nip51_core', 'nostr_nip78_core', 'nostr_nip98', 'nostr_nip17_core', 'nip05', 'nip65'], install=False)
    # The embedded FIPS node (md-yqcl.19): nostrc's libfipsnode as one static
    # archive from its own pinned revision, linked into libmetadesk. It needs
    # libyaml, libsodium and libglib-2.0 (g_uri_*, g_utf8_validate) on top of
    # what the prefix already holds; GLib brings PCRE2 and, with no libintl in
    # macOS, the proxy-libintl stub its own build falls back to.
    cmake('libyaml', '-DBUILD_TESTING=OFF')
    (prefix / 'lib/pkgconfig/yaml-0.1.pc').write_text(f'''prefix={prefix}
libdir=${{prefix}}/lib
includedir=${{prefix}}/include
Name: LibYAML
Description: pinned libyaml
Version: {next(p['version'] for p in pins if p['name'] == 'libyaml')}
Libs: -L${{libdir}} -lyaml
Cflags: -I${{includedir}}
''')
    cmake('pcre2', '-DPCRE2_BUILD_PCRE2GREP=OFF', '-DPCRE2_BUILD_TESTS=OFF', '-DBUILD_STATIC_LIBS=OFF',
          '-DPCRE2_SUPPORT_JIT=OFF')
    # GLib's wrap names this directory; with --wrap-mode=nodownload the pinned
    # export is the only source it can use.
    shutil.copytree(sources['proxy-libintl'], sources['glib'] / 'subprojects/proxy-libintl-0.5')
    glib_build = out / 'build/glib'
    run('glib', ['meson', 'setup', glib_build, sources['glib'], '--prefix', prefix, '--libdir', 'lib',
                 '--buildtype', 'release', '--wrap-mode', 'nodownload', '--default-library', 'shared',
                 '-Dproxy-libintl:default_library=static', '-Dtests=false', '-Dintrospection=disabled',
                 '-Dnls=disabled', '-Dman-pages=disabled', '-Ddocumentation=false', '-Ddtrace=disabled',
                 '-Dsystemtap=disabled', '-Dsysprof=disabled', '-Dselinux=disabled', '-Dxattr=false',
                 '-Dlibmount=disabled', '-Dlibelf=disabled'])
    run('glib', ['meson', 'compile', '-C', glib_build, '-j', jobs])
    run('glib', ['meson', 'install', '-C', glib_build, '--no-rebuild'])
    # The node's build writes its pkg-config Libs from what its shared library
    # loads and refuses @rpath names it cannot place: give the CMake-built
    # libraries it links their installed path as install name.
    for lib in ('libcurl.dylib', 'libyaml.dylib', 'libjansson.dylib', 'libnsync.dylib', 'libnsync_cpp.dylib', 'libsecp256k1.dylib'):
        real = (prefix / 'lib' / lib).resolve(strict=True)
        run('nostrc-fips', ['install_name_tool', '-id', real, real])
    node = next(p for p in pins if p['name'] == 'nostrc-fips')
    (sources['nostrc-fips'] / '.nostrc-commit').write_text(node['commit'] + '\n')
    # No nostrdb and the prefix's nsync: nothing from nostrc's submodules.
    # -fno-common: Apple clang makes lwIP's tentative globals common symbols,
    # ar's index omits those, and Xcode 26's ld -r then leaves the member that
    # defines ip_data out of the node archive.
    cmake('nostrc-fips', '-DCMAKE_C_FLAGS=' + env['CFLAGS'] + ' -fno-common',
          '-DBUILD_SHARED_LIBS=OFF', '-DCMAKE_POSITION_INDEPENDENT_CODE=ON',
          '-DNOSTR_USE_SYSTEM_NSYNC=ON', '-DWITH_NOSTRDB=OFF', '-DLIBNOSTR_WITH_NOSTRDB=OFF',
          '-DBUILD_FIPS=ON', '-DBUILD_APPS=OFF', '-DBUILD_NOSTR_GOBJECT=OFF', '-DBUILD_NOSTR_GTK=OFF',
          '-DBUILD_TESTING=OFF', '-DBUILD_TESTING_FRAMEWORK=OFF', '-DBUILD_BENCHMARKS=OFF',
          '-DBUILD_RELAYD=OFF', '-DBUILD_GROUNDHOG=OFF', '-DBUILD_LIBHANAMI=OFF', '-DBUILD_LIBBLOSSOM=OFF',
          '-DBUILD_LIBMARMOT=OFF', '-DBUILD_LIBPORTHOME=OFF', '-DBUILD_LIBVAULT=OFF',
          '-DBUILD_LIBVAULT_MARMOT=OFF', '-DBUILD_MARMOT_GOBJECT=OFF', '-DBUILD_VAULTCTL=OFF',
          '-DSIGNET_ENABLE=OFF', '-DNOSTR_ENABLE_GI=OFF', '-DOPENSSL_ROOT_DIR=' + str(prefix),
          targets=['fipsnode', 'fipsnode_static_archive'], install=False)
    run('nostrc-fips', ['cmake', '--install', out / 'build/nostrc-fips/fipsd', '--component', 'fipsnode',
                        '--prefix', prefix])
    # Apps link the archive only: no shared node library to ship or to find.
    for stale in [*(prefix / 'lib').glob('libfipsnode*.dylib'), prefix / 'lib/pkgconfig/libfipsnode.pc']:
        stale.unlink(missing_ok=True)
    if not (prefix / 'lib/pkgconfig/libfipsnode-static.pc').is_file():
        raise SystemExit('nostrc-fips installed no libfipsnode-static.pc')
    # What the archive contains beyond nostrc's own code.
    shutil.copy2(sources['nostrc-fips'] / 'third_party/lwip/COPYING', out / 'licenses/nostrc-fips/lwip-COPYING')
    shutil.copy2(sources['nostrc-fips'] / 'tools/fips-vectors/LICENSE.upstream',
                 out / 'licenses/nostrc-fips/fips-upstream-LICENSE')
    run('minimum-os', ['python3', HERE / 'macho.py', '13.0', prefix, out / 'build/nostrc/libjson'])
    print(f'Built {prefix}; nostrc source={sources["nostrc"]}, build={out / "build/nostrc"}')


if __name__ == '__main__':
    try:
        main()
    except subprocess.CalledProcessError as e:
        sys.exit(f'command failed ({e.returncode}); see OUTPUT/logs: {e.cmd}')
