#!/usr/bin/env python3
"""Only explicit infrastructure signatures, never test outcomes, are retried."""
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/ci/infra-failure.py"
CLASSIFIER = runpy.run_path(str(SCRIPT))
classify, decide = CLASSIFIER["classify"], CLASSIFIER["decide"]

STEP = '##[group]Run bash tools/apple/smoke-ios.sh "$APPLE_BUILD/install/Spool.app"'
FAILED = "##[error]Process completed with exit code 1."
STALL = "device test infrastructure failed: TimeoutExpired (simctl launch)"
NOT_ACQUIRED = "The job was not acquired by Runner of type hosted even after multiple attempts\n"


def log(*rows, prefix="2026-11-30T16:36:03.4299750Z "):
    return "".join(f"{prefix}{row}\n" for row in rows)


class Signatures(unittest.TestCase):
    def assert_not_retried(self, text, annotations="", reason=""):
        infrastructure, detail = classify(text, annotations)
        self.assertFalse(infrastructure, detail)
        self.assertIn(reason, detail)

    def test_recorded_failure_shapes_are_infrastructure(self):
        # Lines as they appeared in failed jobs on 2026-11-29..12-01.
        cases = {
            "simctl-timeout": ["Apple simulator: simctl launch: TimeoutExpired (simctl launch) timed out after "
                               "120s; recovering CoreSimulator", STALL, "e2e/app-journey: passed", FAILED],
            "download-http-5xx-6xx": ["  HTTP/1.1 618 jwt:expired", "  The requested URL returned error: 618",
                                      "** BUILD FAILED **", FAILED],
            "maven-http-429-5xx": ["      > Could not resolve com.google.code.gson:gson:2.11.0.",
                                   "            > Could not GET 'https://repo.maven.apache.org/maven2/com/google/"
                                   "code/gson/gson/2.11.0/gson-2.11.0.pom'. Received status code 429 from server: "
                                   "Too Many Requests", "error: ./gradlew still failed resolving dependencies", FAILED],
            "chocolatey-5xx": ["Failed to fetch results from V2 feed at 'https://community.chocolatey.org/api/v2/"
                               "Packages(Id='meson',Version='1.9.1')' with following message : Response status "
                               "code does not indicate success: 503 (Service Unavailable).", FAILED],
            "runner-shutdown": ["##[error]The runner has received a shutdown signal. This can happen when the "
                                "runner service is stopped, or a manually started runner is canceled."],
        }
        for signature, rows in cases.items():
            with self.subTest(signature=signature):
                self.assertEqual(classify(log(STEP, *rows)), (True, signature))
        # `gh run view --log` prefixes job and step, and colour codes survive.
        viewed = log(STEP, f"\x1b[36;1m{STALL}\x1b[0m", FAILED,
                     prefix="iOS / iOS (iphonesimulator arm64)\tUNKNOWN STEP\t2026-11-30T16:36:03.4Z ")
        self.assertEqual(classify(viewed), (True, "simctl-timeout"))
        # A job that never got a runner has only its check-run annotation.
        self.assertEqual(classify("", NOT_ACQUIRED), (True, "runner-not-acquired"))

    def test_manual_or_superseded_cancellations_are_never_retried(self):
        shutdown = log(STEP, "##[error]The runner has received a shutdown signal.")
        for note in ("The run was canceled by @maintainer.",
                     "Canceling since a higher priority waiting request for 'build-artifacts' exists"):
            with self.subTest(note=note):
                self.assert_not_retried(shutdown, note + "\n", reason="cancelled")

    def test_test_outcomes_veto_any_signature(self):
        for outcome in ("traditional/ranged-download: failed", "e2e/app-journey: timed-out",
                        "provider-store: failed", "traditional/provider-activation: crashed",
                        "spool-test-require: natural EOF still reports completion",
                        "apple-media-controls: spool-test-crash: fatal signal SIGSEGV",
                        "FAIL!  : tst_ServerLogin::test_login() Compared values are not the same",
                        "application UI launch: FAILED"):
            with self.subTest(outcome=outcome):
                self.assert_not_retried(log(STEP, outcome, STALL, FAILED), reason="test outcome")

    def test_only_crashes_killed_before_test_code_ran_are_infrastructure(self):
        crash = "traditional/shortcut-registry: crashed"
        kill = "traditional/shortcut-registry: infrastructure: killed before runner entry"
        self.assertEqual(classify(log(STEP, crash, kill, FAILED)), (True, "simulator-startup-kill"))
        # tvOS master run 47055782393: dead with only the runner-entry breadcrumb.
        entered = ("traditional/apple-media-controls: crashed",
                   "traditional/apple-media-controls: infrastructure: killed right after runner entry")
        self.assertEqual(classify(log(STEP, *entered, FAILED)), (True, "simulator-startup-kill"))
        # A crash cause line means the selector's own fault, whatever follows it.
        self.assert_not_retried(log(STEP, entered[0], "apple-media-controls: spool-test-crash: fatal signal SIGBUS",
                                    entered[1], FAILED), reason="spool-test-crash")
        # The fresh-simulator retry crashed again with breadcrumbs: a real crash.
        self.assert_not_retried(log(STEP, crash, kill, crash, FAILED), reason="crashed")
        self.assert_not_retried(log(STEP, crash, "traditional/other: infrastructure: killed before runner entry",
                                    FAILED), reason="crashed")

    def test_only_timeouts_with_a_stalled_control_plane_are_infrastructure(self):
        timeout = "traditional/meta-json: timed-out"
        stall = "traditional/meta-json: infrastructure: CoreSimulator control plane timed out"
        retry = "traditional/meta-json: retrying once after infrastructure failure (control-plane-timeout)"
        self.assertEqual(classify(log(STEP, timeout, stall, retry, timeout, stall, FAILED)),
                         (True, "simulator-control-plane"))
        # The in-job retry started the selector and it then hung: a real timeout.
        self.assert_not_retried(log(STEP, timeout, stall, retry, timeout, FAILED), reason="timed-out")
        # A kill line never explains a timeout, nor a stall line a crash.
        self.assert_not_retried(log(STEP, timeout, "traditional/meta-json: infrastructure: killed before runner "
                                    "entry", FAILED), reason="timed-out")
        self.assert_not_retried(log(STEP, "traditional/meta-json: crashed", stall, FAILED), reason="crashed")

    def test_an_in_job_retry_that_passed_leaves_only_the_real_failure(self):
        crash = "traditional/meta-json: crashed"
        kill = "traditional/meta-json: infrastructure: killed before runner entry"
        self.assert_not_retried(log(STEP, crash, kill, "traditional/meta-json: passed",
                                    "traditional/player-controller: failed", FAILED), reason="test outcome")

    def test_maven_client_errors_are_not_infrastructure(self):
        for status in ("401 from server: Unauthorized", "403 from server: Forbidden", "404 from server: Not Found"):
            with self.subTest(status=status):
                self.assert_not_retried(log(STEP, "> Could not GET 'https://repo.maven.apache.org/maven2/x.pom'. "
                                            f"Received status code {status}", FAILED),
                                        reason="no infrastructure signature")

    def test_signature_outside_the_failing_step_is_not_enough(self):
        recovered = log("##[group]Run tools/windows/install-build-tools.ps1",
                        "  The requested URL returned error: 503", "download succeeded on retry",
                        "##[group]Run cmake --build build", "error: use of undeclared identifier 'x'", FAILED)
        self.assert_not_retried(recovered, reason="no infrastructure signature")
        self.assert_not_retried("", reason="no infrastructure signature")


