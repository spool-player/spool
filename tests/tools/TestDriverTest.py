#!/usr/bin/env python3
"""Exercise phase scheduling and native device receipt/report boundaries."""
import copy
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, call, patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

from apple import simulator


class TestPhaseDriver(unittest.TestCase):
    def test_failure_never_short_circuits_or_overlaps_phases(self):
        with tempfile.TemporaryDirectory(prefix="spool-phase-contract-") as directory:
            root = Path(directory)
            source = root / "source"
            build = root / "build"
            source.mkdir()
            workload = source / "workload.py"
            workload.write_text('''import pathlib, sys, time
root = pathlib.Path(sys.argv[1])
case = sys.argv[2]
if case == "slow":
    (root / "slow-started").write_text("started")
    time.sleep(0.3)
    (root / "slow-finished").write_text("finished")
    sys.exit(0)
if case == "fail":
    (root / "failure-finished").write_text("failed")
    sys.exit(1)
assert (root / "slow-finished").is_file(), "e2e started before slow traditional selector finished"
assert (root / "failure-finished").is_file(), "e2e started before failed traditional selector finished"
(root / "e2e-finished").write_text("ran despite traditional failure")
sys.exit(2)
''', encoding="utf-8")
            # Use CMake's own quoting and real multi-config CTest scheduling,
            # not a replacement ctest or a copy of the driver's phase decision.
            cmake = ["cmake_minimum_required(VERSION 3.22)", "project(PhaseContract NONE)", "enable_testing()"]
            for name, phase in (("slow", "traditional"), ("fail", "traditional"), ("gui", "e2e")):
                cmake.extend([
                    f'add_test(NAME {name} COMMAND [[{sys.executable}]] [[{workload}]] [[{root}]] {name})',
                    f'set_tests_properties({name} PROPERTIES LABELS {phase})',
                ])
            (source / "CMakeLists.txt").write_text("\n".join(cmake) + "\n", encoding="utf-8")
            # Force configuration selection on every host, including Linux:
            # an omitted --config must not pass via a single-config generator.
            configured = subprocess.run(["cmake", "-G", "Ninja Multi-Config",
                                         "-S", str(source), "-B", str(build)],
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            self.assertEqual(configured.returncode, 0, configured.stdout)
            # This is a scheduler fixture, not a graphical workload; device
            # suites likewise own their graphics instead of a host Weston session.
            (build / "spool-device-tests.json").write_text('{"format":1}\n', encoding="utf-8")
            result = subprocess.run([sys.executable, str(ROOT / "tools/run-tests.py"),
                                     "--build-dir", str(build), "--workers", "2", "--config", "Release"],
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertTrue((root / "e2e-finished").is_file(), result.stdout)
            journal = json.loads((build / "test-phases.json").read_text(encoding="utf-8"))
            self.assertEqual([row["phase"] for row in journal["phases"]], ["traditional", "e2e"])
            self.assertTrue(all(row["exitCode"] != 0 for row in journal["phases"]))
            self.assertLessEqual(journal["phases"][0]["finished"], journal["phases"][1]["started"])
            self.assertTrue((root / "slow-finished").is_file(), result.stdout)
            self.assertTrue((root / "failure-finished").is_file(), result.stdout)


class TestSimulatorRecovery(unittest.TestCase):
    def setUp(self):
        self.sim = simulator.Simulator("device-id", "ios")
        self.executable = Path("/simulator/test.app/test")
        self.timeout = subprocess.TimeoutExpired(["xcrun", "simctl", "launch"], 120, output=b"")
        self.success = subprocess.CompletedProcess([], 0, "test.bundle: 123\n")

    def launch(self, started=lambda: False):
        return self.sim.launch("test.bundle", self.executable, ["--list"], 180, observed=started)

    def test_boot_verifies_a_running_home_screen_and_application_registry(self):
        with (patch.object(self.sim, "call", side_effect=[
                subprocess.CompletedProcess([], 0, "Finished"),
                subprocess.CompletedProcess([], 0, "- 0 com.apple.SpringBoard\n"),
                subprocess.CompletedProcess([], 0, "12 0 com.apple.SpringBoard\n"),
                subprocess.CompletedProcess([], 0, "{}")]) as run,
              patch.object(simulator.time, "monotonic", return_value=100),
              patch.object(simulator.time, "sleep") as sleep):
            self.sim.wait_ready()
        self.assertEqual(run.call_args_list, [call("bootstatus", "-b", timeout=480),
                                             call("spawn", "launchctl", "list", timeout=30),
                                             call("spawn", "launchctl", "list", timeout=30),
                                             call("listapps", timeout=30)])
        sleep.assert_called_once_with(1)

    def test_container_timeout_recovers_service_and_reboots_before_retrying(self):
        with tempfile.TemporaryDirectory() as path, patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1"}):
            steps = Mock()
            steps.run.side_effect = [subprocess.TimeoutExpired(["get_app_container"], 30),
                                     self.success, subprocess.CompletedProcess([], 0, path)]
            with (patch.object(self.sim, "call", steps.run), patch.object(self.sim, "wait_ready", steps.ready),
                  patch.object(simulator, "restart_service", steps.restart)):
                self.assertEqual(self.sim.container("test.bundle", "app"), Path(path))
        self.assertEqual(steps.mock_calls, [call.run("get_app_container", "test.bundle", "app"), call.restart(),
                                           call.run("shutdown", check=False, timeout=60), call.ready(),
                                           call.run("get_app_container", "test.bundle", "app")])

    def test_silent_launch_retries_once_after_correlated_control_plane_timeout(self):
        for second in (self.success, self.timeout):
            with (self.subTest(second=type(second)),
                  patch.object(simulator, "console_launch", side_effect=[self.timeout, second]) as launch,
                  patch.object(self.sim, "call", side_effect=self.timeout) as probe,
                  patch.object(simulator, "consumer_seen", return_value=False) as consumer,
                  patch.object(self.sim, "recover") as recover):
                if isinstance(second, Exception):
                    with self.assertRaises(subprocess.TimeoutExpired):
                        self.launch()
                else:
                    self.assertIs(self.launch(), self.success)
                self.assertEqual(launch.call_count, 2)
                probe.assert_called_once_with("get_app_container", "test.bundle", "app", timeout=15)
                self.assertEqual(consumer.call_count, 2)
                recover.assert_called_once()

    def test_evidence_published_during_recovery_prevents_relaunch(self):
        with (patch.object(simulator, "console_launch", side_effect=self.timeout) as launch,
              patch.object(self.sim, "call", side_effect=self.timeout), patch.object(self.sim, "recover") as recover,
              patch.object(simulator, "consumer_seen", side_effect=[False, True])):
            with self.assertRaises(subprocess.TimeoutExpired):
                self.launch()
            launch.assert_called_once()
            recover.assert_called_once()

    def test_observed_consumer_timeout_cannot_relaunch(self):
        console = subprocess.TimeoutExpired([], 180, output=b"test.bundle: 123\n")
        running = subprocess.TimeoutExpired([], 180)
        running.consumer_started = True
        for error, started in ((console, False), (running, False), (self.timeout, True)):
            with (self.subTest(error=error, started=started),
                  patch.object(simulator, "console_launch", side_effect=error) as launch,
                  patch.object(self.sim, "call") as probe, patch.object(self.sim, "recover") as recover):
                with self.assertRaises(subprocess.TimeoutExpired) as failure:
                    self.launch(lambda: started)
                self.assertIs(failure.exception, error)
                launch.assert_called_once()
                probe.assert_not_called()
                recover.assert_not_called()

    def test_responsive_control_plane_or_native_process_evidence_vetoes_retry(self):
        for probe, seen in ((self.success, False), (self.timeout, True)):
            with (self.subTest(probe=probe, seen=seen),
                  patch.object(simulator, "console_launch", side_effect=self.timeout) as launch,
                  patch.object(self.sim, "call", side_effect=[probe]),
                  patch.object(simulator, "consumer_seen", return_value=seen),
                  patch.object(self.sim, "recover") as recover):
                with self.assertRaises(subprocess.TimeoutExpired):
                    self.launch()
                launch.assert_called_once()
                recover.assert_not_called()

    def test_native_crash_and_failure_codes_pass_through_once(self):
        for code in (-6, 1):
            result = subprocess.CompletedProcess([], code, "test.bundle: 123\n")
            with (self.subTest(code=code), patch.object(simulator, "console_launch", return_value=result) as launch,
                  patch.object(self.sim, "recover") as recover):
                self.assertIs(self.launch(), result)
                launch.assert_called_once()
                recover.assert_not_called()

    def test_container_rejection_and_recovery_failure_do_not_retry(self):
        rejected = subprocess.CalledProcessError(2, ["get_app_container"])
        for initial in (rejected, self.timeout):
            with (self.subTest(initial=initial), patch.object(self.sim, "call", side_effect=initial) as run,
                  patch.object(self.sim, "recover", side_effect=RuntimeError("unready")) as recover):
                with self.assertRaises(subprocess.CalledProcessError if initial is rejected else RuntimeError):
                    self.sim.container("test.bundle", "app")
                run.assert_called_once()
                self.assertEqual(recover.call_count, int(initial is self.timeout))


class TestSimulatorCrashReport(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.adapter = runpy.run_path(str(ROOT / "tools/run-device-tests.py"))

    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="spool-crash-contract-")
        self.addCleanup(directory.cleanup)
        self.report = Path(directory.name) / "spool-tests.ips"
        self.launch = {
            "pid": 1234, "bundle": "com.sachk.spool.tests",
            "device": "12345678-1234-1234-1234-123456789abc",
            "appPath": "/Users/runner/Library/Developer/CoreSimulator/Devices/"
                       "12345678-1234-1234-1234-123456789abc/data/Containers/Bundle/Application/"
                       "87654321-4321-4321-4321-cba987654321/spool-tests.app",
            "executable": "spool-tests",
            "binaryIdentities": [["abcdef01-2345-6789-abcd-ef0123456789", "arm64"]],
            "started": 1780000000.0, "finished": 1780000002.0,
        }
        self.metadata = {"bundleID": "com.sachk.spool.tests", "bug_type": "309"}
        self.payload = {
            "pid": 1234, "bundleInfo": {"CFBundleIdentifier": "com.sachk.spool.tests"},
            "procPath": "/Users/runner/*/spool-tests.app/spool-tests",
            "coalitionName": "com.apple.CoreSimulator.SimDevice.12345678-1234-1234-1234-123456789abc",
            "captureTime": "2026-05-28 20:26:41.000 +0000",
            "usedImages": [{"source": "P", "name": "spool-tests", "arch": "arm64",
                            "uuid": "abcdef01-2345-6789-abcd-ef0123456789"}],
        }

    def match(self, payload, metadata=None):
        self.report.write_text(json.dumps(self.metadata if metadata is None else metadata)
                               + "\n" + json.dumps(payload), encoding="utf-8")
        os.utime(self.report, (self.launch["finished"], self.launch["finished"]))
        return self.adapter["matching_simulator_report"](self.report, self.launch)

    def test_privacy_redacted_report_requires_installed_binary_and_simulator(self):
        self.assertIsNotNone(self.match(self.payload))
        changes = [
            {"pid": 1235},
            {"bundleInfo": {"CFBundleIdentifier": "com.sachk.spool.e2e-tests"}},
            {"coalitionName": "com.apple.CoreSimulator.SimDevice.other"},
            {"procPath": "/Users/runner/*/other.app/spool-tests"},
            {"procPath": "/Users/runner/other/spool-tests.app/spool-tests"},
            {"captureTime": "2026-05-28 20:26:43.000 +0000"},
            {"usedImages": []},
        ]
        for field, value in (("uuid", "abcdef01-2345-6789-abcd-ef0123456788"),
                             ("arch", "x86_64"), ("source", "S"), ("name", "other")):
            images = copy.deepcopy(self.payload["usedImages"])
            images[0][field] = value
            changes.append({"usedImages": images})
        for change in changes:
            with self.subTest(change=change):
                self.assertIsNone(self.match({**self.payload, **change}))
        self.assertIsNone(self.match(self.payload, {"bundleID": "other", "bug_type": "309"}))

    def test_unredacted_report_keeps_exact_installed_path_and_launch_window(self):
        payload = {**self.payload, "procPath": self.launch["appPath"] + "/spool-tests"}
        self.assertIsNotNone(self.match(payload))
        self.assertIsNone(self.match({**payload, "procPath": payload["procPath"].replace(
            self.launch["device"], "other")}))
        self.assertIsNone(self.match({**payload, "captureTime": "2026-05-28 20:26:39.000 +0000"}))


    def test_matched_report_export_keeps_offsets_but_not_private_report_strings(self):
        payload = copy.deepcopy(self.payload)
        private = "private-report-content-must-not-be-exported"
        payload.update(faultingThread=0, threads=[{"frames": [
            {"imageIndex": 0, "imageOffset": 42, "symbol": private}]}],
            lastExceptionBacktrace=[{"imageIndex": 0, "imageOffset": 43, "symbol": private}],
            asi={"messages": [private]})
        payload["usedImages"][0]["path"] = private
        matched = self.match(payload)
        self.assertIsNotNone(matched)
        exported = self.adapter["native_report_fields"](matched)
        self.assertEqual(exported["frames"], [{"imageIndex": 0, "imageOffset": 42}])
        self.assertEqual(exported["lastExceptionFrames"], [{"imageIndex": 0, "imageOffset": 43}])
        self.assertNotIn(private, json.dumps(exported))

    def test_android_product_crash_export_keeps_only_allowed_modules_and_offsets(self):
        private = self.report.parent / "private"
        journey = private / "app-journey-test"
        journey.mkdir(parents=True)
        frame = {"module": "libspool_x86_64.so", "offset": "a42", "symbol": "private value"}
        evidence = {
            "platform": "android", "pid": 1234, "signal": 6,
            "abortKind": "destroyed-mutex",
            "frames": [frame, {"module": "/private/libc.so", "offset": "10"},
                       {"module": "libmpv.so", "offset": "21"},
                       {"module": "libc.so", "offset": "private value"}],
        }
        (journey / "mobile-crash-evidence.json").write_text(json.dumps(evidence))
        destination = self.report.parent / "public"
        self.adapter["export_attempt"](private, destination, {"status": "crashed", "signal": 6})
        exported = json.loads((destination / "mobile-crash-evidence.json").read_text())
        self.assertEqual(exported, {"platform": "android", "pid": 1234, "signal": 6,
                                    "abortKind": "destroyed-mutex",
                                    "frames": [{"module": "libspool_x86_64.so", "offset": "a42"},
                                               {"module": "libmpv.so", "offset": "21"}]})

    def test_pause_failure_export_keeps_only_numeric_mpv_end_diagnostics(self):
        private = self.report.parent / "private"
        private.mkdir()
        pause = ("app-journey-pause: observations=1, timeouts=0, position_sample_age_ms=-1, "
                 "mpv_event_age_ms=768, pause_request_age_ms=4190, mpv_end_reason=4, mpv_end_error=-11")
        (private / "host-controller-private.log").write_text(
            f"{pause}\n{pause} extra=/private/path\n{pause.replace('=-11', '=private')}\n")
        destination = self.report.parent / "public"
        self.adapter["export_attempt"](private, destination, {"status": "failed", "exitCode": 1})
        self.assertEqual((destination / "attempt.log").read_text().splitlines(), [
            "status=failed", "exitCode=1", pause,
        ])


if __name__ == "__main__":
    unittest.main()
