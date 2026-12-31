#!/usr/bin/env python3
import json
import re
from pathlib import Path
import os
import runpy
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest

ROOT = Path(__file__).parents[2]
WORKFLOWS = ROOT / ".github/workflows"


def evaluate(expression, names, **functions):
    """Evaluate a GitHub expression over plain names (no `true` literals)."""
    for old, new in names.items():
        expression = expression.replace(old, new)
    expression = expression.replace("&&", " and ").replace("||", " or ")
    expression = re.sub(r"!(?!=)", " not ", expression)
    return eval(expression, {"__builtins__": {}}, functions)


def expressions(workflow, key):
    text = (WORKFLOWS / workflow).read_text()
    return re.findall(rf"^\s*{re.escape(key)}: \$\{{\{{ (.*?) \}}\}}$", text, re.MULTILINE)


CONCURRENCY_NAMES = {"github.event_name": "event", "github.workflow": "workflow", "github.ref": "ref",
                     "github.sha": "sha", "inputs.cache_only": "cache_only"}


def concurrency_group(workflow, event, ref, sha):
    group = re.search(r"^  group: (.*)$", (WORKFLOWS / workflow).read_text(), re.MULTILINE).group(1)
    values = {"event": event, "workflow": "build artifacts", "ref": ref, "sha": sha, "cache_only": False}
    return re.sub(r"\$\{\{ (.*?) \}\}", lambda match: str(evaluate(
        match.group(1), CONCURRENCY_NAMES, format=lambda template, *args: template.format(*args), **values)), group)


GITHUB_FUNCTIONS = {"contains": lambda values, value: value in values, "fromJSON": json.loads,
                    "format": lambda template, *args: template.format(*args)}


class MergeQueueVerdict(unittest.TestCase):
    """A queue run that failed only on infrastructure names the pull request and head safe to re-queue."""

    @classmethod
    def setUpClass(cls):
        cls.script = runpy.run_path(str(ROOT / "tools/ci/merge-queue-verdict.py"))

    HEAD, GROUP = "3524502dadfe7af58d050f823711590f06d9888c", "9a0bc83c1b880337bbb3c9a9239d1124ee9697ed"
    # Merge-queue run 48415131430 of pull request #78 on 2026-12-09.
    RUN = {"event": "merge_group", "head_sha": GROUP,
           "head_branch": "gh-readonly-queue/master/pr-78-3a05ddc0190aaa3e28056521a95bc84258b8127f"}
    ADDED, COMMIT = {"__typename": "AddedToMergeQueueEvent"}, {"__typename": "PullRequestCommit"}

    @staticmethod
    def removed(reason="failed_checks", oid=GROUP):
        return {"__typename": "RemovedFromMergeQueueEvent", "reason": reason, "beforeCommit": {"oid": oid}}

    def pull_request(self, *items, **change):
        return dict({"state": "OPEN", "isInMergeQueue": False, "headRefOid": self.HEAD,
                     "timelineItems": {"nodes": [self.COMMIT, *items]}}, **change)

    def test_the_queue_run_names_its_pull_request(self):
        number = self.script["pull_request_number"]
        self.assertEqual(number(self.RUN), 78)
        self.assertIsNone(number(dict(self.RUN, event="push")))
        for branch in ("master", "gh-readonly-queue/master/pr-78", "gh-readonly-queue/master/pr-x-" + self.GROUP):
            with self.subTest(branch=branch):
                self.assertIsNone(number(dict(self.RUN, head_branch=branch)))

    def test_safe_only_when_this_failure_removed_the_head_it_queued(self):
        decide = self.script["decide"]
        earlier = self.removed(oid="1debc7536d" + "0" * 30)
        # Recorded #78: queued by hand again after an earlier queue failure.
        for items in ((self.ADDED, self.removed()), (self.ADDED, earlier, self.ADDED, self.removed())):
            with self.subTest(items=items):
                self.assertEqual(decide(self.RUN, self.pull_request(*items)), (True, self.HEAD))
        refused = {
            "another run removed it": self.pull_request(self.ADDED, earlier),
            "removed by hand": self.pull_request(self.ADDED, self.removed("manual")),
            "merged": self.pull_request(self.ADDED, self.removed("merged")),
            "pushed since": self.pull_request(self.ADDED, self.removed(), self.COMMIT),
            "queued again since": self.pull_request(self.ADDED, self.removed(), self.ADDED),
            "pushed while queued": self.pull_request(self.ADDED, self.COMMIT, self.removed()),
            "force-pushed while queued": self.pull_request(self.ADDED, {"__typename": "HeadRefForcePushedEvent"},
                                                           self.removed()),
            "still queued": self.pull_request(self.ADDED, self.removed(), isInMergeQueue=True),
            "closed": self.pull_request(self.ADDED, self.removed(), state="CLOSED"),
            "no head": self.pull_request(self.ADDED, self.removed(), headRefOid=None),
        }
        for label, pull_request in refused.items():
            with self.subTest(label):
                safe, reason = decide(self.RUN, pull_request)
                self.assertFalse(safe, reason)

    def test_the_workflow_never_writes_to_pull_requests(self):
        # GITHUB_TOKEN queue entries get no merge_group run: re-queueing needs a person or an App token.
        text = (WORKFLOWS / "retry-infrastructure.yml").read_text()
        self.assertIn("  pull-requests: read\n", text)
        self.assertNotIn("enqueuePullRequest", text + (ROOT / "tools/ci/merge-queue-verdict.py").read_text())


