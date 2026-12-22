#!/usr/bin/env python3
"""Render the personal-tap cask for an assembled macOS release asset."""

import argparse
from pathlib import Path
import re

TEMPLATE = Path(__file__).with_name("metadesk.rb.in")


def render(version, url, sha256):
    version = version.removeprefix("v")
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z]+(?:\.[0-9A-Za-z]+)*)?", version):
        raise ValueError("expected a three-part release version, optionally with a prerelease suffix")
    match = re.fullmatch(
        rf"https://github\.com/([\w.-]+/[\w.-]+)/releases/download/v{re.escape(version)}"
        rf"/Metadesk-v{re.escape(version)}-macos-arm64(-adhoc)?\.dmg",
        url, flags=re.ASCII,
    )
    if not match or any(part in (".", "..") for part in match[1].split("/")):
        raise ValueError("expected the matching GitHub release DMG URL for Apple silicon")
    if not re.fullmatch(r"[0-9a-fA-F]{64}", sha256):
        raise ValueError("expected a 64-digit SHA-256")
    return (TEMPLATE.read_text()
            .replace("@VERSION@", version)
            .replace("@SHA256@", sha256.lower())
            .replace("@REPO@", match[1])
            .replace("@SUFFIX@", match[2] or "")
            .replace("@SIGNING@", "The apps are ad-hoc signed and not notarized."
                     if match[2] else "The DMG is notarized."))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("version")
    parser.add_argument("url")
    parser.add_argument("sha256")
    args = parser.parse_args()
    try:
        print(render(args.version, args.url, args.sha256), end="")
    except ValueError as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
