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
UPLOAD_STEP = "##[group]Run actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a"
ARTIFACT_DNS = "##[error]Failed to CreateArtifact: Unable to make request: ENOTFOUND"

# spool-player/spool run 47533723934, iOS simulator job 145716653339.
# Keep only the test summary and public action headers/errors from the API log.
ARTIFACT_FAILURE = f"""2026-12-05T16:00:56.9207970Z | traditional | 83 | 2 | 116.2 | none |
2026-12-05T16:00:56.9309670Z | e2e | 2 | 2 | 71.5 | none |
2026-12-05T16:01:02.7199630Z application UI launch: passed
2026-12-05T16:01:14.4853810Z {UPLOAD_STEP}
2026-12-05T16:01:14.4865410Z ##[endgroup]
2026-12-05T16:01:45.2505160Z {ARTIFACT_DNS}
2026-12-05T16:01:45.3640950Z {UPLOAD_STEP}
2026-12-05T16:01:45.3648060Z ##[endgroup]
2026-12-05T16:02:15.8335610Z {ARTIFACT_DNS}
"""


# spool-player/spool run 47965295152, iOS simulator job 147137940505 (master d867ebf8).
# Redacted failing step excerpt with exported ownership text and diagnostics stall summary.
LAUNCH_IDENTITY_STALL = (
    "e2e/mpv-video-item: passed",
    "e2e/app-journey: failed",
    "Apple simulator diagnostics (e2e/app-journey failed): /build/ios/smoke/diagnostics/e2e/app-journey-attempt-1",
    "Apple simulator diagnostics summary (e2e/app-journey failed): load1=705.48 simctl_timeouts=simulator-launchctl.txt",
    "app-journey: failure phase login",
    "app-journey: mobile journey ownership launch failed "
    "(RuntimeError: production app launch did not expose its OS process identity)",
    "e2e: 2 selectors in 2 app launches, 123.9s, 0 infrastructure retries",
)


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

    def test_smoke_launch_control_plane_timeout_preserves_test_vetoes(self):
        stall = "application UI launch: infrastructure: CoreSimulator control plane timed out"
        self.assertEqual(classify(log(STEP, stall, FAILED)), (True, "simulator-control-plane"))
        for outcome in ("application UI launch: FAILED", "e2e/app-journey: failed"):
            with self.subTest(outcome=outcome):
                self.assert_not_retried(log(STEP, outcome, stall, FAILED), reason=f"test outcome: {outcome}")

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

    def test_ios_simulator_artifact_dns_failure_is_infrastructure(self):
        self.assertEqual(classify(ARTIFACT_FAILURE), (True, "actions-service-network"))

    def test_test_step_vetoes_the_ios_simulator_artifact_failure(self):
        failed_test = log(STEP, "traditional/player-controller: failed", FAILED)
        self.assert_not_retried(failed_test + ARTIFACT_FAILURE, reason="test outcome")
        # A later test step can exit before its runner prints a selector outcome.
        self.assert_not_retried(ARTIFACT_FAILURE + log(STEP, FAILED))

    def test_service_network_messages_need_a_failed_actions_service_step(self):
        for step in (STEP, "##[group]Run ./actions/upload-artifact@v7", "##[group]Run actions/checkout@v6"):
            with self.subTest(step=step):
                self.assert_not_retried(log(step, ARTIFACT_DNS), reason="no infrastructure signature")
        warning = ARTIFACT_DNS.replace("##[error]", "##[warning]")
        self.assert_not_retried(log(UPLOAD_STEP, warning, FAILED), reason="no infrastructure signature")
        self.assert_not_retried(log(UPLOAD_STEP, "##[error]Unable to make request: EACCES"))

    def test_actions_service_network_codes(self):
        cases = (
            ("actions/upload-artifact", "Failed to FinalizeArtifact: ", "ECONNRESET"),
            ("actions/download-artifact", "Unable to download artifact(s): ", "ETIMEDOUT"),
            ("actions/cache", "", "EAI_AGAIN"),
            ("actions/cache/restore", "", "ECONNREFUSED"),
            ("actions/cache/save", "", "ENOTFOUND"),
        )
        for action, prefix, code in cases:
            with self.subTest(action=action, code=code):
                text = log(f"##[group]Run {action}@v5", f"##[error]{prefix}Unable to make request: {code}")
                self.assertEqual(classify(text), (True, "actions-service-network"))
        self.assertEqual(classify(log(UPLOAD_STEP, "##[error]Failed to FinalizeArtifact: ECONNRESET")),
                         (True, "actions-service-network"))

    def test_actions_artifact_service_http_errors(self):
        upload = "##[error]Failed to CreateArtifact: Failed to make request after 5 attempts: Failed request: (503)"
        download = "##[group]Run actions/download-artifact@v8"
        blob_storage = ("##[error]Unable to download artifact(s): Unable to download and extract artifact: "
                        "Unexpected HTTP response from blob storage: 502 Bad Gateway")
        unexpected_status = "##[error]Unable to download artifact(s): Unable to download artifact. Unexpected status: 500"
        for step, error in ((UPLOAD_STEP, upload), (download, blob_storage), (download, unexpected_status)):
            with self.subTest(step=step):
                self.assertEqual(classify(log(step, error)), (True, "actions-service-5xx"))
                self.assert_not_retried(log(STEP, error))
        self.assert_not_retried(log(UPLOAD_STEP, upload.replace("(503)", "(403)")))

    def test_plex_upstream_startup_signature_and_vetoes(self):
        plex_step = "##[group]Run nix develop .#native -c python tests/e2e/plex_provider_compatibility.py \\"
        infra = "Plex upstream: server never became ready (infrastructure)"
        # Server never became ready after its in-job restart: infrastructure.
        self.assertEqual(
            classify(log(plex_step, "Plex fake: passed",
                         "upstream: plug-in start-up waited 44.4 s",
                         "upstream: server did not become ready (TimeoutError); restarting container once",
                         infra, "Plex upstream: failed", FAILED)),
            (True, "plex-upstream-startup"))
        # Failure after server became ready (selector failed): never infrastructure.
        self.assert_not_retried(
            log(plex_step, "Plex fake: passed", "upstream: plug-in start-up waited 44.4 s",
                "upstream: first item request answered in 0.0 s",
                "upstream: selector exited 1", "Plex upstream: failed", FAILED),
            reason="test outcome")
        # Plain "Plex upstream: failed" without the startup-infrastructure marker is not retried.
        self.assert_not_retried(
            log(plex_step, "Plex fake: passed", "Plex upstream: failed", FAILED),
            reason="no infrastructure signature")
        # A real fake-fixture failure vetoes a later upstream startup failure.
        for fake_failure in ("fake: selector exited 1", "Plex fake: failed"):
            with self.subTest(fake_failure=fake_failure):
                self.assert_not_retried(
                    log(plex_step, fake_failure, infra, "Plex upstream: failed", FAILED),
                    reason="test outcome")
        # Any selector assertion/crash marker vetoes the signature.
        for marker in ("upstream stderr| spool-test-require: expected Movies library",
                       "upstream stderr| spool-test-crash: fatal signal SIGABRT"):
            with self.subTest(marker=marker):
                self.assert_not_retried(
                    log(plex_step, "Plex fake: passed", marker, infra, "Plex upstream: failed", FAILED),
                    reason="test outcome")
        # Signature outside the failing step is not enough.
        self.assert_not_retried(
            log(plex_step, infra, "##[group]Run cmake --build build", "error: build failed", FAILED),
            reason="no infrastructure signature")

    def test_lost_launch_identity_during_measured_control_plane_stall_is_infrastructure(self):
        # Recorded d867ebf8 failure shape: lost launch identity + simctl capture timeout + very high load.
        self.assertEqual(classify(log(STEP, *LAUNCH_IDENTITY_STALL, FAILED)),
                         (True, "simulator-launch-identity-stall"))
        # simulator-log.txt capture timeout also proves a stalled control plane.
        log_timeout = tuple(row.replace("simulator-launchctl.txt", "simulator-log.txt") for row in LAUNCH_IDENTITY_STALL)
        self.assertEqual(classify(log(STEP, *log_timeout, FAILED)),
                         (True, "simulator-launch-identity-stall"))
        # Without a simctl capture timeout, high load alone is not enough.
        no_timeout = tuple(row.replace("simulator-launchctl.txt", "none") for row in LAUNCH_IDENTITY_STALL)
        self.assert_not_retried(log(STEP, *no_timeout, FAILED), reason="test outcome: e2e/app-journey: failed")
        # Without very high load, a simctl capture timeout alone is not enough.
        low_load = tuple(row.replace("load1=705.48", "load1=4.20") for row in LAUNCH_IDENTITY_STALL)
        self.assert_not_retried(log(STEP, *low_load, FAILED), reason="test outcome: e2e/app-journey: failed")
        # A different ownership error is never classified as a launch-identity stall.
        wrong_reason = tuple(row.replace("production app launch did not expose its OS process identity",
                                         "production bundle is already running") for row in LAUNCH_IDENTITY_STALL)
        self.assert_not_retried(log(STEP, *wrong_reason, FAILED), reason="test outcome: e2e/app-journey: failed")
        # Any other test failure or veto marker still vetoes the retry.
        for extra in ("traditional/player-controller: failed", "application UI launch: FAILED",
                      "spool-test-require: expected login screen"):
            with self.subTest(extra=extra):
                self.assert_not_retried(log(STEP, *LAUNCH_IDENTITY_STALL, extra, FAILED), reason="test outcome")
        # A second unexplained app-journey failure still vetoes.
        self.assert_not_retried(log(STEP, *LAUNCH_IDENTITY_STALL, "e2e/app-journey: failed", FAILED),
                                reason="test outcome: e2e/app-journey: failed")
        # A stall in an earlier step cannot classify a later unrelated failure.
        self.assert_not_retried(log(STEP, *LAUNCH_IDENTITY_STALL, "##[group]Run bash tools/package-ios.sh",
                                    "error: missing bundle", FAILED),
                                reason="no infrastructure signature")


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

    def test_new_service_signature_still_requires_every_failed_job_to_be_infrastructure(self):
        other_job = log(STEP, "traditional/player-controller: failed", FAILED)
        evidence = {1: (ARTIFACT_FAILURE, ""), 2: (other_job, "")}
        result = self.run_cli(self.JOBS, evidence)
        self.assertIn("iOS: infrastructure (actions-service-network)", result.stdout)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)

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


    def test_launch_identity_stall_decision_retries_in_cli(self):
        stalled = log(STEP, *LAUNCH_IDENTITY_STALL, FAILED)
        never_started = ("", NOT_ACQUIRED)
        result = self.run_cli(self.JOBS, {1: (stalled, ""), 2: never_started})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("iOS: infrastructure (simulator-launch-identity-stall)", result.stdout)


if __name__ == "__main__":
    unittest.main()