class ArtifactAdmission(unittest.TestCase):
    def test_checked_in_toolchain_job_predicate(self):
        workflow = (Path(__file__).parents[2] / ".github/workflows/build-artifacts.yml").read_text()
        job = workflow.split("  toolchain:", 1)[1].split("    outputs:", 1)[0]
        expression = re.search(r"if: \$\{\{ (.*?) \}\}", job).group(1)
        for old, new in (("inputs.release", "release"), ("github.event_name", "event"),
                         ("github.ref_name", "ref"), ("true", "True"), ("||", " or "), ("&&", " and ")):
            expression = expression.replace(old, new)
        cases = [("push", "v0.10.2", True, True), ("pull_request", "topic", False, True),
                 ("push", "master", False, True), ("push", "release/0.10.2", False, True),
                 ("push", "topic", False, False), ("push", "v0.10.2", False, False),
                 ("workflow_dispatch", "topic", False, True), ("workflow_dispatch", "topic", True, True),
                 ("merge_group", "gh-readonly-queue/master/pr-7-a1", False, True)]
        for event, ref, release, expected in cases:
            with self.subTest(event=event, ref=ref, release=release):
                actual = eval(expression, {"__builtins__": {}},
                              {"event": event, "ref": ref, "release": release,
                               "startsWith": lambda value, prefix: value.startswith(prefix)})
                self.assertEqual(actual, expected)


class QueueCoverage(unittest.TestCase):
    SCRIPT = runpy.run_path(str(ROOT / "tools/ci/queue-coverage.py"))
    TEXT = (WORKFLOWS / "build-artifacts.yml").read_text()

    def test_only_an_ordinary_master_push_looks_up_queue_results(self):
        step = self.TEXT.split("id: queue\n", 1)[1]
        condition = re.search(r"if: \$\{\{ (.*?) \}\}", step).group(1)
        names = {"github.repository": "repo", "github.event_name": "event", "github.ref": "ref",
                 "inputs.release": "release", "inputs.cache_only": "warm", "vars.SPOOL_FULL_MASTER_CI": "full"}
        normal = dict(repo="spool-player/spool", event="push", ref="refs/heads/master",
                      release=False, warm=False, full="")
        self.assertTrue(evaluate(condition, names, **normal))
        for change in (dict(repo="fork/spool"), dict(ref="refs/heads/release/foo"), dict(ref="refs/tags/v1"),
                       dict(release=True), dict(warm=True), dict(full="true"), dict(event="merge_group"),
                       dict(event="workflow_dispatch"), dict(event="schedule"), dict(event="pull_request")):
            with self.subTest(change=change):
                self.assertFalse(evaluate(condition, names, **dict(normal, **change)))

    def test_only_complete_same_attempt_evidence_is_reused(self):
        run = dict(id=42, event="merge_group", head_sha="abc", head_branch="gh-readonly-queue/master/pr-1-abc",
                   status="completed", conclusion="success", run_attempt=2)
        jobs = [dict(name=name, conclusion="success", run_attempt=2, head_sha="abc",
                     steps=[dict(name=step, conclusion="success") for step in steps])
                for name, steps in self.SCRIPT["REQUIRED"].items()]

        def verify(runs, records=jobs, extra=0):
            def get(path):
                if path.startswith("workflows/build-artifacts.yml/runs?"):
                    self.assertIn("event=merge_group&head_sha=abc", path)
                    return dict(total_count=len(runs), workflow_runs=runs)
                self.assertTrue(path.startswith("runs/42/jobs?"))
                return dict(total_count=len(records) + extra, jobs=records)
            return self.SCRIPT["verified_run"]("abc", get)

        self.assertEqual(verify([run]), 42)
        self.assertEqual(verify([run], [job for job in jobs if not job["name"].startswith(
            ("macOS ", "iOS / ", "tvos / "))]), 42)
        for runs in ([], [run, run], [dict(run, head_sha="def")], [dict(run, event="push")],
                     [dict(run, head_branch="gh-readonly-queue/other/pr-1-abc")],
                     [dict(run, status="in_progress")], [dict(run, conclusion="failure")]):
            self.assertIsNone(verify(runs))
        self.assertIsNone(verify([run], extra=1))
        self.assertIsNone(verify([run], jobs + [jobs[0]]))
        for index, job in enumerate(jobs):
            others = jobs[:index] + jobs[index + 1:]
            self.assertIsNone(verify([run], others))
            for change in (dict(conclusion="skipped"), dict(head_sha="def"), dict(run_attempt=1),
                           dict(steps=[dict(step, conclusion="skipped") for step in job["steps"]])):
                self.assertIsNone(verify([run], others + [dict(job, **change)]))

    def test_lookup_failure_leaves_full_ci_enabled(self):
        result = subprocess.run([sys.executable, str(ROOT / "tools/ci/queue-coverage.py")],
                                env={"GITHUB_SHA": "abc", "PATH": ""}, check=True,
                                capture_output=True, text=True)
        self.assertIn("Running full CI", result.stdout)

    def test_evidence_step_names_track_the_workflows(self):
        for steps in self.SCRIPT["REQUIRED"].values():
            for step in steps:
                self.assertIn(f"- name: {step}\n", self.TEXT)

    def test_platform_selection(self):
        apple = {"ios", "tvos", "macos-dmg"}
        packages = {"linux-packages", "windows-x64", "webos-ipk", "android-apks", "android-universal-apk"}
        other = packages | {"linux-sanitizers"}
        all_jobs = apple | other
        names = {"github.event_name": "event", "inputs.cache_only": "warm", "inputs.release": "release",
                 "needs.toolchain.outputs.queue_passed": "passed",
                 "needs.toolchain.outputs.nightly_passed": "nightly"}
        for platform in ("linux", "windows", "android", "webos", "ios", "tvos", "macos"):
            names[f"inputs.build_{platform}"] = str(platform in {"ios", "tvos", "macos"})
        for job in all_jobs:
            body = self.TEXT.split(f"\n  {job}:\n", 1)[1]
            condition = re.search(r"^    if: \$\{\{ (.*?) \}\}", body, re.MULTILINE).group(1)
            for event, options, expected in (
                    ("pull_request", {}, other), ("merge_group", {}, other),
                    ("push", {}, other), ("push", dict(passed="true"), packages),
                    ("push", dict(release=True), all_jobs),
                    ("schedule", {}, apple | {"linux-sanitizers"}),
                    ("schedule", dict(nightly="true"), {"linux-sanitizers"}),
                    ("schedule", dict(warm=True), all_jobs - {"linux-sanitizers", "android-universal-apk"}),
                    ("workflow_dispatch", {}, apple)):
                with self.subTest(job=job, event=event, options=options):
                    values = dict(event=event, warm=False, release=False, passed="", nightly="")
                    self.assertEqual(evaluate(condition, names, **dict(values, **options)), job in expected)

    def test_only_a_successful_daily_run_of_this_commit_suppresses_the_next(self):
        self.assertIn("cron: '17 22 * * *'", self.TEXT)
        step = self.TEXT.split("id: nightly\n", 1)[1].split("\n      - ", 1)[0]
        self.assertIn("github.event_name == 'schedule' && !inputs.cache_only", step)
        self.assertIn('gh run list --workflow build-artifacts.yml --event schedule --branch master', step)
        self.assertIn('--commit "$GITHUB_SHA" --status success', step)
        self.assertIn("nightly_passed: ${{ steps.nightly.outputs.passed }}", self.TEXT)

    @unittest.skipIf(os.name == "nt", "runs the lookup step's bash")
    def test_a_failed_or_empty_daily_lookup_runs_the_apple_jobs(self):
        step = self.TEXT.split("id: nightly\n", 1)[1].split("\n      - ", 1)[0]
        script = textwrap.dedent(step.split("run: |\n", 1)[1].split("\n  lint:", 1)[0])
        for lookup, expected in (("echo 123", "passed=true"), ("true", ""), ("return 1", "")):
            with self.subTest(lookup=lookup), tempfile.NamedTemporaryFile() as output:
                subprocess.run(["bash", "-ec", f"gh() {{ {lookup}; }}\n{script}"], check=True,
                               env=dict(os.environ, GITHUB_SHA="abc", GITHUB_OUTPUT=output.name),
                               capture_output=True)
                self.assertEqual(output.read().decode().strip(), expected)


