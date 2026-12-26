"""The Flatpak gate checks what the sandbox loads, not only what it ships (md-50ig)."""
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'packaging/flatpak/check-loaded-libraries.py'
spec = importlib.util.spec_from_file_location('check_loaded_libraries', SCRIPT)
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)

ELF = b'\x7fELF fixture'
SONAMES = {'libopus.so.0.11.1': 'libopus.so.0', 'libvterm.so.0.0.3': 'libvterm.so.0',
           'libmetadesk.so.0.1.0': 'libmetadesk.so.0', 'libyuv.so.1.2': 'libyuv.so.1'}
TRIPLET = '/usr/lib/aarch64-linux-gnu'


def ldd(sections):
    """Sandbox output: a header per file, then ldd's own lines."""
    lines = []
    for elf, resolved in sections.items():
        lines.append(f'{elf}:')
        lines.append('\tlinux-vdso.so.1 (0x0000ffff8c5f0000)')
        for name, path in resolved.items():
            lines.append(f'\t{name} => {path or "not found"}' + (' (0x0000ffff8c000000)' if path else ''))
        lines.append('\t/lib/ld-linux-aarch64.so.1 (0x0000ffff8c5b0000)')
    return '\n'.join(lines) + '\n'


class Deployed:
    """A deployed files/ tree like the Client's, optionally with Opus in lib64."""

    def __init__(self, root, opus_dir='lib'):
        self.root = root
        for directory in ('bin', 'lib', opus_dir):
            (root / directory).mkdir(exist_ok=True)
        (root / 'bin/metadesk-client').write_text('#!/bin/sh\nexec /app/bin/metadesk-client.bin "$@"\n')
        (root / 'bin/metadesk-client.bin').write_bytes(ELF)
        for directory, real, links in (('lib', 'libmetadesk.so.0.1.0', ('libmetadesk.so.0',)),
                                       ('lib', 'libvterm.so.0.0.3', ('libvterm.so.0', 'libvterm.so')),
                                       (opus_dir, 'libopus.so.0.11.1', ('libopus.so.0', 'libopus.so'))):
            (root / directory / real).write_bytes(ELF)
            for link in links:
                (root / directory / link).symlink_to(real)
        (root / 'share/metadesk').mkdir(parents=True)
        (root / 'share/metadesk/frame.h264').write_bytes(b'\0\0\0\1')

    def shipped(self):
        return gate.shipped_libraries(self.root, soname=lambda path: SONAMES.get(path.name))

    def elfs(self):
        return [f'/app/{relative}' for relative in gate.elf_files(self.root)]


def loaded(opus='/app/lib/libopus.so.0'):
    client = {'libmetadesk.so.0': '/app/lib/libmetadesk.so.0', 'libopus.so.0': opus,
              'libvterm.so.0': '/app/lib/libvterm.so.0', 'libc.so.6': f'{TRIPLET}/libc.so.6'}
    return {'/app/bin/metadesk-client.bin': client,
            '/app/lib/libmetadesk.so.0.1.0': {'libopus.so.0': opus, 'libc.so.6': f'{TRIPLET}/libc.so.6'},
            '/app/lib/libvterm.so.0.0.3': {'libc.so.6': f'{TRIPLET}/libc.so.6'},
            '/app/lib/libopus.so.0.11.1': {'libc.so.6': f'{TRIPLET}/libc.so.6'}}


