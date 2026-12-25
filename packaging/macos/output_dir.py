#!/usr/bin/env python3
"""Decide whether a release build may write to OUTPUT.

Usage: output_dir.py SOURCE_TREE OUTPUT   (exit 0 if allowed, 2 if not)

Outputs outside SOURCE_TREE are allowed. Inside it, only paths that Git
ignores are allowed (for example under an ignored build/ directory): the
build must not leave untracked files in the checkout or write over tracked
ones. Without Git metadata (an exported source tree) every in-tree path is
refused.
"""
from pathlib import Path
import subprocess
import sys


def output_allowed(source_tree, output):
    tree = Path(source_tree).resolve()
    out = Path(output).resolve()
    if not out.is_relative_to(tree):
        return True
    if out == tree:
        return False
    # Tracked paths are never reported as ignored, even when a pattern matches.
    result = subprocess.run(['git', '-C', str(tree), 'check-ignore', '--quiet', '--', str(out)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return result.returncode == 0


def main(argv):
    if len(argv) != 3:
        print(__doc__.strip().splitlines()[2], file=sys.stderr)
        return 2
    if output_allowed(argv[1], argv[2]):
        return 0
    print('output must be outside the source tree or in a Git-ignored directory: ' + argv[2],
          file=sys.stderr)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
