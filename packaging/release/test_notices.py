"""THIRD_PARTY_NOTICES.md covers every bundled component (md-72z1.14, md-72z1.31)."""
import json
import re
import shutil
import tempfile
import unittest
from pathlib import Path

import notices


class Notices(unittest.TestCase):
    def setUp(self):
        self.text = notices.NOTICES.read_text()

    def test_generated_inventory_is_current(self):
        self.assertEqual(notices.splice(self.text, notices.render()), self.text,
                         'run packaging/release/notices.py --write')
        self.assertEqual(notices.main(['--check']), 0)

    def test_every_pinned_component_is_listed(self):
        section = self.text.split(notices.BEGIN)[1].split(notices.END)[0]
        rows = set(re.findall(r'^\| ([^|]+?) \| ([^|]+?) \| ([^|]+?) \|$', section, re.M))
        listed = {name for name, _pin, _license in rows}
        load = lambda rel: json.loads((notices.ROOT / rel).read_text())
        expected = ({p['name'] for p in load('packaging/macos/deps.lock.json')} |
                    set(load('packaging/windows/runtime-licenses.json')) |
                    {m['name'] for m in load('packaging/flatpak/modules.json')['modules']})
        self.assertLessEqual(expected, listed)
        for artifact, name, license_id in (('dmg', 'libpng', 'libpng-2.0'), ('dmg', 'libvterm', 'MIT'),
                                           ('msi', 'libpng', 'libpng-2.0'), ('msi', 'libvterm', 'MIT'),
                                           ('flatpak', 'libvterm', 'MIT')):
            with self.subTest(artifact=artifact, name=name):
                self.assertTrue(any(n == name and l.startswith(license_id) for n, _p, l in rows))

    def test_msi_lists_its_static_libvterm(self):
        # The MSI links libvterm statically from its source lock, not MSYS2.
        windows = self.text.split('### Windows MSI')[1].split('### ')[0]
        lock = json.loads((notices.ROOT / 'packaging/windows/sources.lock.json').read_text())
        self.assertIn('libvterm-0.3.3.tar.gz', lock['libvterm']['url'])
        self.assertIn('| libvterm | 0.3.3 | MIT; static,', windows)
        policy = json.loads((notices.ROOT / 'packaging/windows/runtime-licenses.json').read_text())
        self.assertNotIn('libvterm', policy)

    def test_unreviewed_pin_fails_rendering(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for rel in ('packaging/macos/deps.lock.json', 'packaging/windows/runtime-licenses.json',
                        'packaging/windows/sources.lock.json', 'packaging/flatpak/modules.json'):
                (root / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(notices.ROOT / rel, root / rel)
            notices.render(root)
            modules = json.loads((root / 'packaging/flatpak/modules.json').read_text())
            modules['modules'].append({'name': 'libnew', 'sources': [
                {'type': 'archive', 'url': 'https://example.invalid/libnew-1.0.tar.gz', 'sha256': '0' * 64}]})
            (root / 'packaging/flatpak/modules.json').write_text(json.dumps(modules))
            with self.assertRaisesRegex(ValueError, 'libnew'):
                notices.render(root)

    def test_redistribution_matrix_lists_feature_libraries(self):
        matrix = self.text.split('| Component | DMG | MSI |')[1].split('\n\n')[0]
        rows = {line.split(' | ')[0].lstrip('| '): line.split(' | ')[1:]
                for line in matrix.splitlines() if line.startswith('| ')}
        png, = (cells for name, cells in rows.items() if name.startswith('libpng'))
        vterm, = (cells for name, cells in rows.items() if name.startswith('libvterm'))
        # DMG, MSI, native, container, Flatpak.
        self.assertEqual([c.strip(' |') for c in png], ['B (host)', 'B (host)', 'S', '—', '—'])
        self.assertEqual([c.strip(' |') for c in vterm], ['B', 'B', 'S', '—', 'B'])

    def test_matrix_covers_native_linux_link_closure(self):
        # NEEDED sonames of the deb, RPM and Arch ELF files (md-72z1.37), by matrix row.
        needed = {
            'libatspi.so.0': 'AT-SPI2', 'libavcodec': 'FFmpeg avcodec', 'libbz2.so.1.0': 'libbz2',
            'libcjson.so.1': 'cJSON', 'libcrypto': 'OpenSSL', 'libcurl.so.4': 'libcurl',
            'libdbus-1.so.3': 'D-Bus', 'libei.so.1': 'libei', 'libglib-2.0.so.0': 'GLib',
            'libjansson.so.4': 'jansson', 'libnsync.so.1': 'nsync', 'libogg.so.0': 'Ogg',
            'libopus.so.0': 'Opus', 'libpipewire-0.3.so.0': 'PipeWire', 'libpng16.so.16': 'libpng',
            'libSDL2-2.0.so.0': 'SDL2', 'libsecp256k1': 'secp256k1', 'libsecret-1.so.0': 'libsecret',
            'libsodium': 'libsodium', 'libspeexdsp.so.1': 'SpeexDSP', 'libswresample': 'libswresample',
            'libsystemd.so.0': 'systemd', 'libudev.so.1': 'udev', 'libuuid.so.1': 'uuid',
            'libvterm.so.0': 'libvterm', 'libwebsockets': 'libwebsockets', 'libXau.so.6': 'libXau',
            'libxcb-xinput.so.0': 'libxcb-xinput', 'libxkbcommon.so.0': 'libxkbcommon',
            'libyaml-0.so.2': 'libyaml', 'libyuv.so': 'libyuv',
        }
        matrix = self.text.split('| Component | DMG | MSI |')[1].split('\n\n')[0]
        rows = [line.split(' | ') for line in matrix.splitlines()[2:]]
        for soname, component in needed.items():
            with self.subTest(soname=soname):
                native = [cells[3] for cells in rows if component in cells[0]]
                self.assertTrue(native, f'no matrix row names {component}')
                self.assertTrue(all(cell[0] in 'SP' for cell in native), native)
        closure = self.text.split('### Additional closure and Linux system libraries')[1].split('\n### ')[0]
        for component in ('glibc', 'libstdc++', 'libsecret', 'libxkbcommon', 'libxcb', 'bzip2 libbz2'):
            with self.subTest(component=component):
                self.assertRegex(closure, rf'(?m)^\| [^|]*{re.escape(component)}')


if __name__ == '__main__':
    unittest.main()
