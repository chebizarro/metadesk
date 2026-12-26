#!/usr/bin/env python3
"""Assemble the release only from a complete, same-revision package matrix."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile

import source_offers
from datetime import datetime, timezone

TEMPLATE = Path(__file__).resolve().parents[1] / 'RELEASE_NOTES_TEMPLATE.md'
DEBS = tuple(f'deb-{distro}{package}' for distro in ('ubuntu24.04', 'ubuntu26.04', 'debian13')
             for package in ('', '-manager'))
# arch: the Arch-native archive the AUR recipe downloads (md-njz4).
MATRIX = {(platform, arch) for platform in (*DEBS, 'rpm', 'arch', 'appimage', 'flatpak-Client', 'flatpak-Manager')
          for arch in ('x86_64', 'aarch64')} | {('dmg', 'arm64')}
NATIVE = {*DEBS, 'rpm', 'arch'}


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def prop(name, value):
    return {'name': f'org.metadesk:{name}', 'value': str(value)}


def component(kind, name, **kw):
    return {'type': kind, 'name': name, **kw}


def hashes(path):
    return [{'alg': 'SHA-256', 'content': sha(path)}]


def bundle_libraries(inventory):
    if 'bundles' in inventory:
        for name, bundle in inventory['bundles'].items():
            yield component('application', name, components=list(bundle_libraries(bundle)),
                            properties=[prop('bundle-identifier', bundle['bundle_identifier']),
                                        prop('main-executable', bundle['main_executable'])])
    for key in ('libraries', 'private_libraries', 'private_origins'):
        for name, info in inventory.get(key, {}).items():
            record = component('library', name)
            if isinstance(info, dict) and 'sha256' in info:
                record['hashes'] = [{'alg': 'SHA-256', 'content': info['sha256']}]
            yield record


def source_receipt(receipt, output, platform, arch):
    for needed in ('notices/COPYING.LGPLv2.1', 'records/configure-args.txt', 'records/configure.txt',
                   'records/config.h', 'records/config_components.h', 'records/config.log',
                   'records/toolchain.txt', 'records/codec-inventory.txt', 'records/encoders.txt',
                   'THIRD_PARTY_NOTICES.md', 'build-minimal-lgpl.sh'):
        if not (receipt / needed).is_file():
            raise ValueError(f'{receipt}: missing {needed}')
    packaging = TEMPLATE.parent
    if platform == 'dmg':
        pin = next(p for p in json.loads((packaging / 'macos/deps.lock.json').read_text()) if p['name'] == 'ffmpeg')
        profile = 'macos'
    else:
        modules = json.loads((packaging / 'flatpak/modules.json').read_text())['modules']
        pin = next(p for m in modules if m['name'] == 'ffmpeg-lgpl' for p in m['sources'] if p['type'] == 'archive')
        profile = 'container' if platform == 'appimage' else 'flatpak'
    upstream_name = pin['url'].rsplit('/', 1)[1]
    archive = receipt / pin.get('archive', upstream_name)
    if not archive.is_file() or sha(archive) != pin['sha256']:
        raise ValueError(f'{receipt}: source archive does not match producer pin')
    encoders = subprocess.check_output([packaging / 'ffmpeg/profile-encoders.sh', profile, arch], text=True).strip()
    codec_inventory = (receipt / 'records/codec-inventory.txt').read_text()
    passed = 'PASS: exact minimal codec/parser inventory; LGPL-2.1-or-later'
    if platform == 'dmg':
        per_app = re.split(r'(?m)^(Metadesk(?: Manager)?\.app)\n', codec_inventory)
        results = dict(zip(per_app[1::2], per_app[2::2]))
        if len(per_app) != 5 or set(results) != {'Metadesk.app', 'Metadesk Manager.app'} or not all(
                passed in result for result in results.values()):
            raise ValueError(f'{receipt}: missing runtime codec verification for both DMG apps')
    if ((receipt / 'records/profile.txt').read_text().strip() != profile or
            (receipt / 'records/encoders.txt').read_text().strip() != encoders or
            passed not in codec_inventory):
        raise ValueError(f'{receipt}: missing matching profile and runtime verification')
    shutil.make_archive(str(output), 'gztar', receipt.parent, receipt.name)
    return upstream_name.removeprefix('ffmpeg-').split('.tar.', 1)[0], encoders, pin['sha256']


def measured(packages, out, commit, nostrc, version, link):
    """Verify every package receipt and copy its asset into OUT.

    Each receipt must be for a matrix cell, at most once, from this exact
    source and nostrc pin; private FFmpeg and other redistributed libraries
    must have their source receipts and reviewed routes. Returns the cells
    seen with each asset's SBOM component, manifest entry and notes rows."""
    closure_contents = {
        'appimage': 'exact Ubuntu source packages, distro patches/copyright and AppImage runtime/libfuse '
                    'source, patch and notices.',
        'dmg': 'source of the bundled GLib dylib and of proxy-libintl, linked into it, with the build recipe.'}
    seen = set()
    components, manifest, rows, source_rows, closure_rows = [], [], [], [], []
    for path in sorted(packages.glob('*/*.json')):
        receipt = json.loads(path.read_text())
        name, platform, arch = (receipt[k] for k in ('asset', 'platform', 'arch'))
        cell = platform, arch
        if cell not in MATRIX or cell in seen or path.name != name + '.json' or (out / name).exists():
            raise ValueError(f'unexpected or duplicate package: {path}')
        if receipt['revision'] != commit or receipt['nostrc'] != nostrc:
            raise ValueError(f'{name}: source pin does not match release')
        seen.add(cell)
        asset = out / name
        shutil.copyfile(path.with_name(name), asset)
        libraries = list(bundle_libraries(receipt['inventory']))
        codec = 'System FFmpeg (not bundled)'
        if platform not in NATIVE:
            source_name = name + '.ffmpeg-source'
            ffmpeg_version, encoders, source_hash = source_receipt(
                path.with_name(name + '.ffmpeg'), out / source_name, platform, arch)
            source_name += '.tar.gz'
            codec = f'FFmpeg {ffmpeg_version} LGPL, `h264` decode/parser, `{encoders}`'
            receipt.update(ffmpeg_source=source_name, ffmpeg_source_sha256=source_hash)
            source_rows.append(f'- `{name}`: {link(source_name)} (archive SHA-256 `{sha(out / source_name)}`; '
                               f'upstream FFmpeg archive SHA-256 `{source_hash}`).')
            libraries.append(component('library', 'FFmpeg', version=ffmpeg_version,
                                       licenses=[{'license': {'id': 'LGPL-2.1-or-later'}}],
                                       properties=[prop('encoders', encoders), prop('source-sha256', source_hash)]))
        offers = path.with_name(name + '.closure')
        receipt['source_offers'] = source_offers.verify(receipt, offers, receipt.get('ffmpeg_source'))
        if platform in closure_contents:
            closure_name = offers.name + '-source.tar'
            with tarfile.open(out / closure_name, 'w') as archive:
                archive.add(offers, arcname=offers.name)
            receipt.update(closure_source=closure_name, closure_source_sha256=sha(out / closure_name))
            closure_rows.append(f'- `{name}`: {link(closure_name)} — {closure_contents[platform]}')
        signing = receipt['signing'] if receipt['signing'] != 'ad-hoc' else 'Unsigned DMG; ad-hoc apps'
        rows.append(f'| {link(name)} | {platform} / {arch} | {asset.stat().st_size:,} | {signing} | PASS | '
                    f'{codec} | `{sha(asset)}` |')
        components.append(component('application', name, version=version, hashes=hashes(asset),
                                    properties=[prop('platform', platform), prop('architecture', arch),
                                                prop('signing', signing), prop('codec-policy', codec)],
                                    components=libraries))
        manifest.append(receipt)
    return seen, components, manifest, rows, source_rows, closure_rows


