#!/usr/bin/env python3
"""Flatpak file-transfer sandbox regression (md-72z1.18).

The Flatpak ships only the viewer client and the Manager. File transfer in
the sandbox goes through the FileChooser/Documents portals and SDL's
FileTransfer-portal drops; no host file service or configured root runs in
it. Guard that no manifest change widens host filesystem access or stages a
host to make file transfer "work" (see packaging/flatpak/FILES.md)."""
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
FLATPAK = ROOT / "packaging" / "flatpak"
FORBIDDEN_PREFIXES = (
    "--filesystem",              # host, home, xdg-*, absolute paths: use portals
    "--socket=session-bus",
    "--socket=system-bus",
    "--device=all",
    "--talk-name=org.freedesktop.Flatpak",  # flatpak-spawn --host escape
    "--no-talk-name=org.freedesktop.portal",
    "--persist",
)


def fail(message):
    print(f"FAIL: {message}")
    return 1


def main():
    failures = 0
    for app in ("org.metadesk.Client", "org.metadesk.Manager"):
        manifest = json.loads((FLATPAK / f"{app}.json").read_text())
        for arg in manifest.get("finish-args", []):
            if arg.startswith(FORBIDDEN_PREFIXES):
                failures += fail(f"{app} grants {arg}; file transfer must use portals")
        if "host" in manifest.get("command", ""):
            failures += fail(f"{app} launches a host")
        for module in manifest.get("modules", []):
            if not isinstance(module, dict):
                continue
            for command in module.get("build-commands", []):
                words = command.split()
                if "metadesk-host" in command or (
                        "packaging/flatpak/build-product.sh" in words and
                        words[-1] not in ("client", "manager")):
                    failures += fail(f"{app} stages a host: {command}")
    if "metadesk-host" in (FLATPAK / "build-product.sh").read_text():
        failures += fail("build-product.sh stages a host binary")
    docs = (FLATPAK / "FILES.md").read_text()
    for required in ("FileChooser", "RENAME_NOREPLACE", "vnd.portal.filetransfer", "no configured roots"):
        if required not in docs:
            failures += fail(f"FILES.md does not document {required!r}")
    if failures:
        return 1
    print("flatpak file-transfer sandbox: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
