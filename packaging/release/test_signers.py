"""Check the signer configuration at the shared release build entry points."""

from pathlib import Path
import re
import shlex
import unittest

ROOT = Path(__file__).resolve().parents[2]

# Downstream packagers (including the cask and winget) don't rebuild the
# products. Check each distinct Meson setup, not each wrapper or asset name.
PRODUCERS = {
    "packaging/windows/build-arm64.sh": "MSI / winget",
    "packaging/macos/build-app.sh": "app / DMG / Homebrew cask",
    "packaging/linux/build.sh": "DEB / RPM / OCI",
    "packaging/flatpak/build-product.sh": "Flatpak Client / Manager / AppImage",
}


class ReleaseSigners(unittest.TestCase):
    def test_producers_explicitly_enable_nip46(self):
        # NIP-46 is the common usable backend. Do not count Linux-only D-Bus,
        # Unix-socket signers on Windows, or an ephemeral direct key.
        for script, bundles in PRODUCERS.items():
            with self.subTest(bundles=bundles):
                source = (ROOT / script).read_text().replace("\\\n", " ")
                setups = re.findall(r"^\s*meson setup (.+)$", source, re.M)
                self.assertTrue(setups, f"{script}: no release Meson setup found")
                for setup in setups:
                    options = dict(arg.removeprefix("-D").split("=", 1)
                                   for arg in shlex.split(setup, comments=True)
                                   if arg.startswith("-D") and "=" in arg)
                    self.assertEqual(options.get("signer_nip46"), "true",
                                     f"{script}: release setup must enable NIP-46")

    def test_windows_builds_nip46_link_dependencies(self):
        source = (ROOT / "packaging/windows/build-arm64.sh").read_text()
        target_build = re.search(r"^cmake --build .* --target (.+)$",
                                 source.replace("\\\n", " "), re.M)
        self.assertIsNotNone(target_build, "Windows nostrc target build not found")
        targets = set(shlex.split(target_build[1]))
        self.assertFalse({"nostr_nip46_core", "nip04"} - targets,
                         "Windows must build both NIP-46 and NIP-04 archives")
