"""Every release build that ships a viewer also ships its terminal pane (md-72z1.31).

meson's `shell` feature defaults to auto: a producer without libvterm would
quietly build a client with no terminal pane. Client-bearing release builds
must therefore set it to enabled, so a missing libvterm fails configuration."""
import re
import shlex
import unittest

from test_signers import PRODUCERS, ROOT


def setup_options(script):
    source = (ROOT / script).read_text().replace("\\\n", " ")
    setups = re.findall(r"^\s*meson setup (.+)$", source, re.M)
    return source, [dict(arg.removeprefix("-D").split("=", 1)
                         for arg in shlex.split(setup, comments=True)
                         if arg.startswith("-D") and "=" in arg)
                    for setup in setups]


def mode_variables(source, mode):
    """Shell assignments in one `case "$mode"` arm of packaging/linux/build.sh."""
    arm = re.search(rf"^\s*{mode}\)(.*?)^\s*;;", source, re.M | re.S)
    return dict(re.findall(r"(?:^|[\s;])(\w+)=([\w$\{\}:-]+)", arm[1])) if arm else {}


class ReleaseTerminal(unittest.TestCase):
    def test_client_builds_require_libvterm(self):
        for script, bundles in PRODUCERS.items():
            with self.subTest(bundles=bundles):
                source, setups = setup_options(script)
                self.assertTrue(setups, f"{script}: no release Meson setup found")
                for options in setups:
                    shell = options.get("shell")
                    if shell == "$shell":
                        # Linux native packages ship the client; OCI is host-only
                        # and keeps the unqualified shell disabled (plan §2.9).
                        native = mode_variables(source, "native")
                        oci = mode_variables(source, "oci")
                        self.assertEqual((native.get("client"), native.get("shell")),
                                         ("true", "enabled"), script)
                        self.assertEqual((oci.get("client"), oci.get("shell")),
                                         ("false", "disabled"), script)
                    else:
                        self.assertEqual(shell, "enabled",
                                         f"{script}: release client build must set -Dshell=enabled")

    def test_mode_parser_reads_build_sh_arms(self):
        source = (ROOT / "packaging/linux/build.sh").read_text()
        self.assertEqual(mode_variables(source, "native")["screenshot"], "enabled")
        self.assertEqual(mode_variables(source, "oci")["libdir"], "lib")
        self.assertEqual(mode_variables(source, "missing"), {})


if __name__ == "__main__":
    unittest.main()
