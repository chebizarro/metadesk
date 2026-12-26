"""Disk images without deprecated hdiutil verbs (md-hpbe, md-acmd).

macOS 27 deprecates the hdiutil verbs the release scripts used: create and
convert (`diskutil image create from`), attach (`diskutil image attach`) and
detach (`diskutil eject`). packaging/release/macos-image.sh routes each verb
and install.sh carries a POSIX copy of attach and eject, since it runs as
`curl | sh`. hdiutil remains only as the fallback for systems without
`diskutil image` (before macOS 26), where it is not deprecated.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
HELPER = HERE / 'macos-image.sh'
INSTALL = ROOT / 'install.sh'

# The only hdiutil calls allowed in packaging/ and install.sh: the fallbacks
# taken when `diskutil image` is missing (the Routing tests prove that).
FALLBACKS = {
    'packaging/release/macos-image.sh': {
        'hdiutil create -volname "$2" -srcfolder "$1" -fs APFS -format UDZO "$3"',
        'hdiutil attach -readonly -nobrowse -mountpoint "$2" "$1"',
    },
    'install.sh': {
        'hdiutil attach -readonly -nobrowse -mountpoint "$2" "$1" > /dev/null',
    },
}
# Verbs macOS 27 still runs without a deprecation warning. Check a verb
# there before adding it.
NOT_DEPRECATED = {'verify'}


def install_functions():
    """install.sh's attach_image and detach_image, as sh source."""
    text = INSTALL.read_text()
    return '\n'.join(re.search(rf'^{name}\(\) {{\n.*?^}}\n', text, re.M | re.S).group(0)
                     for name in ('attach_image', 'detach_image'))


def run_helper(script, path, cwd):
    return subprocess.run(['bash', '-c', f'set -euo pipefail; source "$1"; {script}', 'bash', str(HELPER)],
                          env=dict(os.environ, PATH=path), cwd=cwd, capture_output=True, text=True)


def run_install(script, path, cwd):
    return subprocess.run(['sh', '-c', f'set -eu; {install_functions()}\n{script}'],
                          env=dict(os.environ, PATH=path), cwd=cwd, capture_output=True, text=True)