def common_components(nostrc):
    return [component('library', 'nostrc', version=nostrc, externalReferences=[
                {'type': 'vcs', 'url': f'https://github.com/chebizarro/nostrc/tree/{nostrc}'}]),
            component('library', 'Dear ImGui', version='1.90.4', licenses=[{'license': {'id': 'MIT'}}])]


def bom(components, version, commit, now, properties=()):
    return {'bomFormat': 'CycloneDX', 'specVersion': '1.6', 'version': 1,
            'metadata': {'timestamp': now.isoformat(), 'component': component(
                'application', 'metadesk', version=version,
                properties=[prop('git-revision', commit), *properties],
                licenses=[{'license': {'id': 'MIT'}}])}, 'components': components}


def release_pins():
    tag, nostrc = os.environ['TAG'], os.environ['NOSTRC_REVISION']
    if not re.fullmatch(r'v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z]+(\.[0-9A-Za-z]+)*)?', tag):
        raise ValueError('invalid tag')
    return tag, tag.removeprefix('v'), nostrc


def write_records(out, components, manifest, version, commit, now, properties=()):
    (out / 'metadesk.cdx.json').write_text(json.dumps(bom(components, version, commit, now, properties), indent=2) + '\n')
    (out / 'build-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    (out / 'SHA256SUMS').write_text(''.join(f'{sha(path)}  {path.name}\n' for path in sorted(out.iterdir())))


def sbom_only(packages, out):
    """CycloneDX SBOM and build manifest over a measured part of the matrix.

    For qualification of the artifacts actually built: every receipt passes
    the same checks as a release, but missing cells are allowed and no
    release asset (source archive, installer, cask, notes) is produced."""
    tag, version, nostrc = release_pins()
    commit = subprocess.check_output(['git', 'rev-parse', 'HEAD'], text=True).strip()
    out.mkdir()
    seen, components, manifest, *_ = measured(packages, out, commit, nostrc, version, lambda name: name)
    if not seen:
        raise ValueError('no package receipts')
    cells = ' '.join(f'{platform}/{arch}' for platform, arch in sorted(seen))
    write_records(out, components + common_components(nostrc), manifest, version, commit,
                  datetime.now(timezone.utc), [prop('measured-cells', cells), prop('release-matrix', 'partial')])


def assemble(packages, out):
    tag, version, nostrc = release_pins()
    trigger_sha, repo = os.environ['GITHUB_SHA'], os.environ['GITHUB_REPOSITORY']
    commit = subprocess.check_output(['git', 'rev-parse', f'{trigger_sha}^{{commit}}'], text=True).strip()
    if subprocess.check_output(['git', 'rev-parse', 'HEAD'], text=True).strip() != commit:
        raise ValueError('checkout does not match workflow SHA')
    now = datetime.now(timezone.utc)
    out.mkdir()
    base = f'https://github.com/{repo}'

    def link(name):
        return f'[{name}]({base}/releases/download/{tag}/{name})'

    seen, components, manifest, rows, source_rows, closure_rows = measured(
        packages, out, commit, nostrc, version, link)
    if seen != MATRIX:
        raise ValueError(f'missing required package cells: {sorted(MATRIX - seen)}')

    source = f'metadesk-{version}-source.tar.gz'
    with (out / source).open('wb') as stream:
        subprocess.run(['git', '-c', 'tar.tar.gz.command=gzip -n', 'archive', '--format=tar.gz',
                        f'--prefix=metadesk-{version}/', commit], stdout=stream, check=True)
    # The installer script, naming this release instead of looking one up.
    script = (TEMPLATE.parents[1] / 'install.sh').read_text()
    unset = 'tag=   # the copy attached to a release names that release here\n'
    if script.count(unset) != 1:
        raise ValueError('install.sh has no single release line to fill in')
    (out / 'install.sh').write_text(script.replace(unset, f'tag={tag}\n'))
    dmg = next(receipt['asset'] for receipt in manifest if receipt['platform'] == 'dmg')
    cask = out / 'metadesk.rb'
    with cask.open('w') as stream:
        subprocess.run([sys.executable, str(Path(__file__).resolve().parents[1] / 'homebrew/render.py'),
                        version, f'{base}/releases/download/{tag}/{dmg}', sha(out / dmg)],
                       stdout=stream, check=True)
    components.append(component('file', cask.name, hashes=hashes(cask)))
    components.append(component('file', 'install.sh', hashes=hashes(out / 'install.sh')))
    components.append(component('file', source, hashes=hashes(out / source)))
    write_records(out, components + common_components(nostrc), manifest, version, commit, now)

    notes = TEMPLATE.read_text()
    notes = re.sub(r'^> Release editor:.*?\n\n', '', notes, flags=re.S | re.M)
    notes = notes.replace('<COMMIT>', f'`{commit}`', 1).replace('<COMMIT>', f'`{nostrc}`', 1)
    replacements = {
        'VERSION': version, 'DATE': now.date().isoformat(),
        'USER_VISIBLE_CHANGES': (
            'The Linux Manager is now also a normal package, `metadesk-manager`, for Ubuntu 24.04, Ubuntu 26.04 and '
            'Debian 13: `install.sh --manager` installs it there. Unlike the Flatpak it can use signers on the same '
            'computer, approve clients of a host running there, and show and scan QR codes.\n'
            '- The .deb and .rpm packages can use a signer app on the same computer over D-Bus (NIP-55L), such as '
            'Grotto: `--dbus-signer` or `--auto-signer`. The app asks you once to allow metadesk. This never worked '
            'in earlier versions.\n'
            '- A signer on your phone or another device (NIP-46) can now be paired in both Managers: paste the '
            'signer’s `bunker://` link, or let it scan a QR code (Flatpak: copy the code). On the command line it is '
            '`metadesk-host account pair`. Earlier versions could only import a credentials file that no signer '
            'produces.\n'
            '- The client now hears the host’s answer when your account’s message relays differ from the host’s '
            'relay. Before, it timed out.\n'
            '- A host on GNOME 46 no longer stops with “required input unavailable” after you allow remote control. '
            'Update the host for this.\n'
            '- An unavailable remote signer now reports where restore failed instead of a generic signer error. '
            'After a bunker restart, restore can send the NIP-46 connect request again. Update the client and '
            'Manager together: managed launch uses protocol v5.\n'
            '- A large frame that is still making progress no longer looks like a silent peer. Busy relay inboxes '
            'make room for session traffic, and embedded FIPS shutdown is bounded.\n'
            '- Embedded FIPS handles traversal offers that arrive before peer admission and tries private '
            'candidates for peers that share a public address.\n'
            '- Windows builds use the shipped CA bundle for relay TLS. If video cannot deliver its first frame, '
            'the host reports that reason and stays available for the next connection. Windows installers are '
            'not part of this prerelease.\n'
            '- Release checks now exercise a real TCP-refused relay dial, distinguish an inactive Mac display '
            'from a capture regression, build both Manager snapshot test executables, and check notification '
            'retry intervals at the writer.'),
        'KNOWN_LIMITATIONS': (
            'On Linux, someone at the host has to accept the desktop’s prompt for screen sharing and Wayland control. '
            'Wayland control was tried on a live GNOME 46 desktop only; on Ubuntu 26.04 and Debian 13 the packages '
            'were tested without a desktop session. '
            'No Windows or Intel Mac package. The packages are unsigned and the macOS apps are ad-hoc signed. The '
            'embedded FIPS node has been tested between processes on one machine, through a private relay; meeting '
            'across real home networks and NATs has not been qualified. Its relays must support event expiration '
            '(NIP-40). The Linux host is in the .deb and .rpm only; the AppImage and Flatpaks contain the client. QR '
            'display and scan are not in the Flatpak Manager. Remote signers that ask for approval on a web page '
            '(`auth_url`) can’t be paired yet. The .rpm has no Manager; use the Flatpak. Discovered relay addresses are checked before use but '
            'not again at connect time. The macOS Manager has not been qualified by hand with real signers, '
            'VoiceOver or keyboard-only use (md-b9zo, md-8xlg, md-wdi3), and the cross-platform end-to-end matrix is '
            'incomplete.'),
        'ARTIFACT_OS_ARCH_URL_AND_SHA256': '\n\n| Download | Target | Bytes | Signing | Smoke | Codec policy | SHA-256 |\n'
            '|---|---|---:|---|---|---|---|\n' + '\n'.join(rows) + '\n\n' +
            f'{link(source)} · {link("SHA256SUMS")} · {link("install.sh")}. Draft assets can be downloaded from the attachments below.',
        'INSTALL_COMMAND': f'curl -fsSL {base}/releases/download/{tag}/install.sh | sh',
        'SBOM_AND_MANIFEST_URL': f'{link("metadesk.cdx.json")} and {link("build-manifest.json")}',
        'REPRODUCIBILITY_URL': 'Per-bundle source/records archives below',
        'FFMPEG_SOURCE_TABLE': '\n'.join(source_rows),
        'REPLACEMENT_INSTRUCTIONS_URL': f'[Packaging instructions]({base}/blob/{commit}/packaging/README.md#lgpl-library-replacement)',
        'RELINK_OBJECTS_URL_OR_NOT_APPLICABLE': 'Not applicable to shared libraries. The AppImage runtime attachment contains the runtime program source, patched libfuse source and the recipe to rebuild/relink it separately.',
        'COMPONENT_SOURCE_LINKS_AND_LICENSE_TEXT_LOCATIONS': '\n' + '\n'.join(closure_rows) +
            '\n\nFlatpak GNOME Platform is installed separately; only the app payload is redistributed. '
            'See each asset’s manifest entry for the library-to-source and copyright mapping. '
            'The owner must review these offers and verify the attachments before public distribution.',
        'DISTRO_COPYRIGHT_AND_SOURCE_INSTRUCTIONS': 'Use Ubuntu, Debian, Fedora or Arch package metadata and the matching distro source packages.',
    }
    for key, value in replacements.items():
        notes = notes.replace(f'<{key}>', value)
    if re.search(r'<[A-Z][A-Z_0-9/]*>', notes):
        raise ValueError('unexpanded release notes placeholders')
    for name in ('LICENSE', 'THIRD_PARTY_NOTICES.md'):
        notes = notes.replace(f'../{name}', f'{base}/blob/{commit}/{name}')
    (out / 'release-notes.md').write_text(notes + '\n<!-- metadesk-release-workflow -->\n')
    print('\n'.join(rows))


if __name__ == '__main__':
    if sys.argv[1:2] == ['--sbom-only'] and len(sys.argv) == 4:
        sbom_only(Path(sys.argv[2]), Path(sys.argv[3]))
    elif len(sys.argv) == 3:
        assemble(Path(sys.argv[1]), Path(sys.argv[2]))
    else:
        sys.exit('usage: assemble.py [--sbom-only] PACKAGES NEW_OUTPUT')
