#!/usr/bin/env python3
"""What an Apple CI job log and artifact show after Spool, a selector or a fixture crashes."""
from contextlib import redirect_stdout
from datetime import datetime, timezone
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/apple"))

import crash_reports  # noqa: E402

T0 = 1797536926.413  # app-journey's start in run 50138649425
FIXTURE_FRAMES = ("abort", "SpoolTests::throwUncaughtFixture()",
                  "(anonymous namespace)::fixture(QString const&, int, char**)", "main")


def ips(process, captured, symbols, signal="SIGABRT"):
    """A minimal .ips crash report: one metadata line, then the payload."""
    metadata = {"app_name": process, "name": process, "bug_type": "309"}
    payload = {
        "procName": process,
        "captureTime": datetime.fromtimestamp(captured, timezone.utc).strftime("%Y-%m-%d %H:%M:%S.%f +0000"),
        "exception": {"type": "EXC_CRASH", "signal": signal},
        "asi": {"libsystem_c.dylib": ["abort() called"]},
        "faultingThread": 0,
        "threads": [{"triggered": True, "queue": "com.apple.main-thread",
                     "frames": [{"imageIndex": 1 if symbol in ("abort", "__pthread_kill") else 0,
                                 "imageOffset": 4096 + number, "symbol": symbol, "symbolLocation": 8}
                                for number, symbol in enumerate(symbols)]}],
        "usedImages": [{"name": process, "uuid": "65699acc-19b6-3b4a-8a5f-feb2cbec1c7b", "base": 4368777216},
                       {"name": "libsystem_c.dylib"}],
    }
    return json.dumps(metadata) + "\n" + json.dumps(payload, indent=2)