class Routing(unittest.TestCase):
    """Which tool each verb uses, with diskutil and hdiutil stubbed."""

    def calls(self, run, script, image_help, busy=False):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            log = tmp / 'calls'
            (tmp / 'hdiutil').write_text(f'#!/bin/sh\necho "hdiutil $*" >> "{log}"\n')
            # diskutil image VERB --help prints a long help page (which a
            # pipe into grep -q could cut short) or, before macOS 26,
            # rejects the verb. A busy volume makes a plain eject fail.
            supported = 'yes "  --mountPoint --volumeName" | head -n 20000; exit 0'
            missing = 'echo "diskutil: did not recognize verb \\"image\\"" >&2; exit 1'
            (tmp / 'diskutil').write_text(f'''#!/bin/sh
case "$*" in
    "image attach --help"|"image create from --help") {supported if image_help else missing} ;;
esac
echo "diskutil $*" >> "{log}"
{'[ "$1 $2" != "eject /work/mounted" ] || exit 1' if busy else ''}
''')
            for stub in ('hdiutil', 'diskutil'):
                (tmp / stub).chmod(0o755)
            result = run(script, f'{tmp}{os.pathsep}{os.environ["PATH"]}', tmp)
            self.assertEqual(result.returncode, 0, result.stderr)
            return log.read_text().splitlines()

    MOUNT = 'attach_image "a b.dmg" /work/mounted; detach_image /work/mounted'

    def test_diskutil_image_replaces_hdiutil_where_available(self):
        for run in (run_helper, run_install):
            with self.subTest(run.__name__):
                self.assertEqual(self.calls(run, self.MOUNT, True), [
                    'diskutil image attach --readOnly --nobrowse --mountPoint /work/mounted a b.dmg',
                    'diskutil eject /work/mounted'])

    def test_older_macos_attaches_with_hdiutil_and_ejects_with_diskutil(self):
        for run in (run_helper, run_install):
            with self.subTest(run.__name__):
                self.assertEqual(self.calls(run, self.MOUNT, False), [
                    'hdiutil attach -readonly -nobrowse -mountpoint /work/mounted a b.dmg',
                    'diskutil eject /work/mounted'])

    def test_installer_forces_a_busy_image_off_with_diskutil(self):
        self.assertEqual(self.calls(run_install, 'detach_image /work/mounted', True, busy=True), [
            'diskutil eject /work/mounted', 'diskutil eject force /work/mounted'])

    def test_diskutil_image_create_replaces_hdiutil_where_available(self):
        self.assertEqual(self.calls(run_helper, 'create_image "my root" Metadesk out.dmg', True), [
            'diskutil image create from --format UDZO --volumeName Metadesk my root out.dmg'])

    def test_older_macos_creates_with_hdiutil(self):
        self.assertEqual(self.calls(run_helper, 'create_image "my root" Metadesk out.dmg', False), [
            'hdiutil create -volname Metadesk -srcfolder my root -fs APFS -format UDZO out.dmg'])

    def test_scripts_use_the_helper(self):
        release = (HERE / 'macos.sh').read_text()
        self.assertIn('source "$(dirname "$0")/macos-image.sh"', release)
        self.assertIn('attach_image "$upload/$name" "$mountpoint"', release)
        self.assertIn('detach_image "$mountpoint"', release)
        dmg = (ROOT / 'packaging/macos/make-dmg.sh').read_text()
        self.assertIn('source "$(dirname "$0")/../release/macos-image.sh"', dmg)
        self.assertIn('create_image "$root" Metadesk "$2"', dmg)
        installer = INSTALL.read_text()
        self.assertIn('attach_image "$tmp/$dmg" "$tmp/image" || die', installer)
        self.assertIn('[ -z "$mounted" ] || detach_image "$mounted"', installer)


class NoDeprecatedHdiutil(unittest.TestCase):
    """No script in packaging/ (or install.sh) calls a deprecated hdiutil verb
    directly, and none hides hdiutil's warnings with -quiet."""

    SHELL_CALL = re.compile(r'\bhdiutil\s+(?:-\S+\s+)*([a-z]\w*)')
    # An argv list: subprocess.run(['hdiutil', 'create', ...]).
    PYTHON_CALL = re.compile(r'''\[\s*['"]hdiutil['"]\s*,\s*['"]([a-z]\w*)['"]''')

    @staticmethod
    def scripts():
        yield INSTALL
        for path in sorted((ROOT / 'packaging').rglob('*')):
            if not path.is_file() or path.is_symlink():
                continue
            if path.suffix in ('.sh', '.py'):
                yield path
            elif not path.suffix:
                with path.open('rb') as f:
                    first = f.readline()
                if first.startswith(b'#!') and (b'sh' in first or b'python' in first):
                    yield path

    def offences(self, root=ROOT):
        found = []
        for path in self.scripts():
            name = path.relative_to(root).as_posix()
            python = path.suffix == '.py' or b'python' in path.read_bytes()[:80]
            for number, line in enumerate(path.read_text(errors='replace').splitlines(), 1):
                code = line.strip()
                if code.startswith('#'):
                    continue
                verbs = (self.PYTHON_CALL if python else self.SHELL_CALL).findall(code)
                if verbs and re.search(r'''(^|[\s'"])-quiet([\s'"]|$)''', code):
                    found.append(f'{name}:{number}: hdiutil -quiet hides warnings: {code}')
                found += [f'{name}:{number}: deprecated hdiutil {verb}: {code}' for verb in verbs
                          if verb not in NOT_DEPRECATED and code not in FALLBACKS.get(name, ())]
        return found

    def test_no_direct_deprecated_hdiutil_calls(self):
        self.assertEqual(self.offences(), [],
                         'use packaging/release/macos-image.sh (create_image, attach_image, detach_image)')

    def test_scan_sees_the_fallbacks(self):
        # The fallbacks are still there, word for word: a renamed fallback
        # would otherwise leave a stale allowance behind.
        for name, lines in FALLBACKS.items():
            text = [line.strip() for line in (ROOT / name).read_text().splitlines()]
            for line in lines:
                self.assertIn(line, text, name)


