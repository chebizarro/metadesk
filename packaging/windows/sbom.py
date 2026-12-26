#!/usr/bin/env python3
"""CycloneDX SBOM for the Windows MSI, from its verified stage inventory.

The hosted release assembler (packaging/release/assemble.py) writes the SBOM
for the release matrix; the ARM64 MSI is built natively outside that workflow,
so this describes it with the same component shapes. Every staged PE must
still match runtime-manifest.json and the staged source inputs must be the
reviewed lock, so the SBOM cannot describe a modified stage."""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'release'))
from assemble import component, hashes, prop, sha  # noqa: E402
from notices import archive_version  # noqa: E402

LOCK = Path(__file__).with_name('sources.lock.json')


def license_named(name):
    return [{'license': {'name': name}}]


def license_id(spdx):
    return [{'license': {'id': spdx}}]


def payload(stage, manifest, lock):
    """The MSI's contents: every PE with its hash and MSYS2 package, then the
    statically linked and source-built inputs that have no file of their own."""
    parts = []
    for name, entry in sorted(manifest['files'].items()):
        if sha(stage / name) != entry['sha256']:
            raise ValueError(f'staged {name} does not match runtime-manifest.json')
        record = component('library' if name.endswith('.dll') else 'application', name,
                           hashes=[{'alg': 'SHA-256', 'content': entry['sha256']}])
        if 'package' in entry:
            package, version = entry['package'].rsplit(' ', 1)
            record.update(version=version, licenses=license_named(entry['license']),
                          properties=[prop('msys2-package', package)])
        parts.append(record)
    ffmpeg = lock['ffmpeg']
    parts.append(component('library', 'FFmpeg', version=ffmpeg['commit'], licenses=license_id('LGPL-2.1-or-later'),
                           externalReferences=[{'type': 'vcs', 'url': ffmpeg['url']}],
                           properties=[prop('profile', 'windows'),
                                       prop('corresponding-source-sha256', manifest['ffmpeg_source_sha256'])]))
    node = manifest['embedded_fips_node']
    parts.append(component('library', 'nostrc', version=node['source']['commit'],
                           externalReferences=[{'type': 'vcs', 'url': node['source']['url']}],
                           properties=[prop('linkage', 'static'), prop('linked-into', node['library']),
                                       prop('source-patch-sha256', node['source_patch']['sha256'])]))
    secp = lock['secp256k1']
    parts.append(component('library', 'secp256k1', version=secp['commit'], licenses=license_id('MIT'),
                           externalReferences=[{'type': 'vcs', 'url': secp['url']}],
                           properties=[prop('linkage', 'static')]))
    for name, receipt in sorted(manifest['static_libraries'].items()):
        parts.append(component('library', name, version=archive_version(receipt['source']['url']),
                               licenses=license_id(receipt['license']),
                               externalReferences=[{'type': 'distribution', 'url': receipt['source']['url']}],
                               properties=[prop('linkage', receipt['linkage']),
                                           prop('source-sha256', receipt['source']['sha256'])]))
    parts.append(component('library', 'Dear ImGui', version='1.90.4', licenses=license_id('MIT')))
    ca = manifest['ca_bundle']
    parts.append(component('data', 'cacert.pem', version=ca['version'], licenses=license_id('MPL-2.0'),
                           hashes=[{'alg': 'SHA-256', 'content': ca['sha256']}],
                           externalReferences=[{'type': 'distribution', 'url': ca['source']}]))
    return parts


def build(stage, msi, revision, signing, now=None):
    match = re.fullmatch(r'metadesk-([0-9A-Za-z.-]+)-arm64\.msi', msi.name)
    if not match:
        raise ValueError(f'not a Windows ARM64 MSI name: {msi.name}')
    if not re.fullmatch(r'[0-9a-f]{40}', revision):
        raise ValueError('revision must be a full git commit')
    if (stage / 'source-inputs.json').read_bytes() != LOCK.read_bytes():
        raise ValueError('staged source inputs do not match the reviewed Windows source lock')
    # build-msi.ps1 -Sign rewrites the manifest with PowerShell 5.1, which adds a BOM.
    manifest = json.loads((stage / 'runtime-manifest.json').read_text(encoding='utf-8-sig'))
    lock = json.loads(LOCK.read_text())
    version = match[1]
    now = now or datetime.now(timezone.utc)
    package = component('application', msi.name, version=version, hashes=hashes(msi),
                        properties=[prop('platform', 'msi'), prop('architecture', 'arm64'),
                                    prop('signing', signing)],
                        components=payload(stage, manifest, lock))
    return {'bomFormat': 'CycloneDX', 'specVersion': '1.6', 'version': 1,
            'metadata': {'timestamp': now.isoformat(), 'component': component(
                'application', 'metadesk', version=version, properties=[prop('git-revision', revision)],
                licenses=license_id('MIT'))},
            'components': [package]}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--stage', type=Path, required=True)
    p.add_argument('--msi', type=Path, required=True)
    p.add_argument('--revision', required=True, help='full git commit the stage was built from')
    p.add_argument('--signing', required=True, choices=('unsigned', 'authenticode'))
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    if a.output.exists():
        raise SystemExit('output must be new')
    a.output.write_text(json.dumps(build(a.stage, a.msi, a.revision, a.signing), indent=2) + '\n')
    print(f'Wrote {a.output}')


if __name__ == '__main__':
    main()