class AppleRunnerShare(unittest.TestCase):
    def test_every_apple_run_builds_both_macs_and_devices_and_simulators(self):
        text = (WORKFLOWS / "build-artifacts.yml").read_text()
        apple = text.split("\n  macos-dmg:", 1)[1].split("\n  webos-ipk:", 1)[0]
        self.assertIn("arch: [arm64, x86_64]", apple)
        self.assertNotIn("queue_passed", apple)
        self.assertIn("if: ${{ !inputs.cache_only }}\n        id: macos-tests", apple)
        for workflow, device, simulator in (("ios-review.yml", "iphoneos", "iphonesimulator"),
                                            ("tvos.yml", "appletvos", "appletvsimulator")):
            text = (WORKFLOWS / workflow).read_text()
            self.assertIn(f"sdk: [{device}, {simulator}]", text)
            self.assertNotIn("queue_passed", text)
            self.assertNotIn("\n  push:", text)
            self.assertEqual(text.count("continue-on-error: ${{ inputs.release == true && github.ref_type == 'tag' }}"), 2)

    def test_a_release_tag_requires_the_intel_mac_suite_to_pass(self):
        text = (ROOT / ".github/workflows/build-artifacts.yml").read_text()
        step = text.split("- name: Run macOS traditional and real GUI e2e tests", 1)[1].split("\n      - name:", 1)[0]
        line, = [row for row in step.splitlines() if "continue-on-error:" in row]
        expression = line.split("${{", 1)[1].rsplit("}}", 1)[0]
        names = {"inputs.release": "release", "github.ref_type": "reftype", "matrix.arch": "arch"}
        for arch, warns in (("arm64", True), ("x86_64", False)):
            with self.subTest(arch=arch):
                self.assertEqual(evaluate(expression, names, true=True, release=True, reftype="tag", arch=arch), warns)
        self.assertFalse(evaluate(expression, names, true=True, release=False, reftype="branch", arch="arm64"))

    def test_only_the_mac_matrix_retries_and_keeps_both_attempts(self):
        text = (WORKFLOWS / "build-artifacts.yml").read_text()
        step = text.split("- name: Run macOS traditional and real GUI e2e tests", 1)[1].split("\n      - name:", 1)[0]
        self.assertIn('--workers "$workers" --retry-once', step)
        self.assertEqual(text.count("--retry-once"), 1)
        self.assertIn("build/macos/app/*-results.json.*.log", text)
        self.assertIn("build/macos/app/Testing/Temporary/LastTest*.log", text)

    def test_daily_build_caches_are_available_to_tags_and_weekly_warmups(self):
        self.assertIn("cache_only: true", (WORKFLOWS / "warm-caches.yml").read_text())
        self.assertIn("release: true", (WORKFLOWS / "release.yml").read_text())
        for workflow, cache in (("build-artifacts.yml", "macos-build-cache"),
                                ("ios-review.yml", "ios-build-cache"), ("tvos.yml", "app")):
            text = (WORKFLOWS / workflow).read_text()
            restore = text.split(f"id: {cache}\n", 1)[1].split("\n      - ", 1)[0]
            self.assertNotIn("if:", restore)
            self.assertNotIn("github.ref", restore)
            self.assertIn(f"steps.{cache}.outputs.cache-primary-key", text)
            self.assertIn(f"steps.{cache}.outputs.cache-hit != 'true'", text)

    def test_only_master_writes_the_pinned_source_cache(self):
        for workflow in ("ios-review.yml", "tvos.yml"):
            text = (WORKFLOWS / workflow).read_text()
            save = text.split("- name: Save pinned source downloads", 1)[1]
            condition = re.search(r"if: \$\{\{ (.*?) \}\}", save).group(1)
            names = {"steps.pinned-sources.outputs.cache-hit": "hit", "github.ref": "ref",
                     "inputs.release": "release"}
            for ref, release, hit, expected in (("refs/heads/master", False, "false", True),
                                                ("refs/heads/master", False, "true", False),
                                                ("refs/heads/master", True, "false", False),
                                                ("refs/pull/7/merge", False, "false", False),
                                                ("refs/heads/topic", False, "false", False)):
                with self.subTest(workflow=workflow, ref=ref, release=release, hit=hit):
                    self.assertEqual(bool(evaluate(condition, names, ref=ref, release=release, hit=hit,
                                                   cancelled=lambda: False, hashFiles=lambda *_: "digest")),
                                     expected)


