#!/usr/bin/env python3
"""Portable authoring tests; native MSI gates live in test-install.ps1."""
import importlib.util
from pathlib import Path
import shutil
import tempfile
import unittest
from msi_version import product_version
import hashlib
import json
import sbom
import xml.etree.ElementTree as ET

ROOT = Path(__file__).parent
spec = importlib.util.spec_from_file_location('harvest', ROOT / 'harvest.py')
harvest = importlib.util.module_from_spec(spec)
spec.loader.exec_module(harvest)
N = {'w': harvest.NS}
spec = importlib.util.spec_from_file_location('stage', ROOT / 'stage.py')
stage_module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stage_module)


class PackagingTests(unittest.TestCase):
    def test_stable_component_identity_and_user_keypaths(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp) / 'stage'
            (stage / 'licenses/a').mkdir(parents=True)
            (stage / 'metadesk-host.exe').write_bytes(b'fixture')
            (stage / 'licenses/a/LICENSE').write_text('fixture')
            one, two = Path(tmp) / 'one.wxs', Path(tmp) / 'two.wxs'
            harvest.harvest(stage, one)
            harvest.harvest(stage, two)
            self.assertEqual(one.read_bytes(), two.read_bytes())
            root = ET.parse(one)
            components = root.findall('.//w:Component', N)
            self.assertEqual(len(components), 4)
            for comp in components:
                key = comp.find('w:RegistryValue', N)
                self.assertEqual(key.get('Root'), 'HKCU')
                self.assertEqual(key.get('KeyPath'), 'yes')
            self.assertEqual(len(root.findall('.//w:RemoveFolder', N)), 2)
            old = {c.get('Id'): c.get('Guid') for c in components}
            (stage / 'new.txt').write_text('fixture')
            harvest.harvest(stage, two)
            new = {c.get('Id'): c.get('Guid') for c in ET.parse(two).findall('.//w:Component', N)}
            self.assertTrue(all(new[k] == v for k, v in old.items()))

    def test_ca_bundle_staged_and_harvested(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build, stage = root / 'build', root / 'stage'
            build.mkdir()
            (stage / 'licenses').mkdir(parents=True)
            source = ROOT.parent / 'macos/ca/cacert-2026-12-03.pem'
            shutil.copyfile(source, build / 'cacert.pem')
            receipt = stage_module.stage_ca(ROOT.parent.parent, build, stage)
            self.assertEqual(receipt['license'], 'MPL-2.0')
            self.assertEqual(receipt['sha256'], stage_module.sha(stage / 'cacert.pem'))
            wxs = root / 'payload.wxs'
            harvest.harvest(stage, wxs)
            names = {Path(node.get('Source').replace(chr(92), '/')).name for node in ET.parse(wxs).findall('.//w:File', N)}
            self.assertTrue({'cacert.pem', 'cacert-MPL-2.0.txt'} <= names)
            (build / 'cacert.pem').write_bytes(b'not the pinned bundle')
            with self.assertRaisesRegex(ValueError, 'CA bundle SHA256 mismatch'):
                stage_module.stage_ca(ROOT.parent.parent, build, stage)

    def test_static_libvterm_license_and_receipt(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            inputs, stage = root / 'inputs', root / 'stage'
            (inputs / 'libvterm').mkdir(parents=True)
            (stage / 'licenses').mkdir(parents=True)
            (inputs / 'libvterm/LICENSE').write_text('MIT fixture')
            lock = {'libvterm': {'url': 'https://example.invalid/libvterm-0.3.3.tar.gz',
                                 'sha256': 'a' * 64}}
            receipt = stage_module.stage_vterm(inputs, stage, lock)
            self.assertEqual(receipt, {
                'linkage': 'static', 'license': 'MIT', 'license_path': 'licenses/libvterm-LICENSE',
                'source': lock['libvterm']})
            self.assertEqual((stage / 'licenses/libvterm-LICENSE').read_text(), 'MIT fixture')
            (inputs / 'libvterm/LICENSE').unlink()
            with self.assertRaisesRegex(ValueError, 'no LICENSE'):
                stage_module.stage_vterm(inputs, stage, lock)

    def test_static_libvterm_symbol_gate(self):
        stage_module.require_static_vterm('0000000140001000 T vterm_new\n', 'metadesk-host.exe')
        for symbols in ('', '0000000140001000 U vterm_new\n', '0000000140001000 T vterm_new_x\n'):
            with self.subTest(symbols=symbols), self.assertRaisesRegex(ValueError, 'statically link libvterm'):
                stage_module.require_static_vterm(symbols, 'metadesk-client.exe')

    def test_msi_version_order(self):
        versions = ['0.1.0-dev', '0.1.0-alpha.5', '0.1.0-alpha.6', '0.1.0-alpha.63',
                    '0.1.0-beta.1', '0.1.0-beta.63', '0.1.0-rc.1', '0.1.0-rc.63',
                    '0.1.0', '0.1.1-alpha.1', '0.1.1', '0.2.0-alpha.1', '255.255.255']
        mapped = [product_version(version) for version in versions]
        self.assertEqual(mapped, ['0.0.0', '0.1.5', '0.1.6', '0.1.63', '0.1.65',
                                  '0.1.127', '0.1.129', '0.1.191', '0.1.255', '0.1.257',
                                  '0.1.511', '0.2.1', '255.255.65535'])
        ordered = [tuple(map(int, item.split('.'))) for item in mapped]
        self.assertTrue(all(a < b for a, b in zip(ordered, ordered[1:])))

    def test_msi_version_rejects_out_of_range_or_ambiguous_versions(self):
        for version in ('256.1.0', '0.256.0', '0.1.256', '0.1.0-alpha.64',
                        '0.1.0-rc.0', '0.01.0', '0.1.0-alpha.06', '0.1.0-preview.1',
                        '0.1.0+local', '0.1.0.6'):
            with self.subTest(version=version), self.assertRaises(ValueError):
                product_version(version)

    def test_scope_upgrade_and_path(self):
        root = ET.parse(ROOT / 'Metadesk.wxs')
        package = root.find('w:Package', N)
        self.assertEqual(package.get('Scope'), 'perUser')
        self.assertEqual(package.get('UpgradeCode'), '0D682EE1-44D8-49AA-865E-EB91C50890FB')
        upgrade = package.find('w:MajorUpgrade', N)
        self.assertEqual(upgrade.get('AllowSameVersionUpgrades'), 'no')
        self.assertNotEqual(upgrade.get('AllowDowngrades'), 'yes')
        self.assertEqual(upgrade.get('DowngradeErrorMessage'),
                         'A newer version of Metadesk is already installed.')
        equal = package.find('w:Upgrade/w:UpgradeVersion', N)
        for key, value in dict(Minimum='$(var.Version)', Maximum='$(var.Version)',
                               IncludeMinimum='yes', IncludeMaximum='yes', OnlyDetect='yes',
                               Property='METADESK_EQUAL_VERSION').items():
            self.assertEqual(equal.get(key), value)
        self.assertEqual(package.find('w:Launch', N).get('Condition'),
                         'Installed OR NOT METADESK_EQUAL_VERSION')
        search = package.find("w:Property[@Id='INSTALLDIR']/w:RegistrySearch", N)
        self.assertEqual(search.get('Name'), 'InstallDir')
        saved = package.find(".//w:RegistryValue[@Name='InstallDir']", N)
        self.assertEqual(saved.get('Value'), '[INSTALLDIR]')
        path = package.find('.//w:Environment', N)
        self.assertEqual(path.get('System'), 'no')
        self.assertEqual(path.get('Permanent'), 'no')
        self.assertEqual(len(package.findall('.//w:Shortcut', N)), 3)
        feature = package.find("w:Feature[@Id='HostLogon']", N)
        self.assertEqual(feature.get('Level'), '2')
        remove = package.find("w:CustomAction[@Id='RemoveHostTask']", N)
        self.assertIsNotNone(remove)
        self.assertIn('-File "[INSTALLDIR]host-task.ps1"', remove.get('ExeCommand'))


class SbomTests(unittest.TestCase):
    def fixture(self, root):
        stage = root / 'stage'
        stage.mkdir()
        lock = json.loads(sbom.LOCK.read_text())
        shutil.copy2(sbom.LOCK, stage / 'source-inputs.json')
        files = {}
        for name, extra in (('metadesk-host.exe', {}),
                            ('libfoo-1.dll', {'package': 'mingw-w64-clang-aarch64-foo 1.2-1', 'license': 'Zlib'})):
            (stage / name).write_bytes(name.encode())
            files[name] = {'sha256': hashlib.sha256(name.encode()).hexdigest(), 'imports': [], **extra}
        manifest = {
            'files': files, 'ffmpeg_source_sha256': 'f' * 64,
            'ca_bundle': {'version': '2026-12-03', 'source': 'https://curl.se/ca/cacert-2026-12-03.pem',
                          'sha256': 'c' * 64, 'license': 'MPL-2.0'},
            'embedded_fips_node': {'linkage': 'static', 'library': 'libmetadesk-0.dll', 'source': lock['nostrc'],
                                   'source_patch': {'path': 'sources/nostrc/p.patch', 'sha256': 'b' * 64}},
            'static_libraries': {'libvterm': {
                'linkage': 'static', 'license': 'MIT', 'license_path': 'licenses/libvterm-LICENSE',
                'source': {'url': lock['libvterm']['url'], 'sha256': lock['libvterm']['sha256']}}}}
        (stage / 'runtime-manifest.json').write_text(json.dumps(manifest))
        msi = root / 'metadesk-0.1.0-alpha.7-arm64.msi'
        msi.write_bytes(b'msi fixture')
        return stage, msi

    def test_msi_sbom_lists_payload_packages_and_static_inputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage, msi = self.fixture(Path(tmp))
            bom = sbom.build(stage, msi, 'a' * 40, 'unsigned')
            self.assertEqual((bom['bomFormat'], bom['specVersion']), ('CycloneDX', '1.6'))
            self.assertEqual(bom['metadata']['component']['version'], '0.1.0-alpha.7')
            self.assertIn({'name': 'org.metadesk:git-revision', 'value': 'a' * 40},
                          bom['metadata']['component']['properties'])
            [package] = bom['components']
            self.assertEqual(package['hashes'][0]['content'], hashlib.sha256(b'msi fixture').hexdigest())
            self.assertIn({'name': 'org.metadesk:signing', 'value': 'unsigned'}, package['properties'])
            parts = {c['name']: c for c in package['components']}
            foo = parts['libfoo-1.dll']
            self.assertEqual((foo['type'], foo['version'], foo['licenses']),
                             ('library', '1.2-1', [{'license': {'name': 'Zlib'}}]))
            self.assertIn({'name': 'org.metadesk:msys2-package', 'value': 'mingw-w64-clang-aarch64-foo'},
                          foo['properties'])
            self.assertEqual(parts['metadesk-host.exe']['type'], 'application')
            vterm = parts['libvterm']
            self.assertEqual((vterm['version'], vterm['licenses']), ('0.3.3', [{'license': {'id': 'MIT'}}]))
            self.assertIn({'name': 'org.metadesk:linkage', 'value': 'static'}, vterm['properties'])
            lock = json.loads(sbom.LOCK.read_text())
            self.assertEqual(parts['nostrc']['version'], lock['nostrc']['commit'])
            self.assertEqual(parts['FFmpeg']['version'], lock['ffmpeg']['commit'])
            self.assertEqual(parts['secp256k1']['version'], lock['secp256k1']['commit'])
            self.assertEqual(parts['cacert.pem']['hashes'][0]['content'], 'c' * 64)

    def test_msi_sbom_reads_the_signed_path_manifest_with_bom(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage, msi = self.fixture(Path(tmp))
            manifest = stage / 'runtime-manifest.json'
            manifest.write_bytes(b'\xef\xbb\xbf' + manifest.read_bytes())
            bom = sbom.build(stage, msi, 'a' * 40, 'authenticode')
            self.assertIn({'name': 'org.metadesk:signing', 'value': 'authenticode'},
                          bom['components'][0]['properties'])

    def test_msi_sbom_refuses_modified_stage_lock_and_names(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage, msi = self.fixture(Path(tmp))
            (stage / 'libfoo-1.dll').write_bytes(b'modified')
            with self.assertRaisesRegex(ValueError, 'libfoo-1.dll does not match'):
                sbom.build(stage, msi, 'a' * 40, 'unsigned')
        with tempfile.TemporaryDirectory() as tmp:
            stage, msi = self.fixture(Path(tmp))
            (stage / 'source-inputs.json').write_text('{}')
            with self.assertRaisesRegex(ValueError, 'source inputs'):
                sbom.build(stage, msi, 'a' * 40, 'unsigned')
            with self.assertRaisesRegex(ValueError, 'full git commit'):
                sbom.build(stage, msi, 'HEAD', 'unsigned')
            renamed = msi.with_name('metadesk-0.1.0-x64.msi')
            msi.rename(renamed)
            with self.assertRaisesRegex(ValueError, 'ARM64 MSI name'):
                sbom.build(stage, renamed, 'a' * 40, 'unsigned')


if __name__ == '__main__':
    unittest.main()
