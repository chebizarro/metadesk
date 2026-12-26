#!/usr/bin/env python3
"""Fail a Flatpak whose shipped libraries are not the ones that load (md-50ig).

Hashing what the bundle ships says nothing about what the sandbox loads: the
reviewed Opus went to /app/lib64, was hashed and listed in the SBOM, and both
apps loaded the GNOME runtime's copy. This runs ldd inside the sandbox over
every shipped ELF file, with the library path the shipped launchers set
(wrap-runtime.sh), and requires that

  * every shared library we ship is in /app/lib, the only app directory the
    Flatpak loader searches;
  * every soname we ship (file name or ELF SONAME) resolves to /app/lib, not
    to a runtime copy of the same library;
  * nothing resolves to another app directory, and nothing is "not found".

On success prints {soname: loaded path} for the release inventory.

usage: check-loaded-libraries.py DEPLOYED_FILES APP_ID
"""
import json
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys

LIBRARY = re.compile(r'\.so(\.[0-9]+)*$')
LIBDIR = PurePosixPath('lib')


def elf_files(root):
    """Paths (relative to ROOT) of the regular ELF files in the deployed tree."""
    found = []
    for path in sorted(root.rglob('*')):
        if path.is_file() and not path.is_symlink():
            with path.open('rb') as stream:
                if stream.read(4) == b'\x7fELF':
                    found.append(PurePosixPath(path.relative_to(root).as_posix()))
    return found


def readelf_soname(path):
    output = subprocess.check_output(['readelf', '-d', '--wide', str(path)], text=True)
    match = re.search(r'\(SONAME\)\s+Library soname: \[(.+?)\]', output)
    return match.group(1) if match else None


def shipped_libraries(root, soname=readelf_soname):
    """{name: relative path} by file name (symlinks too) and by ELF SONAME."""
    shipped = {}
    for path in sorted(root.rglob('*')):
        if not LIBRARY.search(path.name) or not (path.is_file() or path.is_symlink()):
            continue
        relative = PurePosixPath(path.relative_to(root).as_posix())
        shipped.setdefault(path.name, relative)
        if path.is_file() and not path.is_symlink():
            name = soname(path)
            if name:
                shipped.setdefault(name, relative)
    return shipped


def parse_ldd(text):
    """{elf: {soname: path or None}} from `printf 'ELF:\\n'; ldd ELF` sections."""
    sections, current = {}, None
    for line in text.splitlines():
        if line and not line[0].isspace() and line.endswith(':'):
            current = sections.setdefault(line[:-1], {})
            continue
        match = re.match(r'\s+(\S+) => (?:not found|(\S+))', line)
        if match and current is not None:
            current[match.group(1)] = match.group(2)
    return sections


def check(shipped, sections, expected):
    """Errors for the policy in the module docstring; empty when it holds."""
    errors = []
    for name, relative in sorted(shipped.items()):
        if name == relative.name and relative.parent != LIBDIR:
            errors.append(f'/app/{relative}: shipped outside /app/lib, which is the only app '
                          'library directory the Flatpak loader searches')
    for elf in expected:
        if elf not in sections:
            errors.append(f'{elf}: no ldd result from the sandbox')
    loaded = {}
    for elf, resolved in sorted(sections.items()):
        for name, path in sorted(resolved.items()):
            if path is None:
                errors.append(f'{elf}: {name} not found in the sandbox')
                continue
            where = PurePosixPath(path)
            if name in shipped and where != '/app' / LIBDIR / name:
                errors.append(f'{elf}: {name} loads from {path}, not the /app/{shipped[name]} we ship '
                              '(runtime-resolved duplicate)')
            elif where.is_relative_to('/app') and where.parent != '/app' / LIBDIR:
                errors.append(f'{elf}: {name} loads from {path}, outside /app/lib')
            if loaded.setdefault(name, path) != path:
                errors.append(f'{name} loads from both {loaded[name]} and {path}')
    return errors, dict(sorted(loaded.items()))


# The search path wrap-runtime.sh gives every shipped executable.
LAUNCHER_PATH = 'export LD_LIBRARY_PATH="/app/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"'


def sandbox_ldd(app_id, elfs):
    """One ldd section per file, by the sandbox's loader with the launchers' path."""
    script = LAUNCHER_PATH + '; for f do printf "%s:\\n" "$f"; ldd "$f" 2>&1 || :; done'
    return subprocess.run(['flatpak', 'run', '--user', '--command=sh', app_id, '-c', script, 'sh', *elfs],
                          check=True, capture_output=True, text=True).stdout


def main(argv):
    if len(argv) != 3:
        sys.exit(__doc__.rsplit('usage: ', 1)[1].strip())
    root, app_id = Path(argv[1]), argv[2]
    elfs = [f'/app/{relative}' for relative in elf_files(root)]
    if not elfs:
        sys.exit(f'{root}: no ELF files')
    errors, loaded = check(shipped_libraries(root), parse_ldd(sandbox_ldd(app_id, elfs)), elfs)
    if errors:
        print(f'{app_id}: shipped libraries are not the ones the sandbox loads:', file=sys.stderr)
        print('\n'.join(errors), file=sys.stderr)
        return 1
    print(json.dumps(loaded, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