class CompilerCache(unittest.TestCase):
    def test_incremental_builds_refresh_the_checkout_after_restore(self):
        # Installed SDKs, downloads and compiler caches do not contain a
        # build tree for the checked-out sources. Review new paths here.
        dependencies = {
            "build/downloads/fetchcontent", "build/apple/qmlimportscanner/spool-qmlimportscanner",
            "${{ env.APPLE_BUILD }}/qt", "${{ env.APPLE_BUILD }}/prefix", "${{ env.APPLE_MPV_PREFIX }}",
            "build/android/deps/${{ matrix.abi }}", "build/android/qt",
            "build/windows-downloads", "build/windows-deps/mpv",
            "build/webos-sdk", "build/webos-thirdparty-build", "build/webos-qcoro", "build/third_party",
            "build/qt6-${{ needs.toolchain.outputs.qt_build_tag }}-host-install",
            "build/qt6-${{ needs.toolchain.outputs.qt_build_tag }}-target-static-install",
        }
        for workflow in WORKFLOWS.glob("*.yml"):
            steps = re.split(r"^      - ", workflow.read_text(), flags=re.MULTILINE)
            for index, step in enumerate(steps):
                if not re.search(r"uses: actions/cache(?:/restore)?@", step):
                    continue
                paths = re.search(r"^          path: (.*(?:\n            .*)*)", step, re.MULTILINE)
                self.assertIsNotNone(paths, workflow.name)
                for path in map(str.strip, paths[1].splitlines()):
                    if path.startswith(("build/", "mpv/", "${{ env.APPLE_")) and path not in dependencies:
                        with self.subTest(workflow=workflow.name, path=path):
                            self.assertTrue(steps[index + 1].startswith("run: bash tools/ci/refresh-checkout.sh\n"))

    def test_weekly_archives_only_saved_by_master_and_never_restored_for_release(self):
        text = (WORKFLOWS / "build-artifacts.yml").read_text()
        for label, step in (("Windows compiler cache", "sccache"), ("sanitizer build inputs", "sanitizer-cache")):
            restore, save = [text.split(f"- name: {action} {label}\n")[1].split("\n      - ", 1)[0]
                             for action in ("Restore", "Save")]
            self.assertIn("if: ${{ !inputs.release }}", restore)
            self.assertIn("needs.toolchain.outputs.compiler_week", restore)
            self.assertNotIn("github.sha", restore)
            self.assertIn(f"steps.{step}.outputs.cache-primary-key", save)
            condition = re.search(r"if: \$\{\{ (.*?) \}\}", save).group(1)
            names = {"github.ref": "ref", "github.event_name": "event", "inputs.release": "release",
                     "inputs.cache_only": "warm", f"steps.{step}.outputs.cache-hit": "hit"}
            base = dict(event="push", ref="refs/heads/master", warm=False, release=False, hit="false")
            for change, expected in (({}, True), (dict(event="schedule"), step == "sanitizer-cache"),
                                     (dict(event="pull_request"), False), (dict(event="merge_group"), False),
                                     (dict(event="workflow_dispatch"), step == "sanitizer-cache"),
                                     (dict(release=True), False),
                                     (dict(ref="refs/heads/topic"), False), (dict(hit="true"), False)):
                with self.subTest(step=step, change=change):
                    self.assertEqual(evaluate(condition, names, **dict(base, **change)), expected)


class GradleDependencyCache(unittest.TestCase):
    STEP = re.compile(r"^      - name: (Restore|Save) Gradle dependencies\n((?:        .*\n)+)", re.MULTILINE)

    def test_every_gradle_job_restores_and_only_master_pushes_save(self):
        text = (WORKFLOWS / "build-artifacts.yml").read_text()
        steps = self.STEP.findall(text)
        self.assertEqual([kind for kind, _ in steps], ["Restore", "Save", "Restore"])
        paths = {re.search(r"path: \|\n((?:            .*\n)+)", body).group(1) for _, body in steps}
        self.assertEqual(len(paths), 1, "restore and save must name the same paths")
        (paths,) = paths
        self.assertNotIn("~/.gradle\n", paths)
        self.assertTrue(all(line.strip().startswith(("~/.gradle/caches/modules-2", "~/.gradle/wrapper",
                                                     "!~/.gradle/")) for line in paths.splitlines()))
        condition = re.search(r"if: \$\{\{ (.*?) \}\}", steps[1][1]).group(1)
        names = {"github.event_name": "event", "github.ref": "ref", "inputs.release": "release",
                 "matrix.abi": "abi", "steps.android-apk.outcome": "built",
                 "steps.gradle-cache.outputs.cache-hit": "hit"}
        base = {"event": "push", "ref": "refs/heads/master", "release": False, "abi": "x86_64",
                "built": "success", "hit": "false"}
        for change, expected in (({}, True), ({"release": True}, False), ({"event": "pull_request"}, False),
                                 ({"ref": "refs/heads/topic"}, False), ({"ref": "refs/tags/v1.0.0"}, False),
                                 ({"hit": "true"}, False), ({"built": "failure"}, False),
                                 ({"abi": "arm64-v8a"}, False)):
            with self.subTest(change=change):
                self.assertEqual(evaluate(condition, names, cancelled=lambda: False, **dict(base, **change)),
                                 expected)


