"""The release adapter mounts the DMG without deprecated hdiutil verbs (md-hpbe)."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
HELPER = HERE / 'macos-image.sh'


def run_helper(script, path, cwd):
    return subprocess.run(['bash', '-c', f'set -euo pipefail; source "$1"; {script}', 'bash', str(HELPER)],
                          env=dict(os.environ, PATH=path), cwd=cwd, capture_output=True, text=True)


class Routing(unittest.TestCase):
    """Which tool each verb uses, with diskutil and hdiutil stubbed."""

    def calls(self, image_help):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            log = tmp / 'calls'
            (tmp / 'hdiutil').write_text(f'#!/bin/sh\necho "hdiutil $*" >> "{log}"\n')
            # diskutil image attach --help prints a long help page (which a
            # pipe into grep -q could cut short) or, before macOS 26,
            # rejects the verb.
            (tmp / 'diskutil').write_text(f'''#!/bin/sh
if [ "$1 $2 $3" = "image attach --help" ]; then
    {'yes "  --mountPoint <mountPoint>" | head -n 20000' if image_help else 'echo "diskutil: did not recognize verb \\"image\\"" >&2; exit 1'}
    exit 0
fi
echo "diskutil $*" >> "{log}"
''')
            for stub in ('hdiutil', 'diskutil'):
                (tmp / stub).chmod(0o755)
            result = run_helper('attach_image "a b.dmg" /work/mounted; detach_image /work/mounted',
                                f'{tmp}{os.pathsep}{os.environ["PATH"]}', tmp)
            self.assertEqual(result.returncode, 0, result.stderr)
            return log.read_text().splitlines()

    def test_diskutil_image_replaces_hdiutil_where_available(self):
        self.assertEqual(self.calls(True), [
            'diskutil image attach --readOnly --nobrowse --mountPoint /work/mounted a b.dmg',
            'diskutil eject /work/mounted'])

    def test_older_macos_attaches_with_hdiutil_and_ejects_with_diskutil(self):
        self.assertEqual(self.calls(False), [
            'hdiutil attach -readonly -nobrowse -mountpoint /work/mounted a b.dmg',
            'diskutil eject /work/mounted'])

    def test_release_adapter_uses_only_the_helper(self):
        script = (HERE / 'macos.sh').read_text()
        self.assertIn('source "$(dirname "$0")/macos-image.sh"', script)
        self.assertIn('attach_image "$upload/$name" "$mountpoint"', script)
        self.assertIn('detach_image "$mountpoint"', script)
        self.assertNotIn('hdiutil attach', script)
        self.assertNotIn('hdiutil detach', script)


@unittest.skipUnless(sys.platform == 'darwin' and shutil.which('diskutil'), 'needs macOS disk images')
class RealImage(unittest.TestCase):
    def test_read_only_mount_without_deprecation_warnings(self):
        with tempfile.TemporaryDirectory(prefix='md-hpbe-') as tmp:
            tmp = Path(tmp).resolve()
            (tmp / 'payload').mkdir()
            (tmp / 'payload/marker.txt').write_text('mounted\n')
            image, mountpoint = tmp / 'fixture.dmg', tmp / 'mounted'
            subprocess.run(['hdiutil', 'create', '-quiet', '-volname', 'md-hpbe', '-srcfolder', str(tmp / 'payload'),
                            '-format', 'UDZO', str(image)], check=True)
            attached = run_helper(f'attach_image "{image}" "{mountpoint}"', os.environ['PATH'], tmp)
            try:
                self.assertEqual(attached.returncode, 0, attached.stderr)
                self.assertEqual((mountpoint / 'marker.txt').read_text(), 'mounted\n')
                mounted = subprocess.check_output(['mount'], text=True)
                line, = (line for line in mounted.splitlines() if f' on {mountpoint} (' in line)
                self.assertIn('read-only', line)
                self.assertIn('nobrowse', line)
            finally:
                detached = run_helper(f'detach_image "{mountpoint}"', os.environ['PATH'], tmp)
            self.assertEqual(detached.returncode, 0, detached.stderr)
            self.assertNotIn(f' on {mountpoint} (', subprocess.check_output(['mount'], text=True))
            for output in (attached.stdout, attached.stderr, detached.stdout, detached.stderr):
                self.assertNotIn('deprecated', output)


if __name__ == '__main__':
    unittest.main()
