"""Fixture tests of patch staging/fail-closed wiring, NOT FFmpeg build evidence."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "packaging/ffmpeg/build-minimal-lgpl.sh"
SH = shutil.which("sh")


@unittest.skipUnless(os.name != "nt" and SH and shutil.which("patch"), "requires POSIX paths, sh and patch")
class PatchWiring(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="md-ffmpeg-wiring-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.source = self.root / "source"
        (self.source / "libavcodec").mkdir(parents=True)
        self.encoder = self.source / "libavcodec/mfenc.c"
        self.original = (
            "        if (avctx->flags & AV_CODEC_FLAG_LOW_DELAY)\n"
            "            ICodecAPI_SetValue(c->codec_api, &ff_CODECAPI_AVLowLatencyMode, FF_VAL_VT_UI4(1));\n"
            "    }\n"
            "    return 0;\n"
            "}\n"
            "\n"
            "static int mf_init_encoder(AVCodecContext *avctx)\n"
            "{\n"
            "    MFContext *c = avctx->priv_data;\n"
        )
        self.encoder.write_text(self.original)
        self.vt_encoder = self.source / "libavcodec/videotoolboxenc.c"
        self.vt_original = (
            "    .hw_configs       = vt_encode_hw_configs,\n"
            "};\n\n"
            "static const AVOption hevc_options[] = {\n"
            '    { "profile", "Profile", OFFSET(profile), AV_OPT_TYPE_INT, { .i64 = AV_PROFILE_UNKNOWN }, AV_PROFILE_UNKNOWN, INT_MAX, VE, .unit = "profile" },\n'
            '    { "main",     "Main Profile",     0, AV_OPT_TYPE_CONST, { .i64 = AV_PROFILE_HEVC_MAIN    }, INT_MIN, INT_MAX, VE, .unit = "profile" },\n'
        )
        self.vt_encoder.write_text(self.vt_original)
        (self.source / "COPYING.LGPLv2.1").write_text("fixture license\n")
        configure = self.source / "configure"
        configure.write_text('''#!/bin/sh
set -eu
mediafoundation_extralibs="-lmfuuid -lole32 -lstrmiids"
for arg; do
    case "$arg" in
        --prefix=*) printf '%s\\n' "${arg#*=}" > .prefix ;;
        --enable-encoder=*) encoders=${arg#*=} ;;
        --enable-swresample) swresample=1 ;;
    esac
done
printf '#define CONFIG_SWRESAMPLE %s\n' "${swresample:-0}" > config.h
printf '#define CONFIG_H264_DECODER 1\\n#define CONFIG_H264_PARSER 1\\n' > config_components.h
for name in $(printf '%s' "$encoders" | tr ',' ' ' | tr '[:lower:]' '[:upper:]'); do
    printf '#define CONFIG_%s_ENCODER 1\\n' "$name" >> config_components.h
done
for name in GPL NONFREE VERSION3 LIBX264 LIBOPENH264; do
    printf '#define CONFIG_%s 0\\n' "$name" >> config.h
done
echo 'License: LGPL version 2.1 or later'
''')
        configure.chmod(0o755)
        tools = self.root / "tools"
        tools.mkdir()
        make = tools / "make"
        make.write_text('#!/bin/sh\nset -eu\nif [ "${1:-}" = install ]; then mkdir -p "$(cat .prefix)"; fi\n')
        make.chmod(0o755)
        self.env = dict(os.environ, PATH=str(tools) + os.pathsep + os.environ["PATH"])

    def run_profile(self, profile, arch=None, output="output"):
        env = dict(self.env)
        if arch:
            env["MD_FFMPEG_ARCH"] = arch
        return subprocess.run([SH, str(SCRIPT), profile, str(self.source), str(self.root / output)],
                              env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def test_arch_correct_qsv_inventory_and_flags(self):
        for profile in ('windows', 'container', 'flatpak'):
            for arch in ('aarch64', 'arm64', 'x86_64', 'x86', 'i686'):
                with self.subTest(profile=profile, arch=arch):
                    output = profile + '-' + arch
                    result = self.run_profile(profile, arch, output)
                    self.assertEqual(result.returncode, 0, result.stdout)
                    args = (self.root / output / 'configure-args.txt').read_text().splitlines()
                    encoders = (self.root / output / 'encoders.txt').read_text().strip().split(',')
                    intel = arch in ('x86_64', 'x86', 'i686')
                    self.assertEqual('--enable-swresample' in args, profile == 'windows')
                    self.assertEqual('--enable-libvpl' in args, intel)
                    self.assertEqual('--disable-libvpl' in args, not intel)
                    self.assertEqual('h264_qsv' in encoders, intel)
                    self.assertIn('h264_nvenc', encoders)
                    self.assertIn('h264_amf', encoders)
                    self.assertIn('h264_mf' if profile == 'windows' else 'h264_vaapi', encoders)

    def test_target_compiler_inference_and_explicit_override(self):
        helper = SCRIPT.with_name('profile-encoders.sh')
        compiler = self.root / 'target-cc'
        compiler.write_text('#!/bin/sh\nprintf \'%s\\n\' x86_64-w64-mingw32\n')
        compiler.chmod(0o755)
        env = dict(self.env, CC=str(compiler))
        env.pop('MD_FFMPEG_ARCH', None)
        encoders = subprocess.check_output([SH, str(helper), 'windows'], env=env, text=True)
        self.assertIn('h264_qsv', encoders)
        env['MD_FFMPEG_ARCH'] = 'aarch64'
        compiler.write_text('#!/bin/sh\nexit 99\n')
        encoders = subprocess.check_output([SH, str(helper), 'windows'], env=env, text=True)
        self.assertNotIn('h264_qsv', encoders)

    def test_windows_patches_private_copy_and_retains_receipt(self):
        result = self.run_profile("windows")
        self.assertEqual(result.returncode, 0, result.stdout)
        out = self.root / "output"
        self.assertEqual(self.encoder.read_text(), self.original)
        self.assertIn("FF_VAL_VT_BOOL(VARIANT_TRUE)", (out / "source/libavcodec/mfenc.c").read_text())
        self.assertTrue((out / "patches/0001-mf-low-latency-vt-bool.patch").is_file())
        self.assertTrue((out / "patches/0002-mf-live-mean-bitrate.patch").is_file())
        self.assertIn("avpriv_md_mf_set_bitrate", (out / "source/libavcodec/mfenc.c").read_text())
        self.assertIn("-loleaut32", (out / "source/configure").read_text())
        args = (out / "configure-args.txt").read_text().splitlines()
        self.assertEqual(args[0], str(out / "source/configure"))
        self.assertIn("--enable-d3d11va", args)
        self.assertIn("--disable-gpl", args)

    def test_windows_rejects_patch_drift_before_configure(self):
        self.encoder.write_text("unrecognized upstream source\n")
        result = self.run_profile("windows")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("MF low-latency patch failed", result.stdout)
        self.assertFalse((self.root / "output/configure-args.txt").exists())
        self.assertEqual(self.encoder.read_text(), "unrecognized upstream source\n")

    def test_windows_rejects_live_bitrate_patch_drift(self):
        self.encoder.write_text(self.original.replace("static int mf_init_encoder", "static int moved_init"))
        result = self.run_profile("windows")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("MF live bitrate patch failed", result.stdout)
        self.assertFalse((self.root / "output/configure-args.txt").exists())

    def test_windows_does_not_reverse_an_already_applied_fix(self):
        fixed = self.original.replace("FF_VAL_VT_UI4(1)", "FF_VAL_VT_BOOL(VARIANT_TRUE)")
        self.encoder.write_text(fixed)
        result = self.run_profile("windows")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("MF low-latency patch failed", result.stdout)
        self.assertFalse((self.root / "output/configure-args.txt").exists())
        self.assertEqual(self.encoder.read_text(), fixed)
        self.assertEqual((self.root / "output/source/libavcodec/mfenc.c").read_text(), fixed)

    def test_desktop_profile_fails_when_swresample_is_missing(self):
        configure = self.source / "configure"
        configure.write_text(configure.read_text().replace("swresample=1", "swresample=0"))
        result = self.run_profile("macos")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing libswresample", result.stdout)

    def test_macos_stages_only_vt_patch_on_private_copy(self):
        result = self.run_profile("macos")
        self.assertEqual(result.returncode, 0, result.stdout)
        out = self.root / "output"
        self.assertEqual(self.vt_encoder.read_text(), self.vt_original)
        self.assertEqual((out / "source/libavcodec/mfenc.c").read_text(), self.original)
        self.assertIn("avpriv_metadesk_vt_set_rate",
                      (out / "source/libavcodec/videotoolboxenc.c").read_text())
        self.assertEqual([p.name for p in (out / "patches").iterdir()],
                         ["0002-vt-live-rate.patch"])

    def test_macos_rejects_patch_drift_before_configure(self):
        self.vt_encoder.write_text("unrecognized upstream source\n")
        result = self.run_profile("macos")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("VideoToolbox live rate patch failed", result.stdout)
        self.assertFalse((self.root / "output/configure-args.txt").exists())


if __name__ == "__main__":
    unittest.main()
