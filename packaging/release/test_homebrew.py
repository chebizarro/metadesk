"""Exercise the public cask renderer CLI without Homebrew or networking."""

from pathlib import Path
import subprocess
import sys
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / 'homebrew/render.py'
VERSION = '0.1.0-alpha.6'
URL = ('https://github.com/chebizarro/metadesk/releases/download/v0.1.0-alpha.6/'
       'Metadesk-v0.1.0-alpha.6-macos-arm64-adhoc.dmg')
SHA = 'a1' * 32


class HomebrewTest(unittest.TestCase):
    def render(self, version, url, sha):
        return subprocess.run([sys.executable, str(SCRIPT), version, url, sha],
                              capture_output=True, text=True)

    def test_render_both_signing_modes(self):
        for suffix in ('-adhoc', ''):
            with self.subTest(suffix=suffix):
                url = URL.replace('-adhoc', suffix)
                result = self.render('v' + VERSION, url, SHA.upper())
                self.assertEqual(result.returncode, 0, result.stderr)
                cask = result.stdout
                self.assertIn(f'version "{VERSION}"', cask)
                self.assertIn(f'sha256 "{SHA}"', cask)
                self.assertIn(f'url "{url.replace(VERSION, "#{version}")}"', cask)
                self.assertIn(f'Metadesk-#{{tag}}-macos-arm64{suffix}.dmg', cask)
                self.assertIn('app "Metadesk Manager.app"', cask)
                for binary in ('host', 'client'):
                    self.assertIn(f'binary "#{{appdir}}/Metadesk.app/Contents/MacOS/metadesk-{binary}"', cask)
                self.assertEqual('ad-hoc signed and not notarized' in cask, bool(suffix))

    def test_reject_bad_inputs_without_output(self):
        for args in (
            ('0.1.0-preview"; raise', URL, SHA),
            ('0.1.0-alpha.5', URL, SHA),
            (VERSION, URL.replace('arm64', 'x86_64'), SHA),
            (VERSION, URL + '?query', SHA),
            (VERSION, URL.replace('github.com', 'example.com'), SHA),
            (VERSION, URL, 'z' * 64),
        ):
            with self.subTest(args=args):
                result = self.render(*args)
                self.assertEqual(result.returncode, 2)
                self.assertEqual(result.stdout, '')