class Decision(unittest.TestCase):
    STALLED = log(STEP, STALL, FAILED)
    JOBS = [{"id": 1, "name": "iOS", "conclusion": "failure"},
            {"id": 2, "name": "macOS DMG", "conclusion": "cancelled"},
            {"id": 3, "name": "Linux", "conclusion": "success"},
            {"id": 4, "name": "webOS", "conclusion": "skipped"}]

    def run_cli(self, jobs, evidence):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "jobs.json").write_text(json.dumps(jobs))
            for job, (text, annotations) in evidence.items():
                (path / f"{job}.log").write_text(text)
                (path / f"{job}.annotations").write_text(annotations)
            return subprocess.run([sys.executable, "-I", str(SCRIPT), "--jobs", str(path / "jobs.json"),
                                   "--evidence", directory], capture_output=True, text=True, timeout=30)

    def test_every_failed_or_cancelled_job_must_be_infrastructure(self):
        never_started = ("", NOT_ACQUIRED)
        real = log(STEP, "traditional/ranged-download: failed", FAILED)
        timed_out = {"id": 5, "name": "Windows", "conclusion": "timed_out"}
        for jobs, evidence, retried in (
                (self.JOBS, {1: (self.STALLED, ""), 2: never_started}, True),
                (self.JOBS, {1: (real, ""), 2: never_started}, False),
                (self.JOBS + [timed_out], {1: (self.STALLED, ""), 2: never_started}, False),
                (self.JOBS, {1: (self.STALLED, "")}, False),  # missing evidence is not infrastructure
                (self.JOBS[2:], {}, False)):
            with self.subTest(evidence=evidence, jobs=len(jobs)):
                result = self.run_cli(jobs, evidence)
                self.assertEqual(result.returncode, 0 if retried else 1, result.stdout + result.stderr)
        self.assertIn("iOS: infrastructure (simctl-timeout)",
                      self.run_cli(self.JOBS, {1: (self.STALLED, ""), 2: never_started}).stdout)

    def test_saved_logs_dry_run(self):
        with tempfile.TemporaryDirectory() as directory:
            stalled, real = Path(directory) / "stalled.log", Path(directory) / "real.log"
            stalled.write_text(self.STALLED)
            real.write_text(log(STEP, "traditional/ranged-download: failed", FAILED))
            run = lambda *paths: subprocess.run([sys.executable, "-I", str(SCRIPT), *map(str, paths)],
                                                capture_output=True, text=True, timeout=30)
            self.assertEqual(run(stalled).returncode, 0)
            result = run(stalled, real)
            self.assertEqual(result.returncode, 1)
            self.assertIn("real.log: not retried (test outcome", result.stdout)


if __name__ == "__main__":
    unittest.main()
