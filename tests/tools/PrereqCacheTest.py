#!/usr/bin/env python3
"""Check the shared prerequisite store against a disposable checkout: keys
follow their inputs and nothing else, overrides keep a build private,
concurrent misses build once, and nothing unfinished or in use is ever
published or pruned."""

import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
LIBRARY = "tools/lib/prereq-cache.sh"
OLD = 946684800  # 2000-01-01: an entry's files keep the mtimes of the tree that built it

# What each platform's prerequisite builds run, and the variables in them that
# leave the output alone. Every other variable they read must be an override,
# a keyed store path or a search path in tools/lib/prereq_cache.py.
COMMON_SCRIPTS = ("tools/lib/build-common.sh", "tools/lib/manifest-sources.sh", LIBRARY)
SCRIPTS = {
    "linux": ("tools/native-mpv.sh",),
    "webos": tuple(f"tools/webos-native/{name}" for name in (
        "build-webos.sh", "build-third-party.sh", "build-qt6.sh", "build-qcoro.sh", "build-ffmpeg.sh",
        "build-curl.sh", "restore-toolchain.sh", "pkg-config-webos.sh", "nixos-sdk-compat.sh",
        "qt6-webos-toolchain.cmake")),
    "android": ("tools/android/build-dependencies.sh", "tools/android/build-qt6.sh", "tools/android/build-apks.sh"),
}
HARMLESS = {
    # Scheduling, caches, downloads, the patch tool, and the app's own configure.
    "all": {"CI", "JOBS", "XDG_CACHE_HOME", "SPOOL_SHELL", "MANIFEST_PYTHON", "MANIFEST_PATCH",
            "CCACHE_COMPRESS", "CCACHE_DIR", "CCACHE_NOHASHDIR", "CCACHE_SLOPPINESS",
            "SPOOL_DOWNLOAD_ATTEMPTS", "SPOOL_DOWNLOAD_DIR", "SPOOL_DOWNLOAD_RETRY_DELAY",
            "SPOOL_BUILD_LOGICAL_CPUS", "SPOOL_BUILD_MAX_JOBS", "SPOOL_BUILD_MEMORY_LIMIT_MIB",
            "SPOOL_BUILD_MEMORY_PER_JOB_MIB", "SPOOL_BUILD_MEMORY_RESERVE_MIB", "SPOOL_BUILD_MIN_JOBS",
            "SPOOL_BUILD_PHYSICAL_CPUS", "SPOOL_CMAKE_EXTRA_ARGS", "SPOOL_QT_CMAKE_DIR", "SOURCE_DATE_EPOCH",
            # Keyed through the Nix shell identity, or the component's name.
            "NIX_CC", "NIX_LDFLAGS", "ANDROID_API", "ANDROID_ABI"},
    # build-common.sh serves every platform; some of what it reads belongs to another.
    "linux": {"WEBOS_PGO_MODE", "WEBOS_TUNE_CFLAGS"},
    "webos": {"MPV_NATIVE_MANIFEST", "FFMPEG_BUILD_DIR", "QCORO_BUILD_DIR", "QCORO_BUILD_FRESH", "QCORO_BUILD_MEMORY_PER_JOB_MIB",
              "QCORO_BUILD_MEMORY_RESERVE_MIB", "QT_BUILD_CLEAN_POISONED", "QT_BUILD_FORCE",
              "QT_BUILD_FORCE_MODULES", "QT_BUILD_FRESH", "QT_BUILD_MEMORY_PER_JOB_MIB",
              "QT_BUILD_MEMORY_RESERVE_MIB", "QT_BUILD_PRUNE_COMPLETED", "QT_TARGET_BUILD_WITH_PCH",
              "STREAMING_BUILD_DIR", "SPOOL_WEBOS_DEPENDENCIES_READY", "WEBOS_BUILD_MEMORY_PER_JOB_MIB",
              "WEBOS_BUILD_MEMORY_RESERVE_MIB", "WEBOS_NATIVE_BUILD_ROOT"},
    "android": {"ANDROID_BUILD_JOBS", "ANDROID_DEPS_MEMORY_PER_JOB_MIB", "ANDROID_DEPS_MEMORY_RESERVE_MIB",
                "QT_ANDROID_FORCE_MODULES", "QT_ANDROID_MEMORY_PER_JOB_MIB", "QT_ANDROID_MEMORY_RESERVE_MIB",
                "SPOOL_ANDROID_BUILD_TESTS", "WEBOS_PGO_MODE", "WEBOS_TUNE_CFLAGS", "MPV_NATIVE_MANIFEST"},
}