class InfrastructureRetry(unittest.TestCase):
    def test_retry_fires_once_for_same_repository_build_runs(self):
        text = (WORKFLOWS / "retry-infrastructure.yml").read_text()
        self.assertIn("workflows: [build artifacts]", text)
        condition = " ".join(re.search(r"^    if: >-\n((?:      .*\n)+)", text, re.MULTILINE).group(1).split())
        names = {"github.event.workflow_run.conclusion": "conclusion",
                 "github.event.workflow_run.run_attempt": "attempt",
                 "github.event.workflow_run.head_repository.full_name": "head",
                 "github.event.workflow_run.event": "event", "github.repository": "repository"}
        functions = {"contains": lambda values, value: value in values, "fromJSON": json.loads}
        base = {"conclusion": "failure", "attempt": 1, "head": "spool-player/spool", "event": "pull_request",
                "repository": "spool-player/spool"}
        # A failed merge-queue run is never re-run but gets a re-queue verdict.
        for change, expected in (({}, True), ({"conclusion": "cancelled"}, True), ({"event": "push"}, True),
                                 ({"event": "merge_group"}, True),
                                 ({"attempt": 2}, False), ({"conclusion": "success"}, False),
                                 ({"head": "fork/spool"}, False), ({"event": "schedule"}, True),
                                 ({"event": "workflow_dispatch"}, False)):
            with self.subTest(change=change):
                self.assertEqual(evaluate(condition, names, **functions, **dict(base, **change)), expected)

    def test_only_infrastructure_queue_runs_get_a_verdict_and_never_re_run(self):
        script = re.search(r"^        run: \|\n((?:          .*\n|\n)+)", (WORKFLOWS / "retry-infrastructure.yml").read_text(),
                           re.MULTILINE).group(1)
        classify, verdict = script.index("tools/ci/infra-failure.py"), script.index("tools/ci/merge-queue-verdict.py")
        rerun = script.index("rerun-failed-jobs")
        # The classifier decides first and ends the step on any real failure.
        self.assertLess(classify, verdict)
        self.assertLess(classify, rerun)
        self.assertRegex(script[classify:verdict], r"\| tee -a \"\$GITHUB_STEP_SUMMARY\"; then\n\s+exit 0\n")
        # A queue run gets its verdict and never reaches the re-run.
        branch = re.search(r'if \[\[ "\$event" == merge_group \]\]; then\n(.*?)\n          fi\n', script, re.DOTALL)
        self.assertIsNotNone(branch)
        self.assertIn("merge-queue-verdict.py", branch.group(1))
        self.assertTrue(branch.group(1).rstrip().endswith("exit 0"))
        self.assertLess(branch.end(), rerun)

    def test_documented_signatures_match_the_classifier(self):
        classifier = runpy.run_path(str(ROOT / "tools/ci/infra-failure.py"))
        text = (WORKFLOWS / "retry-infrastructure.yml").read_text()
        documented = set(re.findall(r"^#   ([a-z0-9-]+) {2,}\S", text, re.MULTILINE))
        self.assertEqual(documented, set(classifier["LOG_SIGNATURES"]) | set(classifier["ACTIONS_SERVICE_SIGNATURES"])
                         | set(classifier["ANNOTATION_SIGNATURES"]) | set(classifier["COMPOUND_SIGNATURES"])
                         | set(classifier["STEP_SIGNATURES"])
                         | {classifier["GATE_SIGNATURE"]})

    def test_gate_need_patterns_cover_every_build_and_test_job(self):
        classifier = runpy.run_path(str(ROOT / "tools/ci/infra-failure.py"))
        text = (WORKFLOWS / "build-artifacts.yml").read_text()
        jobs = set(re.findall(r"^  ([a-z0-9-]+):$", text.split("\njobs:\n", 1)[1], re.MULTILINE)) - {"ci-gate"}
        self.assertEqual(set(classifier["GATE_NEEDS"]), jobs)
        samples = {
            "toolchain": ["Toolchain versions"],
            "lint": ["Lint scripts"],
            "linux-sanitizers": ["Linux real decoder and package consumer ASan/UBSan"],
            "linux-packages": ["Linux packages"],
            "macos-dmg": ["macOS DMG (arm64)", "macOS DMG (x86_64)"],
            "ios": ["iOS / iOS (iphoneos arm64)", "iOS / iOS (iphonesimulator arm64)"],
            "tvos": ["tvos / tvOS (appletvos arm64)", "tvos / tvOS (appletvsimulator arm64)"],
            "webos-ipk": ["webOS IPK"],
            "android-apks": ["Android armeabi-v7a APK", "Android arm64-v8a APK", "Android x86_64 APK"],
            "android-universal-apk": ["Android universal APK"],
            "windows-x64": ["Windows x64 portable and installer"],
        }
        self.assertEqual(set(samples), jobs)
        need_matches_job = classifier["need_matches_job"]
        for expected_need, job_names in samples.items():
            for job_name in job_names:
                matched = [need for need in jobs if need_matches_job(need, job_name)]
                self.assertEqual(matched, [expected_need], job_name)


