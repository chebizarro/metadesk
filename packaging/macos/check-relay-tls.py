#!/usr/bin/env python3
"""Opt-in native check of a released app's relocated WSS transport."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
from urllib.parse import urlsplit

from bundle_app import sign


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('app', type=Path)
    parser.add_argument('--scratch', type=Path, required=True,
                        help='existing directory outside the producer/build directories')
    parser.add_argument('--relay', default='wss://relay.damus.io/')
    parser.add_argument('--https-discovery', action='store_true',
                        help='also check HTTPS against a relay that serves NIP-11')
    args = parser.parse_args()
    url = urlsplit(args.relay)
    if url.scheme != 'wss' or not url.hostname or url.username is not None:
        parser.error('a public wss:// relay URL without credentials is required')

    with tempfile.TemporaryDirectory(prefix='relocated ', dir=args.scratch.resolve()) as temp:
        root = Path(temp)
        app = root / args.app.name
        shutil.copytree(args.app, app, symlinks=True)
        for path in app.rglob('*'):
            if path.is_symlink() and not path.resolve().is_relative_to(app):
                raise SystemExit(f'scratch app contains an external symlink: {path}')
        resources = app / 'Contents/Resources'
        bundle = resources / 'cacert.pem'
        manifest = json.loads((resources / 'metadesk-bundle.json').read_text())
        if hashlib.sha256(bundle.read_bytes()).hexdigest() != manifest['ca_bundle']['sha256']:
            raise SystemExit('relocated CA bundle does not match its manifest')
        frameworks = app / 'Contents/Frameworks'
        metadesk, = frameworks.glob('libmetadesk.*.dylib')
        probe = app / 'Contents/MacOS/check-relay-tls'
        subprocess.run(['/usr/bin/clang', '-Wall', '-Wextra', '-Werror',
                        str(Path(__file__).with_suffix('.c')), str(metadesk),
                        '-Wl,-rpath,@executable_path/../Frameworks', '-o', str(probe)], check=True)
        # Re-sign rewritten Mach-O files and seal the probe into the scratch
        # bundle. This is local ad-hoc signing, not the release signing step.
        sign(app, '-', hardened=False, entitlements=None)
        env = {'PATH': '/usr/bin:/bin', 'HOME': temp, 'TMPDIR': temp,
               'DYLD_PRINT_LIBRARIES': '1'}

        def check(label, expected, message, endpoint=args.relay):
            result = subprocess.run([str(probe), endpoint], env=env, cwd=root,
                                    capture_output=True, text=True, timeout=30)
            output = result.stdout + result.stderr
            loaded = [line.split('> ', 1)[1] for line in result.stderr.splitlines()
                      if line.startswith('dyld[') and '> ' in line]
            if str(metadesk) not in loaded or any(
                not path.startswith((str(app) + '/', '/usr/lib/', '/System/')) for path in loaded
            ):
                raise SystemExit(f'{label}: unexpected dyld closure (exit {result.returncode})\n{output}')
            if result.returncode != expected or (message and message not in output):
                diagnostics = '\n'.join(line for line in output.splitlines() if not line.startswith('dyld['))
                raise SystemExit(f'{label}: unexpected exit {result.returncode}\n{diagnostics}')
            print(f'{label}: exit {result.returncode}' + (f': {message}' if message else ''), flush=True)

        check('relocated bundle', 0, 'verified WSS upgrade')
        https = url._replace(scheme='https').geturl()
        if args.https_discovery:
            check('relocated HTTPS discovery', 0, 'verified HTTPS discovery response', https)
        # Point OpenSSL defaults back at the working PEM. Both negative cases
        # must still fail; neither may fall back to an environment CA override.
        original = root / 'original.pem'
        shutil.copyfile(bundle, original)
        env['SSL_CERT_FILE'] = str(original)
        subprocess.run(['/usr/bin/openssl', 'req', '-x509', '-newkey', 'rsa:2048',
                        '-nodes', '-subj', '/CN=Unrelated test root', '-days', '1',
                        '-keyout', str(root / 'fixture.key'), '-out', str(bundle)],
                       check=True, capture_output=True, env=env)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(app)],
                       check=True, capture_output=True)
        check('relay certificate untrusted by replacement CA', 1, 'unable to get local issuer certificate')
        if args.https_discovery:
            check('HTTPS peer untrusted by replacement CA', 1,
                  'HTTPS discovery peer certificate verification failed', https)
        bundle.unlink()
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(app)],
                       check=True, capture_output=True)
        check('missing packaged CA', 1, 'reinstall the Metadesk app')
        if args.https_discovery:
            check('missing packaged CA for HTTPS', 1, 'reinstall the Metadesk app', https)


if __name__ == '__main__':
    main()
