#!/usr/bin/env python3
"""Small policy/wiring guards; real ELF/container evidence is in VALIDATION.md."""
import importlib.util
import json
from pathlib import Path
import re
import shlex
import subprocess
import unittest
ROOT = Path(__file__).resolve().parents[3]
spec = importlib.util.spec_from_file_location('assemble', ROOT / 'packaging/appimage/assemble.py')
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
spec = importlib.util.spec_from_file_location('source_offers', ROOT / 'packaging/release/source_offers.py')
offers = importlib.util.module_from_spec(spec)
spec.loader.exec_module(offers)
class Packaging(unittest.TestCase):
    def test_glibc_is_not_bundled(self):
        for name in ('libc.so.6','libm.so.6','libpthread.so.0','ld-linux-aarch64.so.1','libresolv.so.2'):
            self.assertIsNotNone(mod.BASE.fullmatch(name))
        for name in ('libmetadesk.so.0','libcjson.so.1','libSDL2-2.0.so.0','libavcodec.so.62'):
            self.assertIsNone(mod.BASE.fullmatch(name))
    def test_forbidden_codecs(self):
        for name in ('libopenh264.so.8','libx264.so.164','libx265.so.209'):
            self.assertIsNotNone(mod.FORBIDDEN.search(name))
    def test_missing_closure_is_fatal(self):
        from unittest.mock import patch
        result = subprocess.CompletedProcess([],0,'libmissing.so => not found','')
        with patch.object(subprocess,'run',return_value=result):
            with self.assertRaises(ValueError): list(mod.dependencies(Path('/trusted/test'),{}))
    def test_no_host_or_broad_permissions(self):
        for product in ('Client','Manager'):
            manifest = json.loads((ROOT/f'packaging/flatpak/org.metadesk.{product}.json').read_text())
            self.assertEqual(manifest['app-id'],f'org.metadesk.{product}')
            self.assertEqual(manifest['runtime'],'org.gnome.Platform')
            self.assertIn('sh packaging/flatpak/wrap-runtime.sh '+product.lower(), manifest['modules'][-1]['build-commands'])
            self.assertEqual(set(manifest['finish-args']),{'--share=network','--socket=wayland','--socket=pulseaudio','--socket=fallback-x11','--share=ipc','--device=dri','--talk-name=org.freedesktop.secrets'})
    def test_intel_only_vpl(self):
        mods = json.loads((ROOT/'packaging/flatpak/modules.json').read_text())['modules']
        vpl = next(m for m in mods if m['name']=='onevpl')
        self.assertEqual(vpl['only-arches'],['x86_64'])
        for module in mods:
            for source in module['sources']:
                if source['type']=='archive':
                    self.assertNotRegex(source['url'], r'codeload\.github\.com|/\+archive/|/archive/')
                    self.assertRegex(source['sha256'],r'^[0-9a-f]{64}$')
                    self.assertIn(source['archive-type'], ('tar-gzip','tar-bzip2','tar-xz'))
                if source['type']=='git': self.assertRegex(source['commit'],r'^[0-9a-f]{40}$')
    def test_cmake_modules_install_on_the_loader_path(self):
        # md-72z1.37: GNUInstallDirs picks /app/lib64, which the Flatpak loader
        # never searches, so the runtime's library silently replaced the pin.
        mods = json.loads((ROOT/'packaging/flatpak/modules.json').read_text())['modules']
        cmake = [m for m in mods if m.get('buildsystem','').startswith('cmake')]
        self.assertIn('opus',[m['name'] for m in cmake])
        for module in cmake:
            with self.subTest(module=module['name']):
                self.assertIn('-DCMAKE_INSTALL_LIBDIR=lib',module['config-opts'])
    def test_frontend_staging(self):
        script = (ROOT/'packaging/flatpak/build-product.sh').read_text()
        self.assertNotIn('meson install', '\n'.join(line for line in script.splitlines() if not line.startswith('#')))
        self.assertNotIn('metadesk-host',script)
        self.assertIn('-j2',script)
    def test_embedded_node_is_required_and_pinned(self):
        script = (ROOT/'packaging/flatpak/build-product.sh').read_text()
        self.assertIn('${MD_FIPSNODE_PREFIX:?',script)
        for option in ('-Dfips_embedded=enabled','-Dfips_embedded_link=static','-Dstorage_profile=portable'):
            self.assertIn(option,script)
        mods = {m['name']: m for m in json.loads((ROOT/'packaging/flatpak/modules.json').read_text())['modules']}
        pin = mods['nostrc-fips']['sources'][0]['commit']
        # One node revision everywhere; linux.sh checks it again in a release.
        for path in ('.github/workflows/release.yml','packaging/linux/rpm/metadesk.spec','THIRD_PARTY_NOTICES.md'):
            self.assertIn(pin,(ROOT/path).read_text(),path)
        for product in ('Client','Manager'):
            manifest = json.loads((ROOT/f'packaging/flatpak/org.metadesk.{product}.json').read_text())
            prefix = manifest['modules'][-1]['build-options']['env']['MD_FIPSNODE_PREFIX']
            self.assertIn(prefix,mods['nostrc-fips']['build-commands'][-1])
            self.assertIn(prefix.removeprefix('/app'),manifest['cleanup'])
    def test_viewer_terminal_is_bundled(self):
        # md-72z1.31: both Flatpak clients and the AppImage carry libvterm, so
        # the viewer terminal pane is built rather than silently omitted.
        script = (ROOT/'packaging/flatpak/build-product.sh').read_text().replace('\\\n',' ')
        setup, = re.findall(r'^meson setup (.+)$', script, re.M)
        options = dict(a.removeprefix('-D').split('=',1) for a in shlex.split(setup) if a.startswith('-D'))
        self.assertEqual(options['shell'],'enabled')
        mods = json.loads((ROOT/'packaging/flatpak/modules.json').read_text())['modules']
        names = [m['name'] for m in mods]
        vterm = mods[names.index('libvterm')]
        source, = vterm['sources']
        lock, = (p for p in json.loads((ROOT/'packaging/macos/deps.lock.json').read_text()) if p['name']=='libvterm')
        pins = json.loads((ROOT/'packaging/release/reviewed-source-pins.json').read_text())
        # One reviewed libvterm source everywhere it is built from source.
        self.assertEqual((source['url'],source['sha256']),(lock['url'],lock['sha256']))
        self.assertEqual(pins['flatpak']['libvterm'],lock['sha256'])
        self.assertIn('/app/share/licenses/libvterm/LICENSE',' '.join(vterm['post-install']))
        self.assertTrue(any('install-lib' in c for c in vterm['build-commands']))
        self.assertNotIn('install-bin',' '.join(vterm['build-commands']))
        self.assertEqual(offers.FLATPAK['libvterm'],('libvterm','MIT'))
        # The release gate accepts the measured libvterm DSO only through the reviewed module.
        inventory = {'libraries': {'libavcodec.so.62':{}, 'libavutil.so.60':{}, 'libvterm.so.0':{}},
                     'modules': [vterm]}
        result = offers.verify_libraries({'platform':'flatpak-client'}, inventory, None, 'ffmpeg-source.tar.xz')
        self.assertEqual(result['libvterm.so.0']['license'],'MIT')
        drifted = dict(vterm, sources=[dict(source, sha256='0'*64)])
        with self.assertRaises(ValueError):
            offers.verify_libraries({'platform':'flatpak-client'}, dict(inventory, modules=[drifted]), None, 'ffmpeg-source.tar.xz')
        # The AppImage refuses a closure without the pane's runtime.
        mod.require_viewer_runtimes({'libopus.so.0':{}, 'libvterm.so.0':{}})
        for records in ({'libopus.so.0':{}}, {'libvterm.so.0':{}}, {'libopus.so.0':{}, 'libvterm-extra.so.0':{}}):
            with self.assertRaises(ValueError): mod.require_viewer_runtimes(records)
if __name__ == '__main__': unittest.main()