class ReleaseFollowUp(unittest.TestCase):
    """The jobs after a published release (run 49142366695 published v0.12.0, then failed in both)."""

    @staticmethod
    def job(name):
        text = (WORKFLOWS / "release.yml").read_text()
        return re.search(rf"^  {name}:\n(.*?)(?=^  \S|\Z)", text, re.MULTILINE | re.DOTALL).group(1)

    def test_aur_checksum_job_runs_the_tested_script_and_cannot_fail_the_release(self):
        # Its push to master met the merge queue. tests/tools/ReleaseHelpersTest.py runs the
        # script against an origin that refuses master pushes.
        job = self.job("update-aur-recipe")
        self.assertIn("\n    continue-on-error: true\n", job)
        self.assertIn('run: bash tools/propose-aur-checksum.sh "$TAG"\n', job)
        self.assertNotIn("git push", job)

    def pages_deploy(self):
        """The metadata job and its retry gate: the step between the two deploy-pages steps."""
        job = self.job("deploy-update-metadata")
        steps = job.split("\n      - ")[1:]
        first, retry = (step for step in steps if "actions/deploy-pages@" in step)
        gate = steps[steps.index(first) + 1]
        self.assertEqual(steps.index(retry), steps.index(gate) + 1)
        return job, steps, first, gate, retry

    @unittest.skipIf(os.name == "nt", "runs the wait step's bash")
    def test_pages_waits_for_this_attempt_before_starting_the_deploy_clock(self):
        job, steps, first, _, _ = self.pages_deploy()
        self.assertIn("actions: read", job)
        upload = next(step for step in steps if "actions/upload-pages-artifact@" in step)
        wait = steps[steps.index(upload) + 1]
        self.assertIn("id: deploy-start", steps[steps.index(wait) + 1])
        script = textwrap.dedent(wait.split("run: |\n", 1)[1])
        fake = """
            sleep() { echo waiting; }
            gh() {
                echo query >> calls
                if [[ $MODE == error || ($MODE == flaky && $(wc -l < calls) == 1) ]]; then return 1; fi
                if [[ $MODE == flaky || ($MODE == delayed && $(wc -l < calls) == 3) ]]; then
                    echo github-pages-5
                fi
            }
        """
        for mode, code, calls in (("delayed", 0, 3), ("flaky", 0, 2), ("missing", 1, 25), ("error", 1, 25)):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as directory:
                result = subprocess.run(["bash", "-e", "-c", fake + script], cwd=directory,
                                        text=True, capture_output=True, timeout=10,
                                        env=dict(os.environ, MODE=mode, PAGES_ARTIFACT="github-pages-5"))
                self.assertEqual(result.returncode, code, result.stdout + result.stderr)
                self.assertEqual(len((Path(directory) / "calls").read_text().splitlines()), calls)

    def test_pages_deploy_retries_once_after_its_gate_and_reruns_cleanly(self):
        # Pages stalled in syncing_files until deploy-pages' timeout.
        job, steps, first, gate, retry = self.pages_deploy()
        # A re-run that re-uploaded one name would leave deploy-pages two artifacts to choose from.
        self.assertIn("\n      PAGES_ARTIFACT: github-pages-${{ github.run_attempt }}\n", job)
        upload, = (step for step in steps if "actions/upload-pages-artifact@" in step)
        self.assertIn("\n          name: ${{ env.PAGES_ARTIFACT }}\n", upload)
        for step in (first, retry):
            self.assertIn("\n          artifact_name: ${{ env.PAGES_ARTIFACT }}\n", step)
        self.assertIn("\n        continue-on-error: true\n", first)
        self.assertIn("\n        if: steps.deployment.outcome == 'failure'\n", retry)
        self.assertNotIn("continue-on-error", gate)

    # bash on the hosted Windows runner is the WSL launcher, with no distribution.
    @unittest.skipIf(os.name == "nt", "runs the gate's bash")
    def test_pages_retry_gate_passes_only_after_the_deploy_timeout(self):
        job, _, _, gate, _ = self.pages_deploy()
        script = textwrap.dedent(gate.split("run: |\n", 1)[1])
        timeout = re.search(r"\n      PAGES_TIMEOUT_MS: ([0-9]+)\n", job).group(1)
        for elapsed, code in ((30, 1), (700, 0)):
            with self.subTest(elapsed=elapsed):
                result = subprocess.run(["bash", "-c", script], text=True, capture_output=True, env=dict(
                    os.environ, PAGES_TIMEOUT_MS=timeout, STARTED=str(int(time.time()) - elapsed)))
                self.assertEqual(result.returncode, code, result.stdout + result.stderr)


