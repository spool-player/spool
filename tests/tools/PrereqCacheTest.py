#!/usr/bin/env python3
"""Check the shared prerequisite store against a disposable checkout: keys
follow their inputs, concurrent misses build once, and nothing unfinished or
in use is ever published or pruned."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
LIBRARY = "tools/lib/prereq-cache.sh"


def git(cwd, *args):
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *args], cwd=cwd, check=True,
                   capture_output=True)


class PrereqCacheTest(unittest.TestCase):
    BUILDER = '''
build() { echo built >>"$COUNT"; sleep "${DELAY:-0}"; echo payload >"$1/payload"; }
prereq_cache_locate linux-mpv
prereq_cache_ensure build
echo "$PREREQ_DIR"
'''

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="spool prereq ")
        self.addCleanup(temporary.cleanup)
        base = Path(temporary.name)
        self.checkout = base / "checkout"
        self.store = base / "store"
        for relative in ("tools/lib/prereq_cache.py", LIBRARY, "tools/toolchain-versions.py",
                         "tools/lib/build-common.sh"):
            (self.checkout / relative).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / relative, self.checkout / relative)
        shutil.copytree(ROOT / "tools/manifests", self.checkout / "tools/manifests")
        self.mpv = self.checkout / "mpv"
        self.mpv.mkdir()
        (self.mpv / "meson.build").write_text("project('mpv')\n")
        git(self.mpv, "init", "-q")
        git(self.mpv, "add", ".")
        git(self.mpv, "commit", "-qm", "one")
        self.env = {k: v for k, v in os.environ.items() if k not in ("CI", "SPOOL_PREREQ_CACHE")} | {
            "SPOOL_PREREQ_CACHE": str(self.store),
            "NIX_CC": "/nix/store/00000000000000000000000000000000-cc",
            "nativeBuildInputs": "/nix/store/11111111111111111111111111111111-meson",
            "COUNT": str(base / "count"),
        }

    def script(self, body):
        return f'set -euo pipefail; source "{self.checkout / LIBRARY}"\n{body}'

    def bash(self, body, env=None, check=True):
        result = subprocess.run(["bash", "-c", self.script(body)], env=env or self.env, cwd=self.checkout,
                                text=True, capture_output=True, timeout=60)
        if check:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

    def key(self, env=None):
        result = self.bash('prereq_cache_locate linux-mpv && echo "$PREREQ_KEY"', env=env, check=False)
        return result.stdout.strip() if result.returncode == 0 else None

    def tool(self, *args):
        return subprocess.run(["python3", str(self.checkout / "tools/lib/prereq_cache.py"), *args],
                              env=self.env, text=True, capture_output=True, timeout=60)

    def builds(self):
        path = Path(self.env["COUNT"])
        return len(path.read_text().splitlines()) if path.exists() else 0

    def test_inputs_decide_the_key(self):
        first = self.key() or ""
        self.assertRegex(first, r"^[0-9a-f]{24}$")
        self.assertEqual(self.key(), first)
        self.assertNotEqual(self.key(self.env | {"NIX_CC": "/nix/store/22222222222222222222222222222222-cc"}),
                            first)
        manifest = self.checkout / "tools/manifests/mpv-native.json"
        manifest.write_text(manifest.read_text().replace('"libmpv=true"', '"libmpv=true", "x=y"'))
        self.assertNotEqual(self.key(), first)

    def test_mpv_commit_and_local_edits(self):
        first = self.key()
        (self.mpv / "meson.build").write_text("project('mpv', version: '2')\n")
        self.assertIsNone(self.key(), "an edited mpv must not be keyed as its commit")
        git(self.mpv, "commit", "-qam", "two")
        second = self.key()
        self.assertIsNotNone(second)
        self.assertNotEqual(second, first)

    def test_store_off(self):
        self.assertIsNone(self.key(self.env | {"SPOOL_PREREQ_CACHE": "0"}))
        env = dict(self.env, CI="true")
        del env["SPOOL_PREREQ_CACHE"]
        self.assertIsNone(self.key(env))

    def test_concurrent_misses_build_once(self):
        env = self.env | {"DELAY": "2"}
        runs = [subprocess.Popen(["bash", "-c", self.script(self.BUILDER)], env=env, cwd=self.checkout,
                                 text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(3)]
        outputs = [run.communicate(timeout=60) for run in runs]
        for run, (out, err) in zip(runs, outputs):
            self.assertEqual(run.returncode, 0, out + err)
        entries = {out.strip() for out, _ in outputs}
        self.assertEqual(len(entries), 1)
        entry = Path(entries.pop())
        self.assertEqual(self.builds(), 1)
        self.assertEqual((entry / "payload").read_text(), "payload\n")
        marker = json.loads((entry / ".spool-prereq.json").read_text())
        self.assertEqual(marker["key"], entry.name)
        self.assertEqual(marker["contents"]["files"], 1)
        self.assertTrue(any("waiting for another worktree's build" in err for _, err in outputs))
        self.bash(self.BUILDER)
        self.assertEqual(self.builds(), 1, "a published entry is reused")

    def test_failed_build_publishes_nothing(self):
        failed = self.bash('''
build() { echo partial >"$1/payload"; false; echo "not reached" >"$1/after"; }
prereq_cache_locate linux-mpv
prereq_cache_ensure build
''', check=False)
        self.assertNotEqual(failed.returncode, 0)
        entry = self.store / "linux" / "mpv" / (self.key() or "")
        self.assertFalse(entry.exists())
        self.assertTrue(list(entry.parent.glob(".staging-*")))
        self.bash(self.BUILDER)
        self.assertEqual(self.builds(), 1)
        self.assertEqual(self.tool("prune").returncode, 0)
        self.assertFalse(list(entry.parent.glob(".staging-*")), "prune clears abandoned staging")
        self.assertTrue((entry / "payload").exists())

    def test_in_place_entry_waits_for_its_marker(self):
        out = self.bash('''
build() {
  [[ "$1" == "$PREREQ_DIR" && ! -e "$1/.spool-prereq.json" ]] || exit 9
  echo "prefix=$1" >"$1/payload"
}
prereq_cache_locate linux-mpv
prereq_cache_ensure --in-place build
cat "$PREREQ_DIR/payload"
''').stdout
        self.assertIn(f"prefix={self.store}/linux/mpv/", out)

    def test_link_replaces_an_older_tree(self):
        old = self.checkout / "build/linux-release/mpv-prefix"
        old.mkdir(parents=True)
        (old / "stale").write_text("x")
        entry = self.bash(self.BUILDER.replace("prereq_cache_ensure build",
                                               f'prereq_cache_ensure --link "{old}" build')).stdout.strip()
        self.assertTrue(old.is_symlink())
        self.assertEqual(os.readlink(old), entry)

    def test_verify_and_prune_respect_use(self):
        entry = Path(self.bash(self.BUILDER).stdout.strip())
        self.assertEqual(self.tool("verify").returncode, 0)
        (entry / "payload").write_text("changed\n")
        verify = self.tool("verify")
        self.assertEqual(verify.returncode, 1)
        self.assertIn("MODIFIED", verify.stdout)
        (entry / "payload").write_text("payload\n")

        prune = self.tool("prune", "--keep", "0")
        self.assertIn("used by", prune.stdout)
        self.assertTrue(entry.exists(), "the worktree still builds against it")
        ref = self.checkout / "build/.prereq-refs/linux-mpv"
        self.assertEqual(ref.read_text().strip(), entry.name)
        ref.write_text("0" * 24 + "\n")
        self.tool("prune", "--keep", "0")
        self.assertFalse(entry.exists(), "no worktree uses it any more")


if __name__ == "__main__":
    unittest.main()
