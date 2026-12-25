#!/usr/bin/env python3
"""Check build metadata using disposable trees and a recording image renderer."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]


class BuildMetadataTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="spool metadata ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.env = os.environ | {"MANIFEST_PYTHON": sys.executable}

    def copy(self, relative):
        target = self.root / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / relative, target)
        return target

    def write_json(self, relative, value):
        target = self.root / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(json.dumps(value), encoding="utf-8")

    def run_tool(self, relative, *args):
        return subprocess.run(
            ["bash", str(self.root / relative), *map(str, args)],
            env=self.env, cwd=self.root, text=True, capture_output=True, timeout=15,
        )

    def assert_ok(self, result):
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def manifest_call(self, function, *args):
        return subprocess.run(
            ["bash", "-c", 'source "$1"; shift; "$@"', "manifest-test",
             str(ROOT / "tools/lib/manifest-sources.sh"), function, *map(str, args)],
            env=self.env, text=True, capture_output=True, timeout=15,
        )

    def test_manifest_readers_preserve_order_and_optional_source_metadata(self):
        manifest = self.root / "manifest.json"
        self.write_json("manifest.json", {
            "sources": {"sample": {"url": "fixture://local", "patches": ["b.patch", "a.patch"],
                                   "vendoredSources": {"vendor/source": {"url": "fixture://vendor", "sha256": "digest"}}},
                        "plain": {}},
            "tools": {"compiler": {"revision": "pinned"}},
            "flags": ["--first", "a value with spaces"],
        })
        for function, args, expected in (
            ("manifest_source_field", ("sample", "url"), "fixture://local\n"),
            ("manifest_source_patches", ("sample",), "b.patch\na.patch\n"),
            ("manifest_source_patches", ("plain",), ""),
            ("manifest_vendored_sources", ("sample",), "vendor/source\tfixture://vendor\tdigest\n"),
            ("manifest_vendored_sources", ("plain",), ""),
            ("manifest_tool_field", ("compiler", "revision"), "pinned\n"),
            ("manifest_json_array", ("flags",), "--first\na value with spaces\n"),
        ):
            with self.subTest(function=function, args=args):
                result = self.manifest_call(function, manifest, *args)
                self.assert_ok(result)
                self.assertEqual(result.stdout, expected)

    def test_manifest_checksums_and_verified_download_cache_need_no_network(self):
        cached = self.root / "source archive"
        cached.write_bytes(b"pinned source bytes")
        digest = hashlib.sha256(cached.read_bytes()).hexdigest()
        self.assert_ok(self.manifest_call("verify_sha256", cached, digest))
        result = self.manifest_call("verify_sha256", cached, "0" * 64)
        self.assertEqual(result.returncode, 1)
        self.assertIn("checksum mismatch", result.stderr)
        self.assertIn(digest, result.stderr)
        # A curl trap makes even a regression in cache handling stay offline.
        binary = self.root / "bin/curl"
        binary.parent.mkdir()
        binary.write_text('#!/usr/bin/env bash\necho "unexpected download" >&2\nexit 99\n')
        binary.chmod(0o755)
        self.env["PATH"] = str(binary.parent) + os.pathsep + self.env["PATH"]
        result = self.manifest_call("download_verified", "fixture://must-not-download", digest, cached)
        self.assert_ok(result)
        self.assertNotIn("unexpected download", result.stderr)
        self.assertEqual(cached.read_bytes(), b"pinned source bytes")

    def test_verified_download_retries_transient_failures_then_accepts_only_the_pin(self):
        good = b"pinned source bytes"
        digest = hashlib.sha256(good).hexdigest()
        # Fail, then serve an error page, then the pinned bytes.
        binary = self.root / "bin/curl"
        binary.parent.mkdir()
        binary.write_text(f"#!{sys.executable}\n" + """
import pathlib, sys
count = pathlib.Path(sys.argv[0]).with_name("count")
attempt = int(count.read_text()) + 1 if count.exists() else 1
count.write_text(str(attempt))
if attempt == 1:
    sys.exit(22)
