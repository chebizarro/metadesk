"""Check mesh configuration at every release product build entry point."""
import re
import subprocess
import tempfile
from pathlib import Path
import shlex
import unittest

from test_signers import PRODUCERS, ROOT


class ReleaseMesh(unittest.TestCase):
    def test_producers_require_static_embedded_node(self):
        for script, bundles in PRODUCERS.items():
            with self.subTest(bundles=bundles):
                source = (ROOT / script).read_text().replace("\\\n", " ")
                setups = re.findall(r"^\s*meson setup (.+)$", source, re.M)
                self.assertTrue(setups, f"{script}: no release Meson setup found")
                for setup in setups:
                    options = [arg for arg in shlex.split(setup, comments=True)
                               if arg.startswith(("-Dfips_embedded=", "-Dfips_embedded_link="))]
                    if script == "packaging/linux/build.sh":
                        # Evaluate the actual shell policy for both build modes,
                        # without building or invoking a real dependency prefix.
                        policy = source[source.index("fips=enabled"):source.index("meson setup")]
                        for mode, prefix, expected in (("native", "", None), ("native", "prefix", "enabled"),
                                                       ("oci", "", "disabled"), ("oci", "prefix", "enabled")):
                            with tempfile.TemporaryDirectory() as temp:
                                stub = Path(temp) / "packaging/linux/fipsnode-prefix.sh"
                                stub.parent.mkdir(parents=True)
                                stub.write_text('use_fipsnode_prefix() { test "$1" = prefix; }\n')
                                probe = subprocess.run(
                                    ["sh", "-c", f'mode=$1; MD_FIPSNODE_PREFIX=$2; src=$3\n{policy}\nprintf "%s" "$fips"',
                                     "probe", mode, prefix, temp],
                                    text=True, capture_output=True)
                            if expected is None:
                                self.assertEqual(probe.returncode, 2)
                            else:
                                self.assertEqual((probe.returncode, probe.stdout), (0, expected))
                        options = [arg.replace("$fips", "enabled") for arg in options]
                    self.assertCountEqual(options, ["-Dfips_embedded=enabled", "-Dfips_embedded_link=static"],
                                          f"{script}: release must require the statically linked node")

    def test_windows_builds_node_from_locked_nostrc(self):
        script = ROOT / "packaging/windows/build-arm64.sh"
        source = script.read_text().replace("\\\n", " ")
        self.assertNotIn("-DBUILD_FIPS=OFF", source)
        self.assertIn("-DBUILD_FIPS=ON", source)
        self.assertIn("patches/0001-nip11-use-windows-ca.patch", source)
        self.assertRegex(source, r'cmake --build "\$out/nostrc/build" --target .*\bfipsnode_static_archive\b')