class MergeQueue(unittest.TestCase):
    TEXT = (WORKFLOWS / "build-artifacts.yml").read_text()
    TRIGGERS = TEXT.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
    GATE = TEXT.split("\n  ci-gate:\n", 1)[1]
    JOB = re.compile(r"^  ([a-z0-9-]+):$", re.MULTILINE)

    def trigger(self, event):
        return re.search(rf"^  {event}:\n((?:    .*\n|\s*#.*\n)*)", self.TRIGGERS, re.MULTILINE).group(1)

    def test_every_pull_request_and_queue_candidate_runs_the_build(self):
        self.assertEqual(self.trigger("merge_group").split(), ["types:", "[checks_requested]"])
        # A path filter would leave a documentation pull request without the
        # required check, so it could never enter the queue.
        self.assertNotIn("paths", self.trigger("pull_request"))
        # The queue's own branches are merge groups, not a second push build.
        self.assertIn('- "!gh-readonly-queue/**"', self.trigger("push"))

    def test_queue_runs_share_no_concurrency_group(self):
        def group(event, ref, sha):
            return concurrency_group("build-artifacts.yml", event, ref, sha)

        queue = [group("merge_group", f"refs/heads/gh-readonly-queue/master/pr-{pr}-{base}", sha)
                 for pr, base, sha in ((7, "a1", "c3"), (8, "c3", "d4"), (7, "d4", "e5"))]
        pull_requests = {group("pull_request", f"refs/pull/{pr}/merge", "f6") for pr in (7, 8)}
        self.assertEqual(len(set(queue)), len(queue))
        self.assertFalse(set(queue) & pull_requests)
        self.assertFalse(set(queue) & {group("push", "refs/heads/master", sha) for sha in ("c3", "d4", "e5")})

    def test_merge_groups_restore_caches_without_writing_or_publishing(self):
        names = {"github.event.pull_request.head.repo.full_name": "head", "github.event_name": "event",
                 "github.repository": "repository", "inputs.cache_only": "cache_only",
                 "inputs.release": "release"}
        base = {"head": None, "repository": "spool-player/spool", "cache_only": False, "release": False}
        writes = [("build-artifacts.yml", expression) for expression in
                  expressions("build-artifacts.yml", "SPOOL_CACHE_WRITE")]
        writes += [(workflow, expression) for workflow in ("ios-review.yml", "tvos.yml")
                   for expression in expressions(workflow, "SPOOL_CACHE_WRITE")]
        self.assertEqual(len(writes), 3)
        (trusted,) = expressions("build-artifacts.yml", "SPOOL_TRUSTED_BUILD")
        for workflow, expression in writes:
            for event, head, expected in (("merge_group", None, False), ("push", None, True),
                                          ("schedule", None, True),
                                          ("pull_request", "spool-player/spool", True),
                                          ("pull_request", "fork/spool", False)):
                with self.subTest(workflow=workflow, event=event, head=head):
                    self.assertEqual(bool(evaluate(expression, names, **dict(base, event=event, head=head))),
                                     expected if workflow == "build-artifacts.yml" else event == "schedule")
        for event, expected in (("merge_group", False), ("pull_request", False), ("push", True), ("schedule", True)):
            with self.subTest(trusted=event):
                self.assertEqual(bool(evaluate(trusted, names, **dict(base, event=event))), expected)
                self.assertFalse(evaluate(trusted, names, **dict(base, event=event, cache_only=True)))

    def test_gate_needs_every_build_and_test_job(self):
        jobs = set(self.JOB.findall(self.TEXT.split("\njobs:\n", 1)[1])) - {"ci-gate"}
        needs = re.search(r"^    needs: \[(.*)\]$", self.GATE, re.MULTILINE).group(1)
        self.assertEqual({job.strip() for job in needs.split(",")}, jobs)
        self.assertIsNone(self.JOB.search(self.GATE), "ci-gate must be the last job")
        # A skipped required check passes, so neither the gate nor its step may skip.
        self.assertRegex(self.GATE, r"\n    if: always\(\)\n")
        self.assertRegex(self.GATE, r"\n        if: always\(\)\n")

    def test_only_pull_request_and_queue_runs_report_the_required_check(self):
        (name,) = re.findall(r"^    name: \$\{\{ (.*) \}\}$", self.GATE, re.MULTILINE)
        (require_all,) = expressions("build-artifacts.yml", "REQUIRE_ALL")
        for event in ("pull_request", "merge_group", "push", "workflow_dispatch", "schedule"):
            with self.subTest(event=event):
                queued = event in ("pull_request", "merge_group")
                self.assertEqual(evaluate(name, {"github.event_name": "event"}, event=event,
                                          **GITHUB_FUNCTIONS) == "ci-gate", queued)
                self.assertEqual(evaluate(require_all, {"github.event_name": "event"}, event=event,
                                          **GITHUB_FUNCTIONS), queued)

    def test_apple_jobs_required_for_fresh_daily_runs_and_tags(self):
        condition, = expressions("build-artifacts.yml", "REQUIRE_APPLE")
        names = {"github.event_name": "event", "inputs.release": "release",
                 "needs.toolchain.outputs.nightly_passed": "nightly"}
        for event, release, nightly, expected in (("schedule", False, "", True), ("schedule", False, "true", False),
                                                  ("push", True, "", True), ("push", False, "", False),
                                                  ("workflow_dispatch", False, "", False)):
            self.assertEqual(evaluate(condition, names, event=event, release=release, nightly=nightly), expected)

    def test_gate_fails_unless_each_job_succeeded_or_skipped_by_design(self):
        script = textwrap.dedent(re.search(r"<<'PY'\n(.*?)\n *PY\n", self.GATE, re.DOTALL).group(1))

        def gate(require_all, require_apple=False, **results):
            needs = json.dumps({job: {"result": result, "outputs": {}} for job, result in results.items()})
            env = dict(os.environ, NEEDS=needs, REQUIRE_ALL=str(require_all).lower(),
                       REQUIRE_APPLE=str(require_apple).lower())
            return subprocess.run([sys.executable, "-I", "-c", script], env=env, capture_output=True,
                                  text=True, timeout=10).returncode == 0

        for job in ("macos-dmg", "ios", "tvos"):
            with self.subTest(required_apple=job):
                self.assertFalse(gate(False, True, **{job: "skipped"}))
        for require_all in (True, False):
            with self.subTest(require_all=require_all):
                self.assertTrue(gate(require_all, lint="success", ios="success"))
                skipped = {"macos-dmg": "skipped", "ios": "skipped", "tvos": "skipped"}
                self.assertTrue(gate(require_all, lint="success", **skipped))
                self.assertEqual(gate(require_all, **skipped, **{"linux-packages": "skipped"}), not require_all)
                for result in ("failure", "cancelled"):
                    for job in (*skipped, "linux-packages"):
                        self.assertFalse(gate(require_all, **dict(skipped, **{job: result})))