class Gate(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)

    def deployed(self, opus_dir='lib'):
        root = self.tmp / opus_dir / 'files'
        root.mkdir(parents=True)
        return Deployed(root, opus_dir)

    def test_elf_files_are_the_shipped_binaries_and_libraries(self):
        deployed = self.deployed()
        self.assertEqual(deployed.elfs(), ['/app/bin/metadesk-client.bin', '/app/lib/libmetadesk.so.0.1.0',
                                           '/app/lib/libopus.so.0.11.1', '/app/lib/libvterm.so.0.0.3'])

    def test_parse_ldd_keeps_resolutions_per_file(self):
        sections = gate.parse_ldd(ldd({'/app/bin/x': {'libopus.so.0': '/app/lib/libopus.so.0', 'libgone.so.1': None}}))
        self.assertEqual(sections, {'/app/bin/x': {'libopus.so.0': '/app/lib/libopus.so.0', 'libgone.so.1': None}})

    def test_pinned_libraries_loading_from_app_lib_pass(self):
        deployed = self.deployed()
        errors, resolved = gate.check(deployed.shipped(), gate.parse_ldd(ldd(loaded())), deployed.elfs())
        self.assertEqual(errors, [])
        self.assertEqual(resolved['libopus.so.0'], '/app/lib/libopus.so.0')
        self.assertEqual(resolved['libc.so.6'], f'{TRIPLET}/libc.so.6')

    def test_lib64_opus_shadowed_by_the_runtime_fails(self):
        # The md-72z1.37 L9 regression: Opus shipped in /app/lib64, the
        # runtime's Opus loaded instead.
        deployed = self.deployed('lib64')
        errors, _ = gate.check(deployed.shipped(), gate.parse_ldd(ldd(loaded(f'{TRIPLET}/libopus.so.0'))),
                               deployed.elfs())
        self.assertIn('/app/lib64/libopus.so.0.11.1: shipped outside /app/lib, which is the only app library '
                      'directory the Flatpak loader searches', errors)
        self.assertIn(f'/app/bin/metadesk-client.bin: libopus.so.0 loads from {TRIPLET}/libopus.so.0, not the '
                      '/app/lib64/libopus.so.0 we ship (runtime-resolved duplicate)', errors)
        self.assertFalse(any('libvterm' in error or 'libc.so' in error for error in errors), errors)

    def test_runtime_duplicate_fails_even_when_shipped_in_app_lib(self):
        deployed = self.deployed()
        errors, _ = gate.check(deployed.shipped(), gate.parse_ldd(ldd(loaded(f'{TRIPLET}/libopus.so.0'))),
                               deployed.elfs())
        self.assertEqual(len(errors), 2, errors)
        self.assertTrue(all('runtime-resolved duplicate' in error for error in errors), errors)

    def test_soname_without_a_symlink_still_counts_as_shipped(self):
        deployed = self.deployed()
        (deployed.root / 'lib/libyuv.so.1.2').write_bytes(ELF)
        sections = loaded()
        sections['/app/lib/libyuv.so.1.2'] = {}
        sections['/app/bin/metadesk-client.bin']['libyuv.so.1'] = f'{TRIPLET}/libyuv.so.1'
        errors, _ = gate.check(deployed.shipped(), gate.parse_ldd(ldd(sections)), deployed.elfs())
        self.assertEqual(errors, [f'/app/bin/metadesk-client.bin: libyuv.so.1 loads from {TRIPLET}/libyuv.so.1, '
                                  'not the /app/lib/libyuv.so.1.2 we ship (runtime-resolved duplicate)'])

    def test_unresolved_other_app_directory_and_missing_section_fail(self):
        deployed = self.deployed()
        sections = loaded()
        sections['/app/bin/metadesk-client.bin']['libextra.so.2'] = '/app/lib/extra/libextra.so.2'
        sections['/app/lib/libvterm.so.0.0.3']['libgone.so.1'] = None
        del sections['/app/lib/libopus.so.0.11.1']
        errors, _ = gate.check(deployed.shipped(), gate.parse_ldd(ldd(sections)), deployed.elfs())
        self.assertEqual(sorted(errors), [
            '/app/bin/metadesk-client.bin: libextra.so.2 loads from /app/lib/extra/libextra.so.2, outside /app/lib',
            '/app/lib/libopus.so.0.11.1: no ldd result from the sandbox',
            '/app/lib/libvterm.so.0.0.3: libgone.so.1 not found in the sandbox'])

    def run_cli(self, deployed, sections):
        """The CLI against stub flatpak and readelf: argument wiring and exit status."""
        stubs = self.tmp / 'stubs'
        stubs.mkdir(exist_ok=True)
        (self.tmp / 'ldd.txt').write_text(ldd(sections))
        (self.tmp / 'sonames.json').write_text(json.dumps(SONAMES))
        (stubs / 'flatpak').write_text(f'''#!/bin/sh
[ "$1 $2 $3 $4 $5" = "run --user --command=sh org.metadesk.Client -c" ] || exit 9
printf '%s\\n' "$6" > "{self.tmp}/script.txt"
shift 7
printf '%s\\n' "$@" > "{self.tmp}/asked.txt"
cat "{self.tmp}/ldd.txt"
''')
        (stubs / 'readelf').write_text(f'''#!/bin/sh
exec "{sys.executable}" -c 'import json, os, sys
name = json.load(open(sys.argv[1])).get(os.path.basename(sys.argv[2]))
print(f" 0x000000000000000e (SONAME)             Library soname: [{{name}}]" if name else "")' "{self.tmp}/sonames.json" "$3"
''')
        for stub in stubs.iterdir():
            stub.chmod(0o755)
        env = dict(os.environ, PATH=f'{stubs}{os.pathsep}{os.environ["PATH"]}')
        return subprocess.run([sys.executable, '-B', str(SCRIPT), str(deployed.root), 'org.metadesk.Client'],
                              env=env, capture_output=True, text=True)

    def test_cli_passes_and_prints_what_loads(self):
        deployed = self.deployed()
        result = self.run_cli(deployed, loaded())
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)['libopus.so.0'], '/app/lib/libopus.so.0')
        self.assertEqual((self.tmp / 'asked.txt').read_text().split(), deployed.elfs())
        # ldd sees the search path the shipped launchers give the binaries.
        self.assertTrue((self.tmp / 'script.txt').read_text().startswith(gate.LAUNCHER_PATH + ';'))
        wrapper = (ROOT / 'packaging/flatpak/wrap-runtime.sh').read_text().replace('\\$', '$')
        self.assertIn(gate.LAUNCHER_PATH, wrapper)

    def test_cli_fails_on_the_lib64_regression(self):
        deployed = self.deployed('lib64')
        result = self.run_cli(deployed, loaded(f'{TRIPLET}/libopus.so.0'))
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, '')
        self.assertIn('runtime-resolved duplicate', result.stderr)
        self.assertIn('/app/lib64/libopus.so.0.11.1: shipped outside /app/lib', result.stderr)

    def test_release_adapter_runs_the_gate_on_each_deployed_app(self):
        script = (ROOT / 'packaging/release/linux.sh').read_text()
        body = script[script.index('build_flatpak() {'):]
        self.assertIn('packaging/flatpak/check-loaded-libraries.py "$deployed" "$id"', body)
        self.assertIn('loaded_libraries:$loaded[0]', body)


if __name__ == '__main__':
    unittest.main()
