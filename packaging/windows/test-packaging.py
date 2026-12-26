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

    # lld's -Map output (archive members by bare name) and llvm-readobj
    # --sections for the same image and for the libvterm archive.
    LINK_MAP = '\n'.join([
        'Address  Size     Align Out     In      Symbol',
        '00001000 00002000  4096 .text',
        '00001000 00000800    16         C:/b/metadesk-host.exe.p/src_host_host_pty.c.obj:(.text)',
        '00001000 00000000     0                 host_pty_open',
        '00001800 00000a40     4         vterm.o:(.text)',
        '00001800 00000000     0                 vterm_new',
        '00001800 00000000     0                 vterm_new',
        '00002240 00000400     4         screen.o:(.text)',
        '00002240 00000000     0                 vterm_obtain_screen',
        '00003000 00000100  4096 .rdata',
        '00003000 00000100     8         encoding.o:(.rdata)',
        '00004000 00000000  4096 .bss',
        '00005000 00000300  4096 .debug_info',
        ''])

    @staticmethod
    def readobj(files):
        """llvm-readobj --sections text: {file: [(name, rva, virtual size, raw size)]}."""
        out = []
        for source, sections in files.items():
            out.append(f'\nFile: {source}\nFormat: COFF-ARM64\nArch: aarch64\nSections [')
            for i, (name, rva, size, raw) in enumerate(sections, 1):
                out.append(f'  Section {{\n    Number: {i}\n    Name: {name} (2E 74 65 78 74 00 00 00)\n'
                           f'    VirtualSize: 0x{size:X}\n    VirtualAddress: 0x{rva:X}\n'
                           f'    RawDataSize: {raw}\n    Characteristics [ (0x60000020)\n'
                           f'      IMAGE_SCN_CNT_CODE (0x20)\n    ]\n  }}')
            out.append(']')
        return '\n'.join(out) + '\n'

    def image(self, *sections):
        return self.readobj({'x.exe': [(name, rva, size, 512) for name, rva, size in sections]})

    def archive(self, vterm_text=0xa40):
        lib = 'C:/b/vterm-install/lib/libvterm.a'
        return self.readobj({f'{lib}(encoding.o)': [('.text', 0, 0, 940), ('.rdata', 0, 0, 0x100)],
                             f'{lib}(screen.o)': [('.text', 0, 0, 0x400)],
                             f'{lib}(vterm.o)': [('.text', 0, 0, vterm_text), ('.data', 0, 0, 32)]})

    def test_static_libvterm_link_map_proof_survives_strip(self):
        # Stripped: the symbol table and .debug_info are gone; loaded sections stay.
        stripped = self.image(('.text', 0x1000, 0x2000), ('.rdata', 0x3000, 0x100))
        proof = stage_module.require_static_vterm(
            'metadesk-host.exe', ['KERNEL32.dll', 'libmetadesk-0.dll'], self.LINK_MAP, stripped, self.archive())
        self.assertEqual(proof['libvterm_objects'], ['encoding.o', 'screen.o', 'vterm.o'])
        self.assertEqual(proof['link_map_sha256'], hashlib.sha256(self.LINK_MAP.encode()).hexdigest())
        unstripped = self.image(('.text', 0x1000, 0x2000), ('.rdata', 0x3000, 0x100), ('.debug_info', 0x5000, 0x300))
        self.assertEqual(stage_module.require_static_vterm(
            'metadesk-host.exe', [], self.LINK_MAP, unstripped, self.archive()), proof)

    def test_static_libvterm_link_map_proof_refusals(self):
        sections = self.image(('.text', 0x1000, 0x2000), ('.rdata', 0x3000, 0x100))
        cases = {
            'imports a libvterm DLL': (['libvterm-0.dll'], self.LINK_MAP, sections, self.archive()),
            'does not match its linker map': ([], self.LINK_MAP, self.image(
                ('.text', 0x1000, 0x2010), ('.rdata', 0x3010, 0x100)), self.archive()),
            'does not match its linker map ': ([], '', sections, self.archive()),
            # vterm_new from a same-named member of some other archive build.
            'statically link libvterm': ([], self.LINK_MAP, sections, self.archive(vterm_text=0xa44)),
            'statically link libvterm ': ([], self.LINK_MAP.replace(' vterm_new', ' vterm_new_x'),
                                          sections, self.archive()),
            # vterm_new defined by the host's own object, not the archive.
            'statically link libvterm  ': ([], self.LINK_MAP.replace('vterm.o:(.text)', 'C:/b/x.c.obj:(.text)'),
                                           sections, self.archive()),
            # Shell disabled: no libvterm member at all.
            'statically link libvterm   ': ([], self.LINK_MAP, sections, ''),
        }
        for message, (imports, link_map, image, archive) in cases.items():
            with self.subTest(message=message), self.assertRaisesRegex(ValueError, message.strip()):
                stage_module.require_static_vterm('metadesk-client.exe', imports, link_map, image, archive)

    # libmetadesk-0.dll's map: the node and its private runtime come from
    # libfipsnode-static members; metadesk's own objects carry full paths.
    NODE_MAP = '\n'.join([
        'Address  Size     Align Out     In      Symbol',
        '00001000 00004000  4096 .text',
        '00001000 00001000    16         C:/b/libmetadesk-0.dll.p/src_core_fips_embed.c.obj:(.text)',
        '00001000 00000000     0                 md_fips_embed_start',
        '00002000 00002000     4         node.c.obj:(.text)',
        '00002000 00000000     0                 fips_node_create',
        '00004000 00001000     4         json.c.obj:(.text)',
        '00004000 00000000     0                 nostr_json_parse',
        '00005000 00000200  4096 .rdata',
        '00005000 00000200     8         node.c.obj:(.rdata)',
        ''])

    def node_archive(self, node_text=0x2000):
        lib = 'C:/b/fipsnode/lib/fipsnode-static/libfipsnode.a'
        return self.readobj({f'{lib}(node.c.obj)': [('.text', 0, 0, node_text), ('.rdata', 0, 0, 0x200)],
                             f'{lib}(json.c.obj)': [('.text', 0, 0, 0x1000)]})

    def test_static_node_link_map_proof_survives_strip(self):
        stripped = self.image(('.text', 0x1000, 0x4000), ('.rdata', 0x5000, 0x200))
        imports = ['KERNEL32.dll', 'libnostr-json.dll', 'avcodec-63.dll']
        proof = stage_module.require_static_node(imports, self.NODE_MAP, stripped, self.node_archive())
        self.assertEqual(proof, {'link_map_sha256': hashlib.sha256(self.NODE_MAP.encode()).hexdigest(),
                                 'objects': ['json.c.obj', 'node.c.obj'], 'defining_object': 'node.c.obj'})
        unstripped = self.image(('.text', 0x1000, 0x4000), ('.rdata', 0x5000, 0x200), ('.debug_info', 0x6000, 0x80))
        self.assertEqual(stage_module.require_static_node(imports, self.NODE_MAP, unstripped, self.node_archive()),
                         proof)

    def test_static_node_link_map_proof_refusals(self):
        sections = self.image(('.text', 0x1000, 0x4000), ('.rdata', 0x5000, 0x200))
        cases = {
            'imports a FIPS node DLL': (['libfipsnode.dll'], self.NODE_MAP, sections, self.node_archive()),
            'does not match its linker map': ([], self.NODE_MAP, self.image(
                ('.text', 0x1000, 0x4010), ('.rdata', 0x5010, 0x200)), self.node_archive()),
            'does not match its linker map ': ([], '', sections, self.node_archive()),
            # A same-named member of a different node build.
            'embedded FIPS node': ([], self.NODE_MAP, sections, self.node_archive(node_text=0x2004)),
            # fips_embed.c stubs (no node): the symbol is absent.
            'embedded FIPS node ': ([], self.NODE_MAP.replace(' fips_node_create', ' fips_node_stub'),
                                    sections, self.node_archive()),
            # Defined by metadesk's own object rather than the archive.
            'embedded FIPS node  ': ([], self.NODE_MAP.replace('node.c.obj:(.text)', 'C:/b/x.c.obj:(.text)'),
                                     sections, self.node_archive()),
            'embedded FIPS node   ': ([], self.NODE_MAP, sections, ''),
        }
        for message, (imports, link_map, image, archive) in cases.items():
            with self.subTest(message=message), self.assertRaisesRegex(ValueError, message.strip()):
                stage_module.require_static_node(imports, link_map, image, archive)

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
