#!/usr/bin/env python3
"""Check the audio closure and run a device-free probe on a trusted installed host."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

LIBRARIES = ('opus', 'ogg', 'swresample', 'speexdsp')


def check_dependencies(output, platform, host):
    if platform == 'linux' and re.search(r'=>\s+not found\b', output):
        raise ValueError('unresolved ELF dependency')
    for lib in LIBRARIES:
        family = rf'(?:lib)?{lib}(?:[.-][\w.-]+)?'
        if platform == 'darwin':
            match = re.search(rf'^\s+@rpath/({family}\.dylib)\s', output, re.M)
            found = match and (host.parent / '../Frameworks' / match[1]).is_file()
        elif platform == 'win32':
            match = re.search(rf'^\s+Name: ({family}\.dll)\s*$', output, re.M | re.I)
            found = match and (host.parent / match[1]).is_file()
        else:
            found = re.search(rf'^[ \t]*{family}\.so(?:\.[\w.]+)?\s+=>\s+/', output, re.M)
        if not found:
            raise ValueError(f'missing installed audio dependency: {lib}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('installed_host', type=Path)
    args = parser.parse_args()
    host = args.installed_host.resolve(strict=True)
    commands = {'linux': ['ldd'], 'darwin': ['otool', '-L'],
                'win32': ['llvm-readobj', '--coff-imports']}
    if sys.platform not in commands:
        parser.error('unsupported platform')
    # Exercise the artifact without a build-tree loader override.
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(('LD_', 'DYLD_'))}
    output = subprocess.check_output([*commands[sys.platform], host], text=True,
                                     env=env, timeout=15)
    check_dependencies(output, sys.platform, host)
    result = subprocess.check_output([host, '--check-audio'], text=True, env=env, timeout=15)
    if result.strip() != 'audio: ogg-opus swresample speexdsp':
        raise ValueError(f'unexpected runtime capability: {result.strip()}')
    print('PASS: installed host encoded Ogg/Opus and exercised libswresample and SpeexDSP')


if __name__ == '__main__':
    main()
