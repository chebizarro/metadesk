#!/usr/bin/env python3
"""install.sh against fixture release files: choice of package, checks, replacement."""
import hashlib
import os
from pathlib import Path
import platform
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[2] / 'install.sh'
MACHINE = {'arm64': 'aarch64'}.get(platform.machine(), platform.machine())
IMAGE = f'Metadesk-v9.9.9-{MACHINE}.AppImage'
NAMES = [f'Metadesk-v9.9.9-{arch}.AppImage{suffix}' for arch in ('aarch64', 'x86_64')
         for suffix in ('.closure-source.tar', '.ffmpeg-source.tar.gz', '')] + [
    'Metadesk-v9.9.9-macos-arm64-adhoc.dmg', 'Metadesk-v9.9.9-macos-arm64-adhoc.dmg.ffmpeg-source.tar.gz',
    'metadesk-9.9.9-source.tar.gz', 'install.sh']
# Behaves like an AppImage as far as the installer is concerned.
FAKE = '''#!/bin/sh
[ "$1" = --appimage-extract ] || exit 9
mkdir squashfs-root
printf '#!/bin/sh\\necho client VERSION "$@"\\nexit STATUS\\n' > squashfs-root/AppRun
chmod 755 squashfs-root/AppRun
'''


class InstallTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.files = self.root / 'release files'
        self.files.mkdir()
        self.home = self.root / "some user's home"
        self.home.mkdir()
        (self.root / 'tmp').mkdir()
        self.write(FAKE.replace('VERSION', 'one').replace('STATUS', '0'))

    def write(self, image):
        (self.files / IMAGE).write_text(image)
        sums = {name: hashlib.sha256(name.encode()).hexdigest() for name in NAMES}
        sums[IMAGE] = hashlib.sha256(image.encode()).hexdigest()
        (self.files / 'SHA256SUMS').write_text(''.join(f'{sha}  {name}\n' for name, sha in sorted(sums.items())))

    def install(self, *args):
        env = {'PATH': os.environ['PATH'], 'HOME': str(self.home), 'TMPDIR': str(self.root / 'tmp'), 'LC_ALL': 'C'}
        result = subprocess.run(['sh', SCRIPT, '--from', self.files, *args], env=env, capture_output=True,
                                text=True, stdin=subprocess.DEVNULL, timeout=60)
        self.assertEqual(list((self.root / 'tmp').iterdir()), [], 'temporary files left behind')
        return result

    def client(self):
        return subprocess.run([self.home / '.local/bin/metadesk-client', 'a b'], capture_output=True, text=True).stdout

    def test_dry_run_names_the_package_not_its_source(self):
        result = self.install('--dry-run')
        wanted = 'Metadesk-v9.9.9-macos-arm64-adhoc.dmg' if platform.system() == 'Darwin' else IMAGE
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f': {wanted} from files in', result.stdout)
        self.assertEqual(list(self.home.iterdir()), [])

    def test_refuses_bad_arguments(self):
        for args in (['--sideways'], ['--version'], ['--app-dir', '']):
            self.assertEqual(self.install(*args).returncode, 1, args)

    def test_release_name_is_checked_before_use(self):
        env = dict(os.environ, HOME=str(self.home), TMPDIR=str(self.root / 'tmp'))
        result = subprocess.run(['sh', SCRIPT, '--version', 'v1.0/../../x', '--dry-run'], env=env,
                                capture_output=True, text=True)
        self.assertIn('not a release name', result.stderr)

    @unittest.skipUnless(platform.system() == 'Linux', 'the AppImage client is for Linux')
    def test_portable_install_update_and_refusals(self):
        self.assertEqual(self.install('--portable').returncode, 0)
        self.assertEqual(self.client(), 'client one a b\n')
        self.write(FAKE.replace('VERSION', 'two').replace('STATUS', '0'))
        self.assertEqual(self.install('--portable').returncode, 0)
        self.assertEqual(self.client(), 'client two a b\n')
        # A client that does not run here must not replace one that does.
        self.write(FAKE.replace('VERSION', 'three').replace('STATUS', '1'))
        self.assertIn('does not run on this system', self.install('--portable').stderr)
        # Nor may a file other than the one the release lists.
        (self.files / IMAGE).write_text(FAKE.replace('VERSION', 'four').replace('STATUS', '0'))
        self.assertIn('does not match SHA256SUMS', self.install('--portable').stderr)
        self.assertEqual(self.client(), 'client two a b\n')
        self.assertEqual([p.name for p in (self.home / '.local/share').iterdir()], ['metadesk-client'])


if __name__ == '__main__':
    unittest.main()
