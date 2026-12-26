"""Give namcap's dependency check the libraries of 64-bit Arch Linux ARM (md-njz4).

namcap 3.6 (rules/sodepends.py) files every `ldconfig -p` entry that is not
"libc6,x86-64" under i686, then looks the NEEDED libraries of a 64-bit ELF
file up under x86-64 only. On aarch64 that cache is empty, every library is an
"uninstalled dependency" and a missing depends entry is never reported. This
adds the 64-bit AArch64 entries to the cache namcap reads. Loaded only for the
namcap run (PYTHONPATH); if namcap changes shape, the lookup stays broken and
build-in-container.sh fails on its "uninstalled dependency" warnings.
"""
import os
import re
import subprocess

import Namcap.rules.sodepends as sodepends

_namcap_fill = sodepends.filllibcache


def filllibcache():
    _namcap_fill()
    listing = subprocess.run(['ldconfig', '-p'], env=dict(os.environ, LC_ALL='C'), capture_output=True,
                             text=True, check=True).stdout
    for name, kind, path in re.findall(r'^\s*(\S+) \(([^)]*)\) => (\S+)$', listing, re.M):
        if kind.startswith('libc6,AArch64'):
            sodepends.libcache['x86-64'][name] = path


sodepends.filllibcache = filllibcache
