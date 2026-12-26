#!/usr/bin/env python3
"""Offline safety tests: dry-run purity, destination guards and source manifests."""
import os
import importlib.util
from pathlib import Path
import subprocess
import shutil
import sys
import tempfile
import unittest

LINUX = Path(__file__).resolve().parents[1]


class Safety(unittest.TestCase):
    def test_publish_is_inert_without_execute(self):
        with tempfile.TemporaryDirectory(prefix='md-w9-test-') as directory:
            # PATH contains nothing: accidentally executing podman/cosign fails.
            result = subprocess.run(['/usr/bin/python3', str(LINUX / 'publish.py'),
                                     'localhost/md-w9-test:local', 'ghcr.io/owner/metadesk:test'],
                                    cwd=directory, env={'PATH': directory}, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('DRY RUN', result.stdout)
            self.assertNotIn('--allow-insecure', result.stdout)
            self.assertNotIn('--insecure-ignore', result.stdout)
            self.assertIn('@sha256:RESOLVED_AFTER_PUSH', result.stdout)
            self.assertEqual(list(Path(directory).iterdir()), [])

    def test_unqualified_registry_is_rejected(self):
        result = subprocess.run(['/usr/bin/python3', str(LINUX / 'publish.py'), 'image', 'metadesk:release'], capture_output=True)
        self.assertEqual(result.returncode, 2)

    def test_demo_rejects_remote_registry(self):
        result = subprocess.run(['/usr/bin/python3', str(LINUX / 'publish.py'), 'image',
                                 'ghcr.io/owner/metadesk:test', '--local-demo'], capture_output=True)
        self.assertEqual(result.returncode, 2)

    def test_execute_requires_explicit_keys(self):
        result = subprocess.run(['/usr/bin/python3', str(LINUX / 'publish.py'), 'image',
                                 'ghcr.io/owner/metadesk:test', '--execute'], capture_output=True)
        self.assertEqual(result.returncode, 2)

    def test_static_overlay_refuses_existing_output(self):
        with tempfile.TemporaryDirectory(prefix='md-w9-test-') as d:
            result = subprocess.run(['/usr/bin/python3', str(LINUX / 'static-json.py'), d, d], capture_output=True)
            self.assertEqual(result.returncode, 2)

    def test_static_overlay_drops_stale_archive_members(self):
        with tempfile.TemporaryDirectory(prefix='md-w9-test-') as d:
            root = Path(d)
            source = root / 'build'
            lib = source / 'libjson'
            lib.mkdir(parents=True)
            manifest = lib / 'CMakeFiles/nostr_json.dir/link.txt'
            manifest.parent.mkdir(parents=True)
            for name in ('current', 'stale'):
                c = root / (name + '.c')
                c.write_text('int ' + name + '(void) { return 0; }')
                subprocess.run(['cc', '-c', str(c), '-o', str(lib / (name + '.o'))], check=True)
            subprocess.run(['ar', 'crs', str(lib / 'libnostr-json.a'), str(lib / 'stale.o')], check=True)
            manifest.write_text('cc -shared -o libnostr-json.so current.o')
            subprocess.run(['/usr/bin/python3', str(LINUX / 'static-json.py'), str(source), str(root / 'overlay')], check=True, capture_output=True)
            contents = subprocess.check_output(['ar', 't', str(root / 'overlay/libjson/libnostr-json.a')], text=True)
            self.assertEqual([name for name in contents.splitlines() if name.endswith('.o')], ['current.o'])

    @unittest.skipUnless(sys.platform.startswith('linux') and shutil.which('readelf'), 'ELF consumer fixture requires Linux readelf')
    def test_consumer_rejects_producer_rpath(self):
        dockerfile = (LINUX.parents[1] / 'deploy/containers/Dockerfile.agent').read_text()
        line = next(line.strip() for line in dockerfile.splitlines() if line.strip().startswith('&& find bin lib '))
        guard = line.removeprefix('&& ').removesuffix('\\').strip()
        with tempfile.TemporaryDirectory(prefix='md-w9-test-') as d:
            root = Path(d)
            (root / 'bin').mkdir()
            (root / 'lib').mkdir()
            source = root / 'fixture.c'
            source.write_text('int fixture(void) { return 0; }')
            library = root / 'lib/fixture.so'
            subprocess.run(['cc', '-shared', str(source), '-Wl,-rpath,/private/producer', '-o', str(library)], check=True)
            self.assertNotEqual(subprocess.run(['sh', '-c', guard], cwd=root, capture_output=True).returncode, 0)
            library.unlink()
            subprocess.run(['cc', '-shared', str(source), '-o', str(library)], check=True)
            self.assertEqual(subprocess.run(['sh', '-c', guard], cwd=root, capture_output=True).returncode, 0)

    def test_no_desktop_gate_requires_application_diagnostic(self):
        with tempfile.TemporaryDirectory(prefix='md-w9-test-') as d:
            root = Path(d)
            podman = root / 'podman'
            podman.write_text("""#!/bin/sh
if [ "$1" = rm ]; then
    [ "$#" -eq 3 ] || exit 1
    printf '%s\\n' "$3" >> "$MD_FAKE_REMOVALS"
    exit 0
fi
if [ "$1" = run ]; then
    case " $* " in
        *" md-w9-fixture-direct "*)
            printf '%s\\n' "$MD_FAKE_DIRECT_DIAGNOSTIC" >&2
            exit "$MD_FAKE_DIRECT_STATUS" ;;
    esac
fi
exit 0
""")
            podman.chmod(0o755)
            cases = [(127, 'missing timeout'), (126, 'permission denied'),
                     (134, 'aborted'), (1, 'unrelated error'),
                     (1, 'host[mcp]: accessibility backend unavailable')]
            for status, diagnostic in cases:
                with self.subTest(status=status, diagnostic=diagnostic):
                    removals = root / 'removals'
                    removals.unlink(missing_ok=True)
                    env = dict(os.environ, MD_FAKE_REMOVALS=str(removals), PATH=str(root) + ':' + os.environ['PATH'],
                               MD_RECEIPT_DIR=str(root / 'receipts'), MD_FAKE_DIRECT_STATUS=str(status),
                               MD_FAKE_DIRECT_DIAGNOSTIC=diagnostic)
                    result = subprocess.run(['sh', str(LINUX / 'verify-image.sh'), 'image', 'md-w9-fixture'],
                                            env=env, capture_output=True)
                    expected = status == 1 and diagnostic.startswith('host[mcp]: accessibility backend unavailable')
                    self.assertEqual(result.returncode == 0, expected)
                    self.assertEqual(removals.read_text().splitlines(), ['md-w9-fixture', 'md-w9-fixture-hash', 'md-w9-fixture-direct'])

    def test_staged_ffmpeg_preserves_verified_origin(self):
        spec = importlib.util.spec_from_file_location('linux_produce', LINUX / 'produce.py')
        producer = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(producer)
        with tempfile.TemporaryDirectory(prefix='md-w9-test-') as d:
            root = Path(d)
            prefix, staged, system = root / 'verified', root / 'staged', root / 'system'
            for directory in (prefix / 'lib', staged, system):
                directory.mkdir(parents=True)
            reference = prefix / 'lib/libavcodec.so.62'
            reference.write_bytes(b'verified-minimal-codec')
            producer.require_minimal_ffmpeg_origin(reference, staged, prefix)
            copied = staged / reference.name
            shutil.copy2(reference, copied)
            producer.require_minimal_ffmpeg_origin(copied, staged, prefix)
            copied.write_bytes(b'unverified-codec')
            with self.assertRaises(ValueError):
                producer.require_minimal_ffmpeg_origin(copied, staged, prefix)
            outside = system / reference.name
            shutil.copy2(reference, outside)
            with self.assertRaises(ValueError):
                producer.require_minimal_ffmpeg_origin(outside, staged, prefix)
            with self.assertRaises(ValueError):
                producer.require_minimal_ffmpeg_origin(prefix / 'lib/libavformat.so.62', staged, prefix)

    def producer(self):
        spec = importlib.util.spec_from_file_location('linux_produce', LINUX / 'produce.py')
        producer = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(producer)
        return producer

    def test_full_relro_needs_relro_segment_and_bind_now(self):
        # md-njz4: namcap reported host, client and libmetadesk without full RELRO.
        relro = '  GNU_RELRO      0x00fc40 0x000000000010fc40 0x000000000010fc40 0x0003c0 0x0003c0 R   0x1\n'
        load = '  LOAD           0x000000 0x0000000000000000 0x0000000000000000 0x00f9e8 0x00f9e8 R E 0x10000\n'
        flags = ' 0x000000000000001e (FLAGS)              BIND_NOW\n'
        flags_1 = ' 0x000000006ffffffb (FLAGS_1)            Flags: NOW PIE\n'
        pie_only = ' 0x000000006ffffffb (FLAGS_1)            Flags: PIE\n'
        producer = self.producer()
        self.assertTrue(producer.full_relro(load + relro, flags))
        self.assertTrue(producer.full_relro(load + relro, flags_1))
        self.assertFalse(producer.full_relro(load + relro, pie_only))  # partial RELRO
        self.assertFalse(producer.full_relro(load, flags + flags_1))

    @unittest.skipUnless(sys.platform.startswith('linux') and shutil.which('readelf'), 'needs Linux readelf')
    def test_full_relro_on_real_links(self):
        producer = self.producer()
        with tempfile.TemporaryDirectory(prefix='md-njz4-') as d:
            source = Path(d) / 'fixture.c'
            source.write_text('extern int puts(const char *); int fixture(void) { return puts("x"); }')
            for flags, expected in (('-Wl,-z,relro,-z,lazy', False), ('-Wl,-z,relro,-z,now', True)):
                library = Path(d) / 'libfixture.so'
                subprocess.run(['cc', '-shared', '-fPIC', str(source), flags, '-o', str(library)], check=True)
                headers = subprocess.check_output(['readelf', '-lW', str(library)], text=True)
                dynamic = subprocess.check_output(['readelf', '-dW', str(library)], text=True)
                self.assertEqual(producer.full_relro(headers, dynamic), expected, flags)

    def test_native_builds_link_with_full_relro(self):
        script = (LINUX / 'build.sh').read_text()
        native = script[script.index('  native)'):script.index('  oci)')]
        self.assertIn('export LDFLAGS="${LDFLAGS:+$LDFLAGS }-Wl,-z,relro,-z,now"', native)

    def test_aur_recipe_names_no_host_type(self):
        # namcap 3.6's carch rule, verbatim: an architecture literal outside
        # arch= without $CARCH is "specific-host-type-used".
        import re
        archmatch = re.compile(r'\b(arm|i586|i686|ppc|x86_64)\b')
        found = [line for line in (LINUX / 'aur/PKGBUILD').read_text().splitlines()
                 if archmatch.search(line.split('#')[0]) and not re.match(r'\w*arch=', line)
                 and '$CARCH' not in line and '${CARCH}' not in line]
        self.assertEqual(found, [])

    def test_aur_sources_are_the_release_archives(self):
        # The adapter fills in pkgver and _tag; the recipe then downloads
        # exactly the asset linux.sh attaches to that release.
        rendered = subprocess.check_output(['sed', '-e', 's/^pkgver=.*/pkgver=0.1.0alpha.6/',
                                            '-e', 's/^_tag=.*/_tag=v0.1.0-alpha.6/', str(LINUX / 'aur/PKGBUILD')])
        script = 'source /dev/stdin; printf "%s\\n" "${source_x86_64[@]}" "${source_aarch64[@]}"'
        urls = subprocess.check_output(['bash', '-c', script], input=rendered, text=False).decode().split()
        base = 'https://github.com/chebizarro/metadesk/releases/download/v0.1.0-alpha.6/'
        self.assertEqual(urls, [base + f'metadesk-v0.1.0-alpha.6-archlinux-{arch}.tar.gz' for arch in ('x86_64', 'aarch64')])
        adapter = (LINUX.parents[0] / 'release/linux.sh').read_text()
        self.assertIn('name=metadesk-$TAG-archlinux-$arch.tar.gz', adapter)
        producer = (LINUX / 'aur/build-in-container.sh').read_text()
        self.assertIn('archive=metadesk-$tag-archlinux-$arch.tar.gz', producer)
        self.assertIn('-e "s/^pkgver=.*/pkgver=$pkgver/" -e "s/^_tag=.*/_tag=$tag/"', producer)

    def render_aur(self, tag, pkgver, arch, template=None):
        """The producer's own PKGBUILD rendering and checks, on a copy of the recipe."""
        producer = (LINUX / 'aur/build-in-container.sh').read_text().splitlines()
        first = next(i for i, line in enumerate(producer) if line.startswith('sed -e "s/^pkgver='))
        last = next(i for i, line in enumerate(producer) if line.startswith('grep -qx "sha256sums_'))
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / 'aur').mkdir()
            (tmp / 'pkg').mkdir()
            (tmp / 'aur/PKGBUILD').write_text(template or (LINUX / 'aur/PKGBUILD').read_text())
            script = '\n'.join(['set -eu', *producer[first:last + 1]])
            env = dict(os.environ, aur=str(tmp / 'aur'), pkg=str(tmp / 'pkg'), work=str(tmp), tag=tag,
                       pkgver=pkgver, arch=arch, upper=arch.upper(), sum='d' * 64)
            result = subprocess.run(['sh', '-c', script], env=env, capture_output=True, text=True)
            rendered = (tmp / 'pkg/PKGBUILD').read_text() if (tmp / 'pkg/PKGBUILD').exists() else ''
            return result.returncode, rendered

    def test_aur_rendering_accepts_final_and_pre_releases(self):
        for tag, pkgver in (('v0.1.0', '0.1.0'), ('v0.1.0-alpha.6', '0.1.0alpha.6')):
            for arch in ('x86_64', 'aarch64'):
                with self.subTest(tag=tag, arch=arch):
                    status, rendered = self.render_aur(tag, pkgver, arch)
                    self.assertEqual(status, 0)
                    self.assertIn(f"sha256sums_{arch}=('{'d' * 64}')\n", rendered)
                    self.assertIn(f'_tag={tag}\n', rendered)
        # Anything else that differs from the template is refused.
        template = (LINUX / 'aur/PKGBUILD').read_text().replace("pkgrel=1\n", "pkgrel=1\n#OWNER_SHA256_X86_64 extra\n")
        self.assertNotEqual(self.render_aur('v0.1.0', '0.1.0', 'x86_64', template)[0], 0)

    def test_namcap_library_cache_includes_aarch64(self):
        # namcap 3.6 files non-x86-64 ldconfig entries under i686 and looks
        # 64-bit NEEDED libraries up under x86-64 only (md-njz4).
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            rules = tmp / 'Namcap/rules'
            rules.mkdir(parents=True)
            (tmp / 'Namcap/__init__.py').write_text('')
            (rules / '__init__.py').write_text('')
            (rules / 'sodepends.py').write_text('''import re, subprocess
libcache = {"i686": {}, "x86-64": {}}
def filllibcache():
    out = subprocess.run("ldconfig -p", shell=True, capture_output=True, text=True).stdout
    for j in out.splitlines():
        g = re.match(r"\\s*(.*) \\((.*)\\) => (.*)", j)
        if g is not None:
            if g.group(2).startswith("libc6,x86-64"):
                libcache["x86-64"][g.group(1)] = g.group(3)
            else:
                libcache["i686"][g.group(1)] = g.group(3)
''')
            (tmp / 'ldconfig').write_text("#!/bin/sh\ncat <<'EOF'\n" '2 libs found in cache `/etc/ld.so.cache\'\n'
                                          '\tlibnsync.so.1 (libc6,AArch64) => /usr/lib/libnsync.so.1\n'
                                          '\tlibc.so.6 (libc6,AArch64, OS ABI: Linux 3.7.0) => /usr/lib/libc.so.6\n'
                                          '\tlibold.so.1 (libc6) => /usr/lib32/libold.so.1\nEOF\n')
            (tmp / 'ldconfig').chmod(0o755)
            probe = ('import Namcap.rules.sodepends as s, json; s.filllibcache(); '
                     'print(json.dumps(s.libcache, sort_keys=True))')
            def cache(site):
                path = os.pathsep.join(filter(None, (site, str(tmp))))
                env = dict(os.environ, PYTHONPATH=path, PATH=f'{tmp}{os.pathsep}{os.environ["PATH"]}')
                return json.loads(subprocess.check_output([sys.executable, '-c', probe], env=env, text=True))
            import json
            self.assertEqual(cache(None)['x86-64'], {})
            filled = cache(str(LINUX / 'aur/namcap'))
            self.assertEqual(filled['x86-64'], {'libnsync.so.1': '/usr/lib/libnsync.so.1', 'libc.so.6': '/usr/lib/libc.so.6'})
            self.assertEqual(filled['i686']['libold.so.1'], '/usr/lib32/libold.so.1')
        producer = (LINUX / 'aur/build-in-container.sh').read_text()
        self.assertIn('PYTHONPATH=$aur/namcap namcap -i', producer)
        self.assertIn('uninstalled dependency', producer)

    def test_release_checksums_are_not_skipped(self):
        text = (LINUX / 'aur/PKGBUILD').read_text()
        self.assertNotIn("=('SKIP')", text)
        self.assertIn('OWNER_SHA256_AARCH64', text)

    def aur_needed(self, prologue):
        """Run the PKGBUILD's depends gate over a two-file tree with stub tools."""
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            root, stubs, db = tmp / 'tree', tmp / 'bin', tmp / 'db/local'
            (root / 'usr/bin').mkdir(parents=True)
            (root / 'usr/lib/metadesk').mkdir(parents=True)
            (root / 'usr/bin/metadesk-host').write_bytes(b'ELF')
            (root / 'usr/lib/metadesk/libmetadesk.so.0').write_bytes(b'ELF')
            (tmp / 'needed').mkdir()
            line = ' 0x0000000000000001 (NEEDED)             Shared library: [{}]\n'
            (tmp / 'needed/metadesk-host').write_text(''.join(line.format(name) for name in (
                'libmetadesk.so.0', 'libnsync.so.1', 'libSDL2-2.0.so.0', 'libc.so.6')))
            (tmp / 'needed/libmetadesk.so.0').write_text(line.format('libc.so.6'))
            owners = {'libnsync.so.1': 'nsync 1.29.2-1', 'libSDL2-2.0.so.0': 'sdl2-compat 2.32.58-1',
                      'libc.so.6': 'glibc 2.42-1'}
            (tmp / 'ldconfig.txt').write_text(''.join(
                f'\t{name} (libc6,AArch64) => /usr/lib/{name}\n' for name in owners))
            (tmp / 'owners.txt').write_text(''.join(
                f'/usr/lib/{name} is owned by {owner}\n' for name, owner in owners.items()))
            for owner in owners.values():
                (db / owner.replace(' ', '-')).mkdir(parents=True)
            (db / 'sdl2-compat-2.32.58-1/desc').write_text(
                '%NAME%\nsdl2-compat\n\n%PROVIDES%\nsdl2=2.32.58\nlibSDL2-2.0.so=0-64\n\n')
            (db / 'nsync-1.29.2-1/desc').write_text('%NAME%\nnsync\n\n')
            (db / 'glibc-2.42-1/desc').write_text('%NAME%\nglibc\n\n')
            stubs.mkdir()
            for name, body in {
                'readelf': f'[ "$1" = -d ] && cat "{tmp}/needed/$(basename "$2")" 2>/dev/null; exit 0',
                'ldconfig': f'[ "$1" = -p ] && cat "{tmp}/ldconfig.txt"',
                'pacman-conf': f'[ "$1" = DBPath ] && echo "{tmp}/db/"',
                'pacman': f'[ "$1" = -Qo ] && grep -F "$2 is owned by" "{tmp}/owners.txt"',
            }.items():
                (stubs / name).write_text('#!/bin/sh\n' + body + '\n')
                (stubs / name).chmod(0o755)
            env = dict(os.environ, PATH=f'{stubs}:{os.environ["PATH"]}')
            script = f'source "$1"; {prologue}; _needed_from_depends "$2"'
            return subprocess.run(['bash', '-c', script, 'bash', str(LINUX / 'aur/PKGBUILD'), str(root)],
                                  env=env, capture_output=True, text=True)

    def test_aur_depends_cover_needed_sonames(self):
        ok = self.aur_needed(':')
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertEqual(ok.stderr, '')

    def test_aur_depends_gate_names_missing_package(self):
        missing = self.aur_needed('depends=("${depends[@]/#nsync/}")')
        self.assertEqual(missing.returncode, 1)
        self.assertIn('libnsync.so.1 comes from nsync, which depends does not name', missing.stderr)
        self.assertNotIn('libSDL2', missing.stderr)

    def test_aur_depends_gate_rejects_unresolved_soname(self):
        unresolved = self.aur_needed('ldconfig() { command ldconfig "$@" | grep -v libnsync; }')
        self.assertEqual(unresolved.returncode, 1)
        self.assertIn('usr/bin/metadesk-host needs libnsync.so.1, which no installed package supplies',
                      unresolved.stderr)
        self.assertNotIn('libmetadesk.so.0', unresolved.stderr)


if __name__ == '__main__':
    unittest.main()