class AppleParallelismPolicy(unittest.TestCase):
    def test_macos_tests_derive_workers_from_core_count_minus_one(self):
        workflow = (WORKFLOWS / "build-artifacts.yml").read_text()
        step = workflow.split("- name: Run macOS traditional and real GUI e2e tests", 1)[1].split(
            "- name: Report macOS release runtime test failure", 1)[0]
        self.assertNotRegex(step, r"--workers\s+[0-9]+\b")
        self.assertIn("sysctl -n hw.ncpu", step)
        self.assertIn("cores > 1 ? cores - 1 : 1", step)
        self.assertIn('--workers "$workers"', step)

    def test_apple_builds_derive_parallelism_from_runtime_core_count(self):
        for workflow in ("ios-review.yml", "tvos.yml"):
            text = (WORKFLOWS / workflow).read_text()
            with self.subTest(workflow=workflow):
                self.assertNotRegex(text, r"^\s*(?:BUILD_)?JOBS:\s*['\"]?[0-9]+['\"]?\s*$",
                                    "Apple workflows must not hardcode BUILD_JOBS or JOBS")
                self.assertIn('cmake --build build/apple/device-journey-host --parallel "$(sysctl -n hw.ncpu)"', text)
        build_artifacts = (WORKFLOWS / "build-artifacts.yml").read_text()
        self.assertIn('cmake --build build/macos/app --parallel "$(sysctl -n hw.ncpu)" --target spool_qmllint_strict',
                      build_artifacts)
        for script in ("tools/build-ios.sh", "tools/apple/build-ios-scanner.sh", "tools/build-tvos.sh",
                       "tools/apple/build-qt-tvos.sh", "tools/apple/build-dependencies.sh"):
            text = (ROOT / script).read_text()
            with self.subTest(script=script):
                self.assertNotRegex(text, r"\$\{(?:BUILD_)?JOBS:-[0-9]+\}")
                self.assertRegex(text, r"sysctl -n hw\.(?:ncpu|logicalcpu)")

    def test_apple_jobs_quiet_spotlight_and_keep_coresimulator_to_simulator_tests(self):
        quiet, sampler = "run: bash tools/apple/quiet-runner.sh\n", "- name: Start runner health sampler"
        dmg = (WORKFLOWS / "build-artifacts.yml").read_text().split("\n  macos-dmg:", 1)[1].split("\n  ios:", 1)[0]
        for name, text in (("build-artifacts.yml", dmg), ("ios-review.yml", (WORKFLOWS / "ios-review.yml").read_text()),
                           ("tvos.yml", (WORKFLOWS / "tvos.yml").read_text())):
            with self.subTest(workflow=name):
                # Spotlight is off before anything is written, and never by a
                # step that starts CoreSimulator on a build or device leg.
                self.assertLess(text.index(quiet), text.index(sampler))
                self.assertEqual(text.count("quiet-runner.sh --simulators"), 0 if name == "build-artifacts.yml" else 1)
        # The Nix store volume only exists once Nix is installed, before its cache restores into it.
        self.assertLess(dmg.index("uses: ./.github/actions/install-nix"), dmg.rindex(quiet))
        self.assertLess(dmg.rindex(quiet), dmg.index("uses: nix-community/cache-nix-action"))
        platform_sdk = {"ios": "iphonesimulator", "tvos": "appletvsimulator"}
        for name, platform, device in (("ios-review.yml", "ios", "iphoneos"), ("tvos.yml", "tvos", "appletvos")):
            text = (WORKFLOWS / name).read_text()
            with self.subTest(workflow=name):
                # CoreSimulator starts, with no booted device, only on the
                # simulator leg and only ahead of the boot that overlaps the build.
                boot = text.split("- name: Boot the test simulator during the build", 1)[1].split("\n      - name:", 1)[0]
                simulator_leg = boot.split(f'if [[ "$APPLE_SDK" == {platform_sdk[platform]} ]]; then', 1)[1]
                simulator_leg = simulator_leg.split("\n          fi", 1)[0]
                self.assertLess(simulator_leg.index("bash tools/apple/quiet-runner.sh --simulators"),
                                simulator_leg.index(f"exec python3 tools/apple/smoke-simulator.py boot {platform} "))
                self.assertLess(text.index(sampler), text.index("- name: Boot the test simulator during the build"))
                upload = text.split("- name: Keep device runner health internal", 1)[1].split("- name:", 1)[0]
                self.assertIn(f"matrix.sdk == '{device}'", upload)
                self.assertIn("${{ runner.temp }}/runner-health/samples.log", upload)

    def test_simulator_e2e_runs_serially_with_cleanup_and_bootstatus(self):
        smoke = (ROOT / "tools/apple/smoke-simulator.py").read_text()
        self.assertIn('"--workers", "1"', smoke)
        self.assertIn("cleanup_stray_processes()", smoke)
        self.assertIn("shutdown_other_simulators()", smoke)
        simulator = (ROOT / "tools/apple/simulator.py").read_text()
        self.assertIn('"bootstatus", "-b"', simulator)
        device_driver = (ROOT / "tools/run-device-tests.py").read_text()
        self.assertIn("cleanup_stray_processes()", device_driver)
        self.assertIn("device.simulator.wait_bootstatus", device_driver)
        run_tests = (ROOT / "tools/run-tests.py").read_text()
        self.assertIn('phase_environment["SPOOL_TEST_WORKERS"] = "1"', run_tests)
        self.assertIn('str(args.workers if phase == "traditional" else 1)', run_tests)

    def test_ctest_declares_processors_on_heavy_traditional_tests(self):
        cmake = (ROOT / "CMakeLists.txt").read_text()
        self.assertIn("cmake_host_system_information(RESULT _spool_host_cores QUERY NUMBER_OF_LOGICAL_CORES)", cmake)
        self.assertRegex(cmake, r"set_tests_properties\(traditional-native PROPERTIES[^)]*PROCESSORS\s+\"\$\{SPOOL_TRADITIONAL_PROCESSORS\}\"")
        for name in ("toolchain-versions", "test-driver-ordering", "streaming-dependencies"):
            with self.subTest(test=name):
                self.assertRegex(cmake, rf"set_tests_properties\({re.escape(name)} PROPERTIES[^)]*PROCESSORS\s+[0-9]+")


if __name__ == "__main__":
    unittest.main()