class CrashEvidence(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="spool-crash-reports-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.reports = self.root / "home/Library/Logs/DiagnosticReports"
        self.reports.mkdir(parents=True)
        self.build = self.root / "build"
        self.build.mkdir()
        self.output = self.root / "crash-evidence"
        home = str(self.root / "home")
        environment = patch.dict(os.environ, {"HOME": home, "USERPROFILE": home})
        environment.start()
        self.addCleanup(environment.stop)

    def journal(self, phase, binary, windows):
        results = {name: {"attempts": [{"startedMs": round(start * 1000), "finishedMs": round(end * 1000),
                                        "status": status}]}
                   for name, (start, end, status) in windows.items()}
        (self.build / f"{phase}-results.json").write_text(json.dumps(
            {"format": 1, "binary": f"/Users/runner/work/spool/spool/build/macos/app/{binary}", "results": results}))

    def collect(self, *extra):
        stdout = io.StringIO()
        with redirect_stdout(stdout):
            code = crash_reports.main(["collect", "--build-dir", str(self.build), "--output", str(self.output),
                                       *extra])
        self.assertEqual(code, 0)
        return stdout.getvalue()

    def test_product_crash_is_printed_in_its_selector_and_fixtures_are_only_counted(self):
        self.journal("traditional", "spool-tests", {"test-supervisor": (T0 - 200, T0 - 190, "passed")})
        # The Emby journey started 9 ms after the crashed one ended, as in run 50138649425.
        self.journal("e2e", "spool-e2e-tests", {"app-journey": (T0, T0 + 25.137, "crashed"),
                                                "app-journey-emby": (T0 + 25.146, T0 + 69, "passed")})
        (self.reports / "spool-tests-2026-12-17-194737.ips").write_text(ips("spool-tests", T0 - 195, FIXTURE_FRAMES))
        (self.reports / "spool-tests-2026-12-17-194738.ips").write_text(
            ips("spool-tests", T0 - 194, ("(anonymous namespace)::fixture(QString const&, int, char**)", "main"),
                signal="SIGBUS"))
        (self.reports / "Spool-2026-12-17-194911.ips").write_text(ips("Spool", T0 + 24.9, (
            "__pthread_kill", "abort", "Spool::PlayerController::startPlayback()", "main")))
        (self.reports / "spool-e2e-tests-2026-12-17-194911.ips").write_text(ips("spool-e2e-tests", T0 + 25.1, (
            "__pthread_kill", "SpoolTests::propagateCrash(int)", "AppJourney::run(int, char**)", "main")))
        # ReportCrash was still writing this one.
        (self.reports / "Spool-2026-12-17-194912.ips").write_text('{"app_name":"Spool"}\n{"procName": "Spo')

        log = self.collect()

        self.assertIn("Apple crash reports: 2 unexpected, 2 expected test-supervisor fixture crashes ignored", log)
        self.assertIn("Spool crashed: EXC_CRASH SIGABRT at 19:49:11 UTC during e2e/app-journey\n", log)
        self.assertIn("Spool::PlayerController::startPlayback() + 8", log)
        self.assertIn("libsystem_c.dylib: abort() called", log)
        self.assertIn("spool-e2e-tests crashed: EXC_CRASH SIGABRT", log)
        self.assertLess(log.index("Spool crashed:"), log.index("spool-e2e-tests crashed:"))
        self.assertNotIn("fixture(QString", log)
        self.assertIn("::warning title=Spool crashed::", log)
        self.assertNotIn("::warning title=spool-e2e-tests", log)
        self.assertEqual(sorted(path.name for path in (self.output / "reports").iterdir()),
                         ["Spool-2026-12-17-194911.ips", "spool-e2e-tests-2026-12-17-194911.ips"])
        self.assertEqual((self.output / "summary.txt").read_text().splitlines()[0],
                         "Apple crash reports: 2 unexpected, 2 expected test-supervisor fixture crashes ignored")

    def test_a_run_with_only_fixture_crashes_prints_one_line_and_uploads_nothing(self):
        (self.reports / "spool-tests-2026-12-17-194737.ips").write_text(ips("spool-tests", T0, FIXTURE_FRAMES))

        log = self.collect("--test-artifacts", str(self.build / "test-artifacts"))

        self.assertEqual(log, "Apple crash reports: 0 unexpected, 1 expected test-supervisor fixture crash ignored\n")
        self.assertFalse(self.output.exists())

    def test_failed_journey_logs_leave_redacted_and_nothing_else_leaves(self):
        journey = self.build / "test-artifacts/app-journey-LgWdXC"
        (journey / "app-data/logs").mkdir(parents=True)
        (journey / "credentials").mkdir()
        (journey / "credentials/store.json").write_text('{"token": "secret"}')
        secrets = ("http://127.0.0.1:41234/Items?api_key=k3y", "journey-loopback-token", "Bearer abc.def",
                   "/Users/runner/work/spool/spool/build/macos/app/test-artifacts")
        stderr = "".join(f"player: line {number}\n" for number in range(40)) + (
            f"providers: GET {secrets[0]}\nauth: {{\"AccessToken\":\"{secrets[1]}\"}} Authorization: {secrets[2]}\n"
            f"player: opened {secrets[3]}/journey.mkv\nplayer: start requested\n")
        (journey / "app.stderr.log").write_text(stderr)
        (journey / "app.stdout.log").write_text("")
        (journey / "app-data/logs/spool.log").write_text(stderr)

        log = self.collect("--test-artifacts", str(self.build / "test-artifacts"))

        exported = self.output / "app-journey-LgWdXC"
        self.assertEqual(sorted(path.name for path in exported.glob("*")),
                         ["app.stderr.log", "app.stdout.log", "spool.log"])
        for name in ("app.stderr.log", "spool.log"):
            text = (exported / name).read_text()
            self.assertIn("player: start requested", text)
            for secret in secrets:
                self.assertNotIn(secret, text)
        self.assertIn("app-journey-LgWdXC: last 25 lines of app.stderr.log", log)
        self.assertIn("  | player: start requested", log)
        self.assertNotIn("player: line 10\n", log)
        for secret in secrets:
            self.assertNotIn(secret, log)

    def test_simulator_summary_prints_a_report_the_driver_copied_twice_once(self):
        diagnostics = self.root / "diagnostics"
        report = ips("Spool", T0, ("__pthread_kill", "abort", "Spool::PlayerController::startPlayback()"))
        for capture in ("e2e/app-journey-attempt-1", "e2e/app-journey-attempt-2"):
            (diagnostics / capture).mkdir(parents=True)
            (diagnostics / capture / "Spool-2026-12-17-194846.ips").write_text(report)

        stdout = io.StringIO()
        with redirect_stdout(stdout):
            self.assertEqual(crash_reports.main(["summarize", str(diagnostics)]), 0)

        log = stdout.getvalue()
        self.assertEqual([line for line in log.splitlines() if line.startswith("Spool crashed:")],
                         ["Spool crashed: EXC_CRASH SIGABRT at 19:48:46 UTC (captured in e2e/app-journey-attempt-1)"])
        self.assertIn("Spool::PlayerController::startPlayback() + 8", log)


if __name__ == "__main__":
    unittest.main()
