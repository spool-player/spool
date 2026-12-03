#!/usr/bin/env python3
import json
import re
from pathlib import Path
import runpy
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
                 ("workflow_dispatch", "topic", False, True), ("workflow_dispatch", "topic", True, True)]
        for event, ref, release, expected in cases:
            with self.subTest(event=event, ref=ref, release=release):
                actual = eval(expression, {"__builtins__": {}},
                              {"event": event, "ref": ref, "release": release,
                               "startsWith": lambda value, prefix: value.startswith(prefix)})
                self.assertEqual(actual, expected)


class AppleRunnerShare(unittest.TestCase):
    EVENTS = ("pull_request", "push", "workflow_dispatch", "schedule")

    def test_pull_requests_take_one_apple_runner_per_platform(self):
        for workflow in ("ios-review.yml", "tvos.yml"):
            (cap,) = expressions(workflow, "max-parallel")
            for event in self.EVENTS:
                with self.subTest(workflow=workflow, event=event):
                    # Both legs of master, tag and dispatch runs start together.
                    self.assertEqual(evaluate(cap, {"github.event_name": "event"}, event=event),
                                     1 if event == "pull_request" else 2)

    def test_only_a_newer_pull_request_head_cancels_tvos(self):
        text = (WORKFLOWS / "tvos.yml").read_text()
        group = re.search(r"^  group: (.*)$", text, re.MULTILINE).group(1)
        (cancel,) = expressions("tvos.yml", "cancel-in-progress")
        names = {"github.event_name": "event", "github.workflow": "workflow", "github.ref": "ref",
                 "github.sha": "sha"}

        def concurrency(event, ref, sha):
            values = {"event": event, "workflow": "build artifacts", "ref": ref, "sha": sha}
            rendered = re.sub(r"\$\{\{ (.*?) \}\}", lambda match: str(evaluate(
                match.group(1), names, format=lambda template, *args: template.format(*args), **values)), group)
            return rendered, evaluate(cancel, names, **values)

        pr = [concurrency("pull_request", "refs/pull/7/merge", sha) for sha in ("a1", "b2")]
        self.assertEqual(pr[0], pr[1])
        self.assertTrue(pr[0][1])
        for event, ref in (("push", "refs/heads/master"), ("push", "refs/tags/v1.0.0"),
                           ("workflow_dispatch", "refs/heads/master")):
            with self.subTest(event=event, ref=ref):
                first, second = (concurrency(event, ref, sha) for sha in ("a1", "b2"))
                self.assertNotEqual(first[0], second[0])
                self.assertFalse(first[1])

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
        for change, expected in (({}, True), ({"conclusion": "cancelled"}, True), ({"event": "push"}, True),
                                 ({"attempt": 2}, False), ({"conclusion": "success"}, False),
                                 ({"head": "fork/spool"}, False), ({"event": "schedule"}, False),
                                 ({"event": "workflow_dispatch"}, False)):
            with self.subTest(change=change):
                self.assertEqual(evaluate(condition, names, **functions, **dict(base, **change)), expected)

    def test_documented_signatures_match_the_classifier(self):
        classifier = runpy.run_path(str(ROOT / "tools/ci/infra-failure.py"))
        text = (WORKFLOWS / "retry-infrastructure.yml").read_text()
        documented = set(re.findall(r"^#   ([a-z0-9-]+) {2,}\S", text, re.MULTILINE))
        self.assertEqual(documented, set(classifier["LOG_SIGNATURES"]) | set(classifier["ANNOTATION_SIGNATURES"]))


if __name__ == "__main__":
    unittest.main()