def mounted(mountpoint):
    return f' on {mountpoint} (' in subprocess.check_output(['mount'], text=True)


@unittest.skipUnless(sys.platform == 'darwin' and shutil.which('diskutil'), 'needs macOS disk images')
class RealImage(unittest.TestCase):
    def test_read_only_mount_without_deprecation_warnings(self):
        with tempfile.TemporaryDirectory(prefix='md-hpbe-') as tmp:
            tmp = Path(tmp).resolve()
            (tmp / 'payload').mkdir()
            (tmp / 'payload/marker.txt').write_text('mounted\n')
            image, mountpoint = tmp / 'fixture.dmg', tmp / 'mounted'
            created = run_helper(f'create_image "{tmp / "payload"}" md-hpbe "{image}"', os.environ['PATH'], tmp)
            self.assertEqual(created.returncode, 0, created.stderr)
            attached = run_helper(f'attach_image "{image}" "{mountpoint}"', os.environ['PATH'], tmp)
            try:
                self.assertEqual(attached.returncode, 0, attached.stderr)
                self.assertEqual((mountpoint / 'marker.txt').read_text(), 'mounted\n')
                line, = (line for line in subprocess.check_output(['mount'], text=True).splitlines()
                         if f' on {mountpoint} (' in line)
                self.assertIn('read-only', line)
                self.assertIn('nobrowse', line)
            finally:
                detached = run_helper(f'detach_image "{mountpoint}"', os.environ['PATH'], tmp)
            self.assertEqual(detached.returncode, 0, detached.stderr)
            self.assertFalse(mounted(mountpoint))
            for result in (created, attached, detached):
                self.assertNotIn('deprecated', result.stdout + result.stderr)

    def test_make_dmg_then_installer_mount_without_deprecation_warnings(self):
        with tempfile.TemporaryDirectory(prefix='md-acmd-') as tmp:
            tmp = Path(tmp).resolve()
            app = tmp / 'Metadesk.app/Contents'
            app.mkdir(parents=True)
            (app / 'Info.plist').write_text('<plist/>\n')
            image, mountpoint = tmp / 'Metadesk.dmg', tmp / 'image'
            made = subprocess.run([str(ROOT / 'packaging/macos/make-dmg.sh'), str(tmp / 'Metadesk.app'), str(image)],
                                  env=dict(os.environ, MD_CODESIGN_IDENTITY='-'), capture_output=True, text=True)
            self.assertEqual(made.returncode, 0, made.stderr)
            self.assertEqual(made.stdout, f'Created {image}\n')
            info = subprocess.run(['diskutil', 'image', 'info', str(image)], capture_output=True, text=True)
            if info.returncode == 0:  # macOS 26 and later
                self.assertIn('Image Format: UDZO', info.stdout)
            mountpoint.mkdir()
            attached = run_install(f'attach_image "{image}" "{mountpoint}"', os.environ['PATH'], tmp)
            try:
                self.assertEqual(attached.returncode, 0, attached.stderr)
                self.assertEqual((mountpoint / 'Metadesk.app/Contents/Info.plist').read_text(), '<plist/>\n')
                self.assertEqual(os.readlink(mountpoint / 'Applications'), '/Applications')
            finally:
                detached = run_install(f'detach_image "{mountpoint}"', os.environ['PATH'], tmp)
            self.assertEqual(detached.returncode, 0, detached.stderr)
            self.assertFalse(mounted(mountpoint))
            for result in (made, attached, detached):
                self.assertNotIn('deprecated', result.stdout + result.stderr)
            # Quiet: the device listings are dropped, nothing else is printed.
            self.assertEqual(attached.stdout + detached.stdout, '')


if __name__ == '__main__':
    unittest.main()
