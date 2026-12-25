#!/usr/bin/env python3
import importlib.util
from pathlib import Path
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('smoke_audio', Path(__file__).with_name('smoke-audio.py'))
smoke = importlib.util.module_from_spec(spec)
spec.loader.exec_module(smoke)


class DependencyTest(unittest.TestCase):
    def test_elf(self):
        lines = [f'lib{lib}.so.1 => /usr/lib/lib{lib}.so.1 (0x123)' for lib in smoke.LIBRARIES]
        smoke.check_dependencies('\n'.join(lines), 'linux', Path('/usr/bin/metadesk-host'))
        with self.assertRaisesRegex(ValueError, 'speexdsp'):
            smoke.check_dependencies('\n'.join(lines[:-1]), 'linux', Path('/usr/bin/metadesk-host'))
        with self.assertRaisesRegex(ValueError, 'unresolved'):
            smoke.check_dependencies('\n'.join(lines + ['libfoo.so => not found']), 'linux', Path('/usr/bin/metadesk-host'))

    def test_macho_requires_private_install_name_and_file(self):
        host = Path('/app/Contents/MacOS/metadesk-host')
        output = '\n'.join(f'\t@rpath/lib{lib}.1.dylib (compatibility version 1.0.0)'
                           for lib in smoke.LIBRARIES)
        with patch.object(Path, 'is_file', return_value=True):
            smoke.check_dependencies(output, 'darwin', host)
            with self.assertRaisesRegex(ValueError, 'opus'):
                smoke.check_dependencies(output.replace('@rpath/', '/opt/homebrew/lib/'), 'darwin', host)
        with patch.object(Path, 'is_file', return_value=False):
            with self.assertRaisesRegex(ValueError, 'opus'):
                smoke.check_dependencies(output, 'darwin', host)

    def test_pe_requires_app_local_dlls(self):
        output = '\n'.join(f'  Name: lib{lib}-1.dll' for lib in smoke.LIBRARIES)
        with patch.object(Path, 'is_file', return_value=True):
            smoke.check_dependencies(output, 'win32', Path('app/metadesk-host.exe'))
        with patch.object(Path, 'is_file', return_value=False):
            with self.assertRaisesRegex(ValueError, 'opus'):
                smoke.check_dependencies(output, 'win32', Path('app/metadesk-host.exe'))


if __name__ == '__main__':
    unittest.main()