def git(cwd, *args):
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *args], cwd=cwd, check=True,
                   capture_output=True)


def load_store_module():
    spec = importlib.util.spec_from_file_location("prereq_cache", ROOT / "tools/lib/prereq_cache.py")
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class PrereqCacheTest(unittest.TestCase):
    BUILDER = '''
build() { echo built >>"$COUNT"; echo payload >"$1/payload"; }
prereq_cache_locate linux-mpv
prereq_cache_ensure build
echo "$PREREQ_DIR"
'''

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="spool prereq ")
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name).resolve()
        self.checkout = self.base / "checkout"
        self.store = self.base / "store"
        shutil.copytree(ROOT / "tools", self.checkout / "tools", ignore=shutil.ignore_patterns("__pycache__"))
        self.mpv = self.checkout / "mpv"
        self.mpv.mkdir()
        (self.mpv / "meson.build").write_text("project('mpv')\n")
        git(self.mpv, "init", "-q")
        git(self.mpv, "add", ".")
        git(self.mpv, "commit", "-qm", "one")
        self.env = self.shell_env(self.checkout)

    def shell_env(self, checkout, seed="aaaa"):
        # Only what a Nix shell would set; nothing from the caller's host. The
        # children get no stdin: bash at SHLVL 1 with a socket there would act
        # as an ssh login and source the system profile.
        return {
            "PATH": os.environ["PATH"],
            "HOME": str(self.base),
            "SPOOL_PREREQ_CACHE": str(self.store),
            "NIX_CC": "/nix/store/00000000000000000000000000000000-cc",
            "nativeBuildInputs": "/nix/store/11111111111111111111111111111111-meson",
            "shellHook": "export A=1",
            "NIX_CFLAGS_COMPILE": f"-frandom-seed={seed} -isystem /nix/store/33333333333333333333333333333333-x/include",
            "NIX_LDFLAGS": f"-rpath {checkout}/outputs/out/lib -L/nix/store/33333333333333333333333333333333-x/lib",
            "COUNT": str(self.base / "count"),
        }

    def script(self, body, checkout=None):
        return f'set -euo pipefail; source "{(checkout or self.checkout) / LIBRARY}"\n{body}'

    def bash(self, body, env=None, check=True, checkout=None):
        result = subprocess.run(["bash", "-c", self.script(body, checkout)], env=env or self.env,
                                cwd=checkout or self.checkout, text=True, capture_output=True, timeout=60,
                                stdin=subprocess.DEVNULL)
        if check:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

    def key(self, env=None, component="linux-mpv", checkout=None):
        result = self.bash(f'prereq_cache_locate {component} && echo "$PREREQ_KEY"', env=env, check=False,
                           checkout=checkout)
        return result.stdout.strip() if result.returncode == 0 else None

    def tool(self, *args, env=None):
        return subprocess.run(["python3", str(self.checkout / "tools/lib/prereq_cache.py"), *args],
                              env=env or self.env, text=True, capture_output=True, timeout=60,
                              stdin=subprocess.DEVNULL)

    def builds(self):
        path = Path(self.env["COUNT"])
        return len(path.read_text().splitlines()) if path.exists() else 0

    def commit_mpv(self, version):
        (self.mpv / "meson.build").write_text(f"project('mpv', version: '{version}')\n")
        git(self.mpv, "commit", "-qam", version)

    def test_native_mpv_revision_is_checked_again_after_checkout_changes(self):
        library = self.base / "libmpv.so"
        head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=self.mpv, text=True).strip()
        library.write_bytes(b"\0mpv v0.1-dev-g" + head[:9].encode() + b"\0")
        configure = self.base / "configure.cmake"
        check = self.base / "check.cmake"
        configure.write_text(f"""
            find_package(Git REQUIRED)
            set(MPV_ACTIVE_SOURCE_DIR "{self.mpv}")
            set(pkgcfg_lib_MPV_mpv "{library}")
            configure_file("{ROOT}/cmake/CheckMpvRevision.cmake.in" "{check}" @ONLY)
        """)
        subprocess.run(["cmake", "-P", configure], check=True)
        subprocess.run(["cmake", "-P", check], check=True)
        self.commit_mpv("two")
        for contents in (library.read_bytes(), b"mpv v0.1-UNKNOWN"):
            library.write_bytes(contents)
            result = subprocess.run(["cmake", "-P", check], capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("libmpv revision mismatch", result.stderr)

    def test_inputs_decide_the_key(self):
        first = self.key() or ""
        self.assertRegex(first, r"^[0-9a-f]{24}$")
        self.assertEqual(self.key(), first)
        for name, value in (("NIX_CC", "/nix/store/22222222222222222222222222222222-cc"),
                            ("shellHook", "export A=2"),
                            ("NIX_CFLAGS_COMPILE", "-frandom-seed=aaaa -O3")):
            self.assertNotEqual(self.key(self.env | {name: value}), first, name)
        manifest = self.checkout / "tools/manifests/mpv-native.json"
        manifest.write_text(manifest.read_text().replace('"libmpv=true"', '"libmpv=true", "x=y"'))
        self.assertNotEqual(self.key(), first)

    def test_every_worktree_computes_the_same_key(self):
        other = self.base / "elsewhere/deeper/checkout"
        shutil.copytree(self.checkout, other, symlinks=True)
        # nix develop roots $out, and so -frandom-seed and an -rpath, in the worktree.
        self.assertEqual(self.key(self.shell_env(other, seed="bbbb"), checkout=other), self.key())

    def test_mpv_commit_and_local_edits(self):
        first = self.key()
        (self.mpv / "meson.build").write_text("project('mpv', version: '2')\n")
        self.assertIsNone(self.key(), "an edited mpv must not be keyed as its commit")
        git(self.mpv, "commit", "-qam", "two")
        second = self.key()
        self.assertIsNotNone(second)
        self.assertNotEqual(second, first)
        (self.mpv / "subprojects/libplacebo").mkdir(parents=True)
        (self.mpv / "subprojects/libplacebo/meson.build").write_text("project('libplacebo')\n")
        self.assertIsNone(self.key(), "a meson fallback subproject is not part of the commit")

    def test_store_off(self):
        self.assertIsNone(self.key(self.env | {"SPOOL_PREREQ_CACHE": "0"}))
        env = dict(self.env, CI="true")
        del env["SPOOL_PREREQ_CACHE"]
        self.assertIsNone(self.key(env))

    def test_every_build_override_is_classified(self):
        store = load_store_module()
        pattern = re.compile(r"\$\{([A-Z][A-Z0-9_]*)(?::?[-=?+])|\$ENV\{([A-Z][A-Z0-9_]*)\}")
        for platform, scripts in SCRIPTS.items():
            known = (set(store.OVERRIDES[platform]) | set(store.STORE_PATHS[platform]) | set(store.SEARCH_PATHS)
                     | HARMLESS["all"] | HARMLESS.get(platform, set()))
            read = set()
            for script in COMMON_SCRIPTS + scripts:
                for match in pattern.finditer((ROOT / script).read_text()):
                    read.add(match.group(1) or match.group(2))
            self.assertEqual(read - known, set(),
                             f"{platform}: classify these in OVERRIDES (tools/lib/prereq_cache.py) or HARMLESS")

    def test_overrides_keep_the_build_private(self):
        sdk = self.checkout / "build/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot"
        mpv_pc = self.checkout / "build/linux-release/mpv-prefix/lib/pkgconfig"
        for component, unset_ok, override in (
                ("linux-mpv", {"MPV_SRC": str(self.mpv), "PKG_CONFIG_PATH": f"{mpv_pc}:/nix/store/4-x/lib"},
                 {"CFLAGS": "-fsanitize=address"}),
                ("linux-mpv", {}, {"PKG_CONFIG_PATH": "/opt/asan/lib/pkgconfig"}),
                ("webos-deps", {"WEBOS_SDK_ROOT": str(sdk)}, {"WEBOS_PGO_MODE": "generate"}),
                ("webos-deps", {}, {"FFMPEG_URL": "https://example.invalid/ffmpeg.tar.xz"}),
                ("webos-deps", {}, {"WEBOS_SDK_ROOT": "/opt/other-sdk"}),
                ("android-qt-x86_64", {"ANDROID_NDK_ROOT": "/nix/store/5-ndk"}, {"ANDROID_DEPS_PREFIX": "/opt/deps"}),
                ("android-deps-x86_64", {}, {"ANDROID_NDK_ROOT": "/opt/ndk"})):
            with self.subTest(component=component, override=override):
                self.assertIsNotNone(self.key(self.env | unset_ok, component), unset_ok)
                self.assertIsNone(self.key(self.env | unset_ok | override, component))

    def test_every_component_has_inputs(self):
        for name in load_store_module().COMPONENTS:
            with self.subTest(component=name):
                result = self.tool("inputs", name)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("entry", json.loads(result.stdout))

    def test_qcoro_follows_the_store_qt(self):
        qcoro = "android-qcoro-x86_64"
        self.assertIsNone(self.key(component=qcoro), "QCoro built against a Qt that is not the store's")
        self.bash('''
build() { echo qt >"$1/qt"; }
prereq_cache_locate android-qt-x86_64
prereq_cache_ensure --in-place build
''')
        self.assertIsNotNone(self.key(component=qcoro))
        self.assertIsNone(self.key(self.env | {"QT_ANDROID_PREFIX": "/opt/qt"}, qcoro))

    def test_concurrent_misses_build_once(self):
        go = self.base / "go"
        env = self.env | {"GO": str(go)}
        builder = self.BUILDER.replace('echo built >>"$COUNT";',
                                       'echo built >>"$COUNT"; until [[ -e "$GO" ]]; do sleep 0.05; done;')
        logs = [self.base / f"run{index}.err" for index in range(3)]
        runs = [subprocess.Popen(["bash", "-c", self.script(builder)], env=env, cwd=self.checkout, text=True,
                                 stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=log.open("w"))
                for log in logs]
        # The builder holds until both other runs report that they wait. One that comes after the build began
        # waits at its first look already, and says so in other words.
        deadline = time.monotonic() + 60
        while sum("prereq-cache: waiting for" in log.read_text() for log in logs) < 2:
            self.assertLess(time.monotonic(), deadline, [log.read_text() for log in logs])
            time.sleep(0.05)
        go.touch()
        outputs = [run.communicate(timeout=60)[0] for run in runs]
        for run, log in zip(runs, logs):
            self.assertEqual(run.returncode, 0, log.read_text())
        entries = {out.strip() for out in outputs}
        self.assertEqual(len(entries), 1)
        entry = Path(entries.pop())
        self.assertEqual(self.builds(), 1)
        self.assertEqual((entry / "payload").read_text(), "payload\n")
        marker = json.loads((entry / ".spool-prereq.json").read_text())
        self.assertEqual(marker["key"], entry.name)
        self.assertEqual(marker["contents"]["files"], 1)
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

    def test_inputs_that_change_during_the_build_publish_nothing(self):
        manifest = self.checkout / "tools/manifests/mpv-native.json"
        result = self.bash(f'''
build() {{ echo payload >"$1/payload"; sed -i 's/"libmpv=true"/"libmpv=true", "x=y"/' "{manifest}"; }}
prereq_cache_locate linux-mpv
prereq_cache_ensure build
''', check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("inputs changed during its build", result.stderr)
        self.assertFalse(list((self.store / "linux/mpv").glob("[0-9a-f]*[0-9a-f]")))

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

    def sync_prefix(self, prefix, files):
        """Publish files as a new linux-mpv entry, stamped with old mtimes as
        meson install leaves them, and sync prefix to it."""
        writes = "\n".join(f'mkdir -p "$1/{Path(name).parent}"; printf %s {json.dumps(text)} >"$1/{name}"'
                           for name, text in files.items())
        return Path(self.bash(f'''
build() {{
{writes}
  find "$1" -exec touch -h -d @{OLD} {{}} +
}}
prereq_cache_locate linux-mpv
prereq_cache_ensure --sync "{prefix}" build
echo "$PREREQ_DIR"
''').stdout.strip())

    def test_sync_shows_changed_headers_to_the_build(self):
        prefix = self.checkout / "build/linux-release/mpv-prefix"
        prefix.parent.mkdir(parents=True)
        prefix.symlink_to(self.base)  # the layout earlier builds left
        first = self.sync_prefix(prefix, {"include/mpv/render.h": "one", "include/mpv/client.h": "same",
                                          "lib/gone.so": "x"})
        self.assertFalse(prefix.is_symlink())
        self.assertEqual((prefix / "include/mpv/render.h").read_text(), "one")
        # An object compiled against the first entry after it was synced.
        ninja = shutil.which("ninja")
        built = self.base / "render.o"
        escaped = [str(path).replace("$", "$$").replace(" ", "$ ").replace(":", "$:")
                   for path in (built, prefix / "include/mpv/render.h", prefix / "include/mpv/client.h")]
        (self.base / "build.ninja").write_text(
            f"rule cc\n  command = touch $out\nbuild {escaped[0]}: cc {escaped[1]} {escaped[2]}\n")
        time.sleep(0.05)
        if ninja:
            subprocess.run([ninja, "-C", str(self.base)], capture_output=True, check=True)
        else:
            built.write_text("object")
        time.sleep(0.05)
        client_mtime = (prefix / "include/mpv/client.h").stat().st_mtime

        self.commit_mpv("2")
        second = self.sync_prefix(prefix, {"include/mpv/render.h": "two", "include/mpv/client.h": "same"})
        self.assertNotEqual(second, first)
        self.assertEqual((prefix / "include/mpv/render.h").read_text(), "two")
        self.assertGreater((prefix / "include/mpv/render.h").stat().st_mtime, built.stat().st_mtime,
                           "a changed header must look newer than what was built against the old one")
        self.assertEqual((prefix / "include/mpv/client.h").stat().st_mtime, client_mtime,
                         "an unchanged header keeps its mtime, so nothing rebuilds for it")
        self.assertFalse((prefix / "lib/gone.so").exists())
        self.assertFalse((prefix / ".spool-prereq.json").exists())
        if ninja:
            plan = subprocess.run([ninja, "-n", "-C", str(self.base)], capture_output=True, text=True,
                                  check=True).stdout
            self.assertNotIn("no work to do", plan)

    def test_concurrent_uses_in_one_worktree(self):
        prefix = self.checkout / "build/linux-release/mpv-prefix"
        entry = self.sync_prefix(prefix, {"lib/libmpv.so": "lib", "include/mpv/client.h": "h"})
        command = ["python3", str(self.checkout / "tools/lib/prereq_cache.py"), "use", str(entry),
                   str(self.checkout), "--sync", str(prefix)]
        runs = [subprocess.Popen(command, env=self.env, stdin=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
                for _ in range(24)]
        failures = [err for run in runs if (err := run.communicate(timeout=60)[1]) or run.returncode]
        self.assertEqual(failures, [])
        self.assertEqual((self.checkout / "build/.prereq-refs/linux-mpv").read_text().strip(), entry.name)

    def test_unusable_store_falls_back_to_the_worktree(self):
        self.store.mkdir(mode=0o755)
        if os.getuid() != 0:
            self.store.chmod(0o555)
            self.assertIsNone(self.key(), "a store this user cannot write")
        self.store.chmod(0o775)
        self.assertIsNone(self.key(), "a store others can write could hold planted entries")
        self.store.chmod(0o755)
        self.assertIsNotNone(self.key())

    def test_publishing_prunes_older_unused_entries(self):
        entries = []
        for version in ("2", "3", "4"):
            self.commit_mpv(version)
            entries.append(Path(self.bash(self.BUILDER).stdout.strip()))
            time.sleep(0.05)
        self.assertFalse(entries[0].exists(), "older than the newest two, and no worktree uses it")
        self.assertTrue(entries[1].exists() and entries[2].exists())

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
        self.assertNotEqual(self.tool("prune", "--keep", "-1").returncode, 0)


if __name__ == "__main__":
    unittest.main()
