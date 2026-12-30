#!/usr/bin/env python3
"""Offline release checks against local Git trees and synthetic source archives."""

import hashlib
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]


class ReleaseHelpersTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="spool release ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        # Ignore machine-wide Git hooks/signing/config and inherited repository selectors.
        self.env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
        self.env |= {"GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": os.devnull,
                     "GIT_AUTHOR_NAME": "Tool Test", "GIT_AUTHOR_EMAIL": "test@example.invalid",
                     "GIT_COMMITTER_NAME": "Tool Test", "GIT_COMMITTER_EMAIL": "test@example.invalid"}

    def write(self, relative, text):
        target = self.root / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")
        return target

    def copy(self, relative):
        target = self.write(relative, (ROOT / relative).read_text(encoding="utf-8"))
        return target

    def run_command(self, command, *, cwd=None):
        return subprocess.run(list(map(str, command)), cwd=cwd or self.root, env=self.env,
                              text=True, capture_output=True, timeout=20)

    def assert_ok(self, result):
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def git(self, *args, cwd=None):
        result = self.run_command(["git", "-c", "core.hooksPath=/dev/null", *args], cwd=cwd)
        self.assert_ok(result)
        return result.stdout.strip()

    def test_macos_timestamp_retry(self):
        target = self.write("release image.dmg", "")
        self.env.update(PATH=f"{self.root}:{self.env['PATH']}", MACOS_CERTIFICATE_P12="Zg==",
                        MACOS_CERTIFICATE_PASSWORD="dummy", MACOS_SIGNING_IDENTITY="dummy")
        self.write("security", "#!/bin/sh\nexit 0\n").chmod(0o755)
        self.write("openssl", "#!/bin/sh\necho dummy\n").chmod(0o755)
        self.write("sleep", '#!/bin/sh\necho "$1" >> pauses\n').chmod(0o755)
        self.write("codesign", """#!/usr/bin/env bash
if [[ $1 == --verify ]]; then
  echo verify >> calls
  exit 0
fi
[[ $1 == --force && ${!#} == "release image.dmg" ]] || exit 2
echo sign >> calls
echo "$MACOS_SIGNING_IDENTITY" >&2
echo "${!#}: replacing existing signature" >&2
if (( $(wc -l < calls) <= FAILURES )); then
  echo "${!#}: $ERROR" >&2
  exit 7
fi
""").chmod(0o755)
        missing = "A timestamp was expected but was not found."
        for error, failures, pauses, status in [
            (missing, 1, ["5"], 0),
            (missing + "\nIn subcomponent: nested.bundle", 1, ["5"], 0),
            ("The timestamp service is not available.", 1, ["5"], 0),
            (missing, 5, ["5", "10", "15", "20"], 7),
            ("invalid certificate", 1, [], 7),
            ("damaged file", 1, [], 7),
        ]:
            with self.subTest(error=error, failures=failures):
                calls = self.write("calls", "")
                delays = self.write("pauses", "")
                self.env.update(ERROR=error, FAILURES=str(failures))
                result = self.run_command(["bash", ROOT / "tools/sign-macos.sh", target.name])
                self.assertEqual(result.returncode, status)
                self.assertNotIn("dummy", result.stdout + result.stderr)
                self.assertEqual(result.stderr.count(error), failures)
                self.assertEqual(result.stderr.count("<identity>"), len(pauses) + 1)
                self.assertEqual(delays.read_text().splitlines(), pauses)
                self.assertEqual(calls.read_text().splitlines(),
                                 ["sign"] * (len(pauses) + 1) + (["verify"] if not status else []))

    def test_release_notes(self):
        command = ["bash", ROOT / "tools/release-notes.sh", "v0.1.2"]
        generated = self.write("generated-notes.md", "Pull requests\n")
        update = self.root / "update-notes.md"
        result = self.run_command(command + [generated, update])
        self.assert_ok(result)
        self.assertEqual(result.stdout, generated.read_text())
        self.assertEqual(update.read_text(), result.stdout)

        notes = self.write("docs/release-notes/v0.1.2.md", "# Spool\n\nTo be written\n")
        self.assertNotEqual(self.run_command(command).returncode, 0)
        notes.write_text("# Spool\n\n## Playback\n\nBetter subtitles.")
        self.assert_ok(self.run_command(command))
        result = self.run_command(command + [generated, update])
        self.assert_ok(result)
        self.assertEqual(update.read_text(), notes.read_text())
        self.assertTrue(result.stdout.startswith(notes.read_text() + "\n\n<details>"))
        self.assertIn("\n\nPull requests\n", result.stdout)
        self.assertTrue(result.stdout.rstrip().endswith("</details>"))

    def test_website_push_retries_only_network_errors_once(self):
        git = runpy.run_path(str(ROOT / "tools/publish-website-metadata.py"))["git"]
        for error, attempts in [(b"Connection reset by peer", 2), (b"Permission denied", 1),
                                (b"[rejected] non-fast-forward", 1)]:
            with self.subTest(error=error), patch("subprocess.run") as run, patch("time.sleep"):
                run.return_value = subprocess.CompletedProcess([], 1, b"", error)
                with self.assertRaisesRegex(ValueError, "private output withheld"):
                    git(self.root, self.env, "push", "origin", "HEAD")
                self.assertEqual(run.call_count, attempts)

    def version_tree(self):
        self.copy("tools/check-version-sync.sh")
        self.write("VERSION", "0.1.2\n")
        self.write("packaging/aur/PKGBUILD", "pkgver=0.1.2\n")
        self.write("packaging/aur/.SRCINFO", "\tpkgver = 0.1.2\n\tprovides = spool=0.1.2\n"
                   "\tsource = https://example.invalid/download/v0.1.2/Spool-0.1.2-linux-x86_64.tar.zst\n")
        self.write("app/com.sachk.spool.metainfo.xml", '<releases><release version="0.1.2"/>\n'
                   '<release version="0.1.1"/></releases>\n')

    def version_check(self, *args):
        return self.run_command(["bash", self.root / "tools/check-version-sync.sh", *args])

    def package_dmg(self, scenario):
        self.copy("tools/package-macos-dmg.sh")
        self.copy("tools/lib/build-common.sh")
        self.write("VERSION", "0.1.2\n")
        app = self.root / "Spool.app"
        app.mkdir()
        self.dmg = self.root / "dist/Spool-0.1.2-macOS-arm64.dmg"
        self.env.update(SPOOL_SHELL="1", APP_BUNDLE=str(app), APP_ARCH="arm64",
                        ARTIFACT_DIR=str(self.dmg.parent), DMG_SCENARIO=scenario,
                        PATH=str(self.root / "bin") + os.pathsep + self.env["PATH"])
        self.write("bin/create-dmg", """#!/usr/bin/env bash
set -eu
dmg="${@: -2:1}"
echo create >> calls
case "$DMG_SCENARIO" in
  busy-then-success|detach-then-success)
    if [[ -f scratch ]]; then
      [[ ! -e "$(cat scratch)" && ! -e mounted ]] || exit 99
      touch "$dmg"
      exit 0
    fi
    ;;
  unrelated)
    echo 'hdiutil: create failed - Permission denied' >&2
    exit 7
    ;;
  verifies)
    touch "$dmg"
    echo 'hdiutil: detach failed - Resource busy' >&2
    exit 16
    ;;
  invalid)
    echo incomplete > "$dmg"
    echo 'hdiutil: detach failed - Resource busy' >&2
    exit 16
    ;;
esac
image="${dmg%/*}/rw.$$.${dmg##*/}"
printf '%s\\n' "$image" > scratch
touch "$image" mounted
if [[ "$DMG_SCENARIO" == detach-then-success ]]; then
  echo 'hdiutil: detach failed - Resource busy' >&2
else
  echo 'hdiutil: create failed - Resource busy' >&2
fi
exit 1
""").chmod(0o755)
        self.write("bin/hdiutil", """#!/usr/bin/env bash
set -eu
case "$1" in
  info)
    printf 'image-path      : %s\\n/dev/disk42\\tGUID_partition_scheme\\n' "$(cat scratch)"
    printf '/dev/disk42s1\\tApple_HFS\\t/Volumes/Spool\\n'
    printf 'image-path      : /unrelated/Spool.dmg\\n/dev/disk43\\tGUID_partition_scheme\\n'
    ;;
  detach)
    printf 'detach %s %s\\n' "$2" "$3" >> calls
    [[ "$2" == /dev/disk42 && "$3" == -force ]] || exit 99
    rm mounted
    ;;
  verify)
    [[ -f "$2" && ! -s "$2" ]]
    ;;
  *) exit 99 ;;
esac
""").chmod(0o755)
        self.write("bin/sleep", "#!/usr/bin/env bash\nprintf 'sleep %s\\n' \"$1\" >> calls\n").chmod(0o755)
        result = self.run_command(["bash", self.root / "tools/package-macos-dmg.sh"])
        return result, (self.root / "calls").read_text().splitlines()

    def test_dmg_retries_busy_creation_after_cleaning_up(self):
        result, calls = self.package_dmg("busy-then-success")
        self.assert_ok(result)
        self.assertEqual(calls, ["create", "detach /dev/disk42 -force", "sleep 2", "create"])
        self.assertIn("attempt 2/3", result.stderr)
        self.assertTrue(self.dmg.is_file())

    def test_dmg_retries_busy_detach_when_image_is_missing(self):
        result, calls = self.package_dmg("detach-then-success")
        self.assert_ok(result)
        self.assertEqual(calls, ["create", "detach /dev/disk42 -force", "sleep 2", "create"])

    def test_dmg_gives_up_after_three_busy_attempts(self):
        result, calls = self.package_dmg("always-busy")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(calls, ["create", "detach /dev/disk42 -force", "sleep 2",
                                 "create", "detach /dev/disk42 -force", "sleep 4", "create"])
        self.assertIn("produced no valid image", result.stderr)
        self.assertFalse(self.dmg.exists())

    def test_dmg_fails_immediately_for_other_errors(self):
        result, calls = self.package_dmg("unrelated")
        self.assertEqual(result.returncode, 7)
        self.assertEqual(calls, ["create"])
        self.assertIn("Permission denied", result.stderr)

    def test_dmg_keeps_verifiable_image_after_nonzero_exit(self):
        result, calls = self.package_dmg("verifies")
        self.assert_ok(result)
        self.assertEqual(calls, ["create"])
        self.assertIn("the image verifies", result.stderr)
        self.assertTrue(self.dmg.is_file())

    def test_dmg_fails_immediately_after_busy_detach_with_invalid_image(self):
        result, calls = self.package_dmg("invalid")
        self.assertEqual(result.returncode, 16)
        self.assertEqual(calls, ["create"])
        self.assertIn("produced no valid image", result.stderr)

    AUR_SUM, AUR_BRANCH = "ab" * 32, "chore/aur-checksum-v0.1.2"

    def propose_aur_checksum(self, name, *, version="0.1.2", pull_request="", refused="refs/heads/master",
                             sums=f"{'cd' * 32}  Spool-0.1.2-macOS-arm64.dmg\n"
                                  f"{'ab' * 32} *Spool-0.1.2-linux-x86_64.tar.zst\n"):
        """Run the release job's script on a master checkout whose origin refuses master pushes like the ruleset."""
        work, origin = self.root / name / "work", self.root / name / "origin.git"
        self.write(f"{name}/work/VERSION", f"{version}\n")
        self.write(f"{name}/work/packaging/aur/PKGBUILD", f"pkgver={version}\nsha256sums=('SKIP')\n")
        # The real recipe update also regenerates .SRCINFO inside an Arch container.
        self.write(f"{name}/work/tools/update-aur-checksums.sh",
                   "sed -i \"s|^sha256sums=.*|sha256sums=('$1')|\" packaging/aur/PKGBUILD\n")
        self.write(f"{name}/work/tools/propose-aur-checksum.sh",
                   (ROOT / "tools/propose-aur-checksum.sh").read_text(encoding="utf-8"))
        self.git("init", "--quiet", "-b", "master", cwd=work)
        self.git("add", ".", cwd=work)
        self.git("commit", "--quiet", "-m", "fixture", cwd=work)
        self.git("clone", "--quiet", "--bare", work, origin)
        self.git("remote", "add", "origin", origin, cwd=work)
        self.write(f"{name}/origin.git/hooks/pre-receive", f"""#!/usr/bin/env bash
while read -r old new ref; do
  case "$ref" in {refused}) echo 'GH013: Changes must be made through the merge queue' >&2; exit 1 ;; esac
done
""").chmod(0o755)
        self.write("bin/gh", """#!/usr/bin/env bash
set -eu
case "$1 $2" in
  "pr list") printf '%s\\n' "$FAKE_PULL_REQUEST" ;;
  "release download")
    while (($#)); do [[ "$1" != --dir ]] || dir="$2"; shift; done
    printf '%s' "$FAKE_SUMS" > "$dir/SHA256SUMS.txt" ;;
  *) exit 99 ;;
esac
""").chmod(0o755)
        summary = self.root / name / "summary.md"
        self.env.update(PATH=str(self.root / "bin") + os.pathsep + os.environ["PATH"],
                        GITHUB_REPOSITORY="example/spool", GITHUB_STEP_SUMMARY=str(summary),
                        FAKE_PULL_REQUEST=pull_request, FAKE_SUMS=sums)
        master = self.git("rev-parse", "HEAD", cwd=work)

        def run():
            result = self.run_command(["bash", "tools/propose-aur-checksum.sh", "v0.1.2"], cwd=work)
            refs = dict(line.split()[::-1] for line in self.git(
                "for-each-ref", "--format=%(objectname) %(refname)", cwd=origin).splitlines())
            self.assertEqual(refs.pop("refs/heads/master"), master, "master moved")
            return result, summary.read_text() if summary.exists() else "", refs, origin
        return run

    def test_aur_checksum_goes_to_a_branch_a_person_opens_the_pull_request_for(self):
        run = self.propose_aur_checksum("proposal")
        result, summary, refs, origin = run()
        self.assert_ok(result)
        self.assertEqual(list(refs), [f"refs/heads/{self.AUR_BRANCH}"])
        self.assertIn(f"sha256sums=('{self.AUR_SUM}')",
                      self.git("show", f"{self.AUR_BRANCH}:packaging/aur/PKGBUILD", cwd=origin))
        opener = f"gh pr create --repo example/spool --base master --head {self.AUR_BRANCH} --fill"
        self.assertIn(self.AUR_SUM, summary)
        self.assertIn(opener, summary)
        # A re-run leaves the pushed branch alone and points at it again.
        again, summary, rerun_refs, _ = run()
        self.assert_ok(again)
        self.assertEqual(rerun_refs, refs)
        self.assertEqual(summary.count(opener), 2)

    def test_aur_checksum_proposal_stops_short_without_pushing(self):
        for name, fixture, code, summary_names in (
            ("already proposed", {"pull_request": "https://github.com/example/spool/pull/7"}, 0, None),
            ("master past the tag", {"version": "0.1.3"}, 0, None),
            ("checksum not published", {"sums": f"{self.AUR_SUM}  Spool-0.1.2-linux-x86_64.AppImage\n"}, 1, None),
            ("branch push refused", {"refused": "refs/heads/*"}, 1,
             f"bash tools/update-aur-checksums.sh {self.AUR_SUM}"),
        ):
            with self.subTest(name):
                result, summary, refs, _ = self.propose_aur_checksum(name.replace(" ", "-"), **fixture)()
                self.assertEqual(result.returncode, code, result.stdout + result.stderr)
                self.assertEqual(refs, {})
                if summary_names:
                    self.assertIn(summary_names, summary)
                else:
                    self.assertEqual(summary, "")

    def test_version_sync_accepts_history_and_checks_only_release_tags(self):
        self.version_tree()
        for args in ((), ("--tag", "refs/tags/v0.1.2"), ("--tag", "preview")):
            self.assert_ok(self.version_check(*args))
        result = self.version_check("--tag", "refs/tags/v0.1.3")
        self.assertEqual(result.returncode, 1)
        self.assertIn("tag v0.1.3 does not match VERSION", result.stderr)

    def test_version_sync_rejects_each_independently_stale_copy(self):
        for relative, original, stale in (
            ("VERSION", "0.1.2", "not-a-version"),
            ("packaging/aur/PKGBUILD", "pkgver=0.1.2", "pkgver=0.1.1"),
            ("packaging/aur/.SRCINFO", "pkgver = 0.1.2", "pkgver = 0.1.1"),
            ("packaging/aur/.SRCINFO", "provides = spool=0.1.2", "provides = spool=0.1.1"),
            ("packaging/aur/.SRCINFO", "/v0.1.2/", "/v0.1.1/"),
            ("packaging/aur/.SRCINFO", "Spool-0.1.2-", "Spool-0.1.1-"),
            ("app/com.sachk.spool.metainfo.xml", 'version="0.1.2"', 'version="0.1.1"'),
        ):
            with self.subTest(relative=relative, original=original):
                self.version_tree()
                path = self.root / relative
                path.write_text(path.read_text().replace(original, stale), encoding="utf-8")
                result = self.version_check()
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(relative, result.stderr)

    def test_version_sync_reads_index_and_requested_revision(self):
        self.version_tree()
        self.git("init", "--quiet")
        self.git("add", ".")
        self.git("commit", "--quiet", "-m", "fixture")
        revision = self.git("rev-parse", "HEAD")
        self.write("packaging/aur/PKGBUILD", "pkgver=0.0.0\n")
        self.assertEqual(self.version_check().returncode, 1)
        self.assert_ok(self.version_check("--staged"))
        self.git("add", "packaging/aur/PKGBUILD")
        self.assertEqual(self.version_check("--staged").returncode, 1)
        self.assert_ok(self.version_check("--rev", revision, "--tag", "v0.1.2"))

    def test_appinfo_preserves_metadata_and_rejects_invalid_version_before_writing(self):
        self.copy("tools/render-appinfo.py")
        template = self.write("appinfo.in", json.dumps({"id": "com.example.fixture", "version": "@VERSION@",
                                                       "title": "Fixture", "nested": {"value": True}}))
        version = self.write("VERSION", " 0.1.2\n")
        output = self.root / "nested/appinfo.json"
        command = [sys.executable, self.root / "tools/render-appinfo.py", template, version, output]
        self.assert_ok(self.run_command(command))
        self.assertEqual(json.loads(output.read_text()), {
            "id": "com.example.fixture", "version": "0.1.2", "title": "Fixture", "nested": {"value": True},
        })
        previous = output.read_bytes()
        for invalid in ("", "v0.1.2", "0.1", "0.1.2-beta", "0.1.2\n0.1.3"):
            with self.subTest(version=invalid):
                version.write_text(invalid, encoding="utf-8")
                result = self.run_command(command)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("invalid project version", result.stderr)
                self.assertEqual(output.read_bytes(), previous)

    @unittest.skipUnless(sys.platform.startswith("linux"), "source packager requires GNU tar")
    def test_source_package_contains_both_commits_and_is_reproducible(self):
        self.copy("tools/package-release-source.sh")
        self.copy("tools/lib/build-common.sh")
        self.write("VERSION", "0.1.2\n")
        self.write(".gitignore", "mpv/\noutput/\n")
        self.write("tracked.txt", "application source\n")
        self.write("mpv/player.c", "media source\n")
        self.git("init", "--quiet", cwd=self.root / "mpv")
        self.git("add", ".", cwd=self.root / "mpv")
        self.git("commit", "--quiet", "-m", "media fixture", cwd=self.root / "mpv")
        mpv_revision = self.git("rev-parse", "HEAD", cwd=self.root / "mpv")
        self.git("init", "--quiet")
        self.git("add", ".")
        self.git("commit", "--quiet", "-m", "app fixture")
        app_revision = self.git("rev-parse", "HEAD")
        self.write("untracked.txt", "do not publish\n")
        self.write("mpv/untracked.txt", "do not publish either\n")
        output = self.root / "output"
        command = ["bash", self.root / "tools/package-release-source.sh", output]
        self.assert_ok(self.run_command(command))
        package = output / "Spool-0.1.2-corresponding-source.tar.gz"
        first = package.read_bytes()
        self.assert_ok(self.run_command(command))
        self.assertEqual(package.read_bytes(), first)
        self.assertEqual(package.with_suffix(".gz.sha256").read_text().split()[0], hashlib.sha256(first).hexdigest())
        prefix = "Spool-0.1.2-source/"
        with tarfile.open(package) as archive:
            self.assertEqual(archive.extractfile(prefix + "tracked.txt").read(), b"application source\n")
            self.assertEqual(archive.extractfile(prefix + "mpv/player.c").read(), b"media source\n")
            self.assertEqual(archive.extractfile(prefix + "SOURCE-REVISIONS.txt").read().decode(),
                             f"spool {app_revision}\nmpv {mpv_revision}\nversion 0.1.2\n")
            self.assertFalse(any("untracked.txt" in name or "/.git/" in name for name in archive.getnames()))
            self.assertTrue(all(member.mtime == 0 and member.uid == 0 and member.gid == 0 for member in archive))

    def source_archive(self, entries):
        path = self.root / "source.tar"
        with tarfile.open(path, "w") as archive:
            for name, kind, target in entries:
                info = tarfile.TarInfo(name)
                info.type = kind
                info.linkname = target
                payload = b"source bytes" if kind == tarfile.REGTYPE else b""
                info.size = len(payload)
                archive.addfile(info, io.BytesIO(payload))
        return path

    def extract(self, entries, strip=1):
        return self.run_command([sys.executable, ROOT / "tools/windows/extract-archive.py",
                                 self.source_archive(entries), self.root / "extracted",
                                 "--strip-components", strip])

    def test_windows_extractor_strips_root_and_adjusts_hardlink_targets(self):
        result = self.extract([
            ("source", tarfile.DIRTYPE, ""), ("source/file.txt", tarfile.REGTYPE, ""),
            ("source/hard.txt", tarfile.LNKTYPE, "source/file.txt"),
            ("source/link.txt", tarfile.SYMTYPE, "file.txt"),
        ])
        self.assert_ok(result)
        for name in ("file.txt", "hard.txt", "link.txt"):
            self.assertEqual((self.root / "extracted" / name).read_bytes(), b"source bytes")
        self.assertFalse((self.root / "extracted/source").exists())

    def test_windows_extractor_rejects_traversal_and_escaping_links(self):
        for entry in (("source/../escaped", tarfile.REGTYPE, ""),
                      ("source/link", tarfile.SYMTYPE, "../../escaped"),
                      ("source/hard", tarfile.LNKTYPE, "source/../../escaped")):
            with self.subTest(entry=entry):
                result = self.extract([entry])
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("outside", result.stderr)
                self.assertFalse((self.root / "escaped").exists())

    def test_windows_extractor_rejects_negative_strip_count(self):
        result = self.extract([], strip=-1)
        self.assertEqual(result.returncode, 2)
        self.assertIn("must be nonnegative", result.stderr)
        self.assertFalse((self.root / "extracted").exists())


if __name__ == "__main__":
    unittest.main()