target = pathlib.Path(sys.argv[sys.argv.index("-o") + 1])
target.write_bytes(b"<html>error</html>" if attempt == 2 else b"pinned source bytes")
""", encoding="utf-8")
        binary.chmod(0o755)
        self.env |= {"PATH": str(binary.parent) + os.pathsep + self.env["PATH"],
                     "SPOOL_DOWNLOAD_RETRY_DELAY": "0"}
        destination = self.root / "downloads/source.archive"
        self.assert_ok(self.manifest_call("download_verified", "fixture://flaky", digest, destination))
        self.assertEqual(destination.read_bytes(), good)
        self.assertEqual((binary.parent / "count").read_text(), "3")
        # A wrong pin is never accepted and the retry budget is bounded.
        (binary.parent / "count").unlink()
        result = self.manifest_call("download_verified", "fixture://flaky", "0" * 64, destination)
        self.assertEqual(result.returncode, 1)
        self.assertFalse(destination.exists())
        self.assertEqual((binary.parent / "count").read_text(), "4")

    def splash(self):
        self.copy("tools/generate-splash.sh")
        self.copy("tools/lib/manifest-sources.sh")
        self.copy("tools/manifests/splash.json")
        (self.root / "VERSION").write_text("0.1.2\n")
        binary = self.root / "bin/magick"
        binary.parent.mkdir()
        # Record command contracts, not pixel output; never bootstrap ImageMagick/Nix.
        binary.write_text(f"#!{sys.executable}\n" + """
import json, os, pathlib, sys
with open(os.environ['MAGICK_CALLS'], 'a') as output:
    output.write(json.dumps(sys.argv[1:]) + '\\n')
if sys.argv[-1] == 'info:':
    print('260x260+0+0')
else:
    pathlib.Path(sys.argv[-1]).write_bytes(b'fixture image')
""", encoding="utf-8")
        binary.chmod(0o755)
        self.env |= {"PATH": str(binary.parent) + os.pathsep + self.env["PATH"],
                     "MAGICK_CALLS": str(self.root / "calls.jsonl")}

    def test_splash_platform_outputs_follow_manifest_dimensions_and_version(self):
        self.splash()
        manifest = json.loads((ROOT / "tools/manifests/splash.json").read_text())
        for platform in ("desktop", "webos", "android"):
            with self.subTest(platform=platform):
                calls_file = self.root / "calls.jsonl"
                calls_file.unlink(missing_ok=True)
                output = self.root / platform
                result = self.run_tool("tools/generate-splash.sh", "--platform", platform,
                                       "--out", output, "--version", "0.2.3")
                self.assert_ok(result)
                self.assertTrue((output / "splash-core.png").is_file())
                calls = [json.loads(line) for line in calls_file.read_text().splitlines()]
                renders = [call for call in calls if "-annotate" in call]
                self.assertTrue(renders)
                self.assertTrue(all(manifest["version"]["prefix"] + "0.2.3" in call for call in renders))
                sizes = {Path(call[-1]).relative_to(output).as_posix(): call[call.index("-resize") + 1]
                         for call in renders if Path(call[-1]).is_relative_to(output)}
                android = manifest["android"]
                if platform == "android":
                    widths = []
                    for suffix, key in (("", "phoneCoreWidthDp"), ("-television", "tvCoreWidthDp")):
                        width = android[key] * android["coreDensityBucket"] // 160
                        widths.append(width)
                        height = width * manifest["core"]["height"] // manifest["core"]["width"]
                        name = f"res/drawable{suffix}-xxxhdpi/spool_splash_core.png"
                        self.assertEqual(sizes[name], f"{width}x{height}!")
                        self.assertTrue((output / f"res/drawable{suffix}-nodpi/spool_splash_icon.png").is_file())
                    height = max(widths) * manifest["core"]["height"] // manifest["core"]["width"]
                    self.assertEqual(sizes["splash-core.png"], f"{max(widths)}x{height}!")
                    layer = ET.parse(output / "res/drawable/spool_splash.xml").getroot()
                    self.assertEqual(layer.find("item/bitmap").get("{http://schemas.android.com/apk/res/android}src"),
                                     "@drawable/spool_splash_core")
                else:
                    width = manifest["core"]["width"] if platform == "webos" else android["systemIconSourceWidth"]
                    height = width * manifest["core"]["height"] // manifest["core"]["width"]
                    self.assertEqual(sizes["splash-core.png"], f"{width}x{height}!")
                    if platform == "webos":
                        frame = next(call for call in calls if call[-1] == str(output / "splash.png"))
                        self.assertEqual(frame[1], f'{manifest["reference"]["width"]}x{manifest["reference"]["height"]}')

    def test_splash_default_version_and_invalid_arguments(self):
        self.splash()
        result = self.run_tool("tools/generate-splash.sh", "--platform", "desktop", "--out", self.root / "output")
        self.assert_ok(result)
        self.assertIn("v0.1.2", (self.root / "calls.jsonl").read_text())
        (self.root / "calls.jsonl").unlink()
        for args in ((), ("--platform", "desktop"), ("--unknown",),
                     ("--platform", "invalid", "--out", self.root / "bad")):
            with self.subTest(args=args):
                result = self.run_tool("tools/generate-splash.sh", *args)
                self.assertEqual(result.returncode, 2)
                self.assertFalse((self.root / "calls.jsonl").exists())
        self.assertFalse((self.root / "bad").exists())


if __name__ == "__main__":
    unittest.main()
