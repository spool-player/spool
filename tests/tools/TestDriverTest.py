#!/usr/bin/env python3
"""Exercise phase scheduling and native device receipt/report boundaries."""
from contextlib import redirect_stderr, redirect_stdout
import copy
import io
import json
import os
from pathlib import Path
import plistlib
import runpy
import signal
import subprocess
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import MagicMock, Mock, call, patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

from apple import simulator


def setUpModule():
    # Each fixture drives its own fresh suite, even inside a resumed CTest run.
    environment = patch.dict(os.environ)
    environment.start()
    unittest.addModuleCleanup(environment.stop)
    os.environ.pop("SPOOL_TEST_RESUME", None)
    os.environ.pop("SPOOL_TEST_RETRY_FAILED", None)


class TestPhaseDriver(unittest.TestCase):
    def test_retry_only_failed_tests_serially_before_the_next_phase(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            (build / "spool-device-tests.json").touch()  # no host display for this fixture
            workload = build / "workload.py"
            workload.write_text('''import json, os, pathlib, sys, time
name = sys.argv[1]
retry = os.environ["SPOOL_TEST_RETRY_FAILED"] == "1"
# A file each: on Windows two programs that append at once can lose a line.
pathlib.Path(f"run-{time.time_ns()}-{name}").write_text(f"{name} {int(retry)}")
if retry:
    assert os.environ["SPOOL_TEST_RESUME"] == os.environ["SPOOL_TEST_WORKERS"] == "1"
if name == "traditional-native":
    rows = {"already-passed": {"status": "passed"}, "flaky": {"status": "passed" if retry else "failed"}}
    if os.environ["CASE"] == "crash":
        rows["fatal"] = {"status": "crashed"}
    pathlib.Path("traditional-results.json").write_text(json.dumps({"results": rows}))
    sys.exit(0 if retry and "fatal" not in rows else 1)
if name == "gui":
    sys.exit(1 if not retry or os.environ["CASE"] == "persistent" else 0)
''', encoding="utf-8")
            tests = []
            for name, phase in (("pass", "traditional"), ("traditional-native", "traditional"), ("gui", "e2e")):
                tests.extend([f'add_test({name} [[{sys.executable}]] [[{workload}]] {name})',
                              f'set_tests_properties({name} PROPERTIES LABELS {phase})'])
            (build / "CTestTestfile.cmake").write_text("\n".join(tests), encoding="utf-8")
            summary = build / "summary"
            for case, expected in (("recovered", 0), ("persistent", 1), ("crash", 1)):
                for run in build.glob("run-*"):
                    run.unlink()
                summary.write_text("")
                result = subprocess.run([sys.executable, str(ROOT / "tools/run-tests.py"), "--build-dir", directory,
                                         "--workers", "3", "--retry-once"], timeout=30, text=True,
                                        env=dict(os.environ, CASE=case, GITHUB_STEP_SUMMARY=str(summary)),
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                self.assertEqual(result.returncode, expected, result.stdout)
                runs = [run.read_text() for run in sorted(build.glob("run-*"))]
                self.assertCountEqual(runs[:2], ["pass 0", "traditional-native 0"])
                self.assertEqual(runs[2:], ["traditional-native 1", "gui 0", "gui 1"])
                warnings = "\n".join(line for line in result.stdout.splitlines() if line.startswith("::warning::"))
                for report in (warnings, summary.read_text()):
                    self.assertIn("flaky", report)
                    self.assertIn("gui", report)
                    self.assertNotIn("already-passed", report)
                    if case == "crash":
                        self.assertIn("fatal crashed, not repeated", report)
                        self.assertNotRegex(report, "Retrying.*fatal")
                for phase in ("traditional", "e2e"):
                    self.assertTrue((build / f"Testing/Temporary/LastTest-{phase}.log").is_file())

    def test_native_default_is_independent_of_ctest_budget(self):
        driver = runpy.run_path(str(ROOT / "tools/run-tests.py"))
        with tempfile.TemporaryDirectory() as directory:
            (Path(directory) / "CTestTestfile.cmake").touch()
            for cores, override, expected in ((4, [], None), (2, [], "2"), (4, ["--workers", "3"], "3")):
                argv = ["run-tests.py", "--build-dir", directory, "--phase", "traditional", *override]
                with (
                    self.subTest(cores=cores, override=override),
                    patch.object(sys, "argv", argv),
                    patch.object(sys, "platform", "linux"),
                    patch.object(os, "sched_getaffinity", return_value=set(range(cores)), create=True),
                    patch.dict(os.environ, SPOOL_TEST_WORKERS="27"),
                    patch("shutil.which", return_value="ctest"),
                    patch("subprocess.run") as run,
                ):
                    run.return_value.returncode = 0
                    self.assertEqual(driver["main"](), 0)
                    command = run.call_args.args[0]
                    self.assertEqual(command[command.index("--parallel") + 1], override[-1] if override else str(cores))
                    self.assertEqual(run.call_args.kwargs["env"].get("SPOOL_TEST_WORKERS"), expected)

    def test_failure_never_short_circuits_or_overlaps_phases(self):
        with tempfile.TemporaryDirectory(prefix="spool-phase-contract-") as directory:
            root = Path(directory)
            source = root / "source"
            build = root / "build"
            source.mkdir()
            workload = source / "workload.py"
            workload.write_text('''import os, pathlib, sys, time
root = pathlib.Path(sys.argv[1])
case = sys.argv[2]
if os.name == "posix":
    runtime = pathlib.Path(os.environ["XDG_RUNTIME_DIR"])
    assert runtime == pathlib.Path(os.environ["TMPDIR"])
    assert runtime.is_dir() and not runtime.stat().st_mode & 0o077
    assert len(bytes(runtime)) < 60
    assert os.environ["PULSE_SERVER"] == f"unix:{runtime}/no-sound"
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
            inherited = root / ("long-runtime-" * 8)
            inherited.mkdir()
            result = subprocess.run([sys.executable, str(ROOT / "tools/run-tests.py"),
                                     "--build-dir", str(build), "--workers", "2", "--config", "Release"],
                                    env=dict(os.environ, TMPDIR=str(inherited), XDG_RUNTIME_DIR=str(inherited)),
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertTrue((root / "e2e-finished").is_file(), result.stdout)
            journal = json.loads((build / "test-phases.json").read_text(encoding="utf-8"))
            self.assertEqual([row["phase"] for row in journal["phases"]], ["traditional", "e2e"])
            self.assertTrue(all(row["exitCode"] != 0 for row in journal["phases"]))
            self.assertLessEqual(journal["phases"][0]["finished"], journal["phases"][1]["started"])
            self.assertTrue((root / "slow-finished").is_file(), result.stdout)
            self.assertTrue((root / "failure-finished").is_file(), result.stdout)


class ProbeClock:
    def __init__(self):
        self.now = 100
        self.sleeps = []

    def monotonic(self):
        return self.now

    time = monotonic

    def sleep(self, delay):
        self.sleeps.append(delay)
        self.now += delay

    def expire(self, argv, timeout):
        self.now += timeout
        raise subprocess.TimeoutExpired(argv, timeout)


class TestSimulatorRecovery(unittest.TestCase):
    def setUp(self):
        env_patch = patch.dict(os.environ, {}, clear=False)
        env_patch.start()
        self.addCleanup(env_patch.stop)
        os.environ.pop("RUNNER_ENVIRONMENT", None)
        self.sim = simulator.Simulator("d9da6b6f-a9a0-4109-bcd0-6c766c47422b", "ios")
        self.listing = [*self.sim.prefix, "list", "devices", "--json"]
        self.executable = Path("/simulator/test.app/test")
        self.timeout = subprocess.TimeoutExpired(["xcrun", "simctl", "launch"], 120, output=b"")
        self.success = subprocess.CompletedProcess([], 0, "test.bundle: 123\n")

    def device_listing(self, state):
        return subprocess.CompletedProcess(self.listing, 0, json.dumps({"devices": {"runtime": [
            {"udid": "00000000-0000-0000-0000-000000000000", "state": "Shutdown"},
            {"udid": self.sim.device.upper(), "state": state},
        ]}}))

    def launch(self, started=lambda: False):
        return self.sim.launch("test.bundle", self.executable, ["--list"], 180, observed=started)

    private_container = "/private/CoreSimulator/Containers/Data/application/fixture/receipt.json"
    private_nonce = "fixture-private-receipt-nonce"

    def timed_out(self, operation, seconds, **kwargs):
        return subprocess.TimeoutExpired(["/private/xcrun", "simctl", operation, self.sim.device,
                                          "--receipt", self.private_container, "--nonce", self.private_nonce],
                                         seconds, **kwargs)

    def assert_timeout_redacted(self, stdout, stderr):
        for marker in (self.sim.device, self.private_container, self.private_nonce, "/private/xcrun"):
            self.assertNotIn(marker, stdout.getvalue() + stderr.getvalue())

    def keyboard_daemon(self, kickstart, samples, printed=""):
        clock = ProbeClock()
        kbd = "/Library/Developer/CoreSimulator/Volumes/iOS 26.1.simruntime/RuntimeRoot/System/Library/TextInput/kbd"

        def run(argv, *, timeout, check=True):
            if argv[0] == "ps":
                return subprocess.CompletedProcess(argv, 0, samples.pop(0).replace("KBD", kbd) + "\n")
            if "print" in argv:
                return subprocess.CompletedProcess(argv, 0 if printed else 113, printed)
            return kickstart

        # launchd_sim names the domain by the host uid; Windows has no getuid.
        with (patch.object(simulator, "time", clock), patch.object(simulator, "command", side_effect=run) as calls,
              patch.object(simulator.os, "getuid", return_value=501, create=True)):
            return self.sim.start_keyboard_daemon(), calls.call_args_list

    def test_keyboard_daemon_is_ready_once_kbd_is_exec_and_idle(self):
        # The kickstarted PID runs xpcproxy_sim until it execs kbd: 16 s on
        # the loaded runner of 2026-12-09. A PID alone is not a ready kbd.
        outcome, calls = self.keyboard_daemon(subprocess.CompletedProcess([], 0, "45073\n"), [
            "Ss 0:00.01 /Library/Developer/CoreSimulator/xpcproxy_sim",
            "R 0:00.40 KBD", "S 0:00.61 KBD", "S 0:00.61 KBD"])
        self.assertEqual(outcome, "ready after 3000 ms (pid 45073, exec at 1000 ms)")
        self.assertEqual(calls[0], call([*self.sim.prefix, "spawn", self.sim.device, "launchctl", "kickstart", "-p",
                                         "user/501/com.apple.TextInput.kbd"], check=False, timeout=90))
        self.assertEqual(calls[1], call(["ps", "-o", "stat=", "-o", "time=", "-o", "comm=", "-p", "45073"],
                                        check=False, timeout=10))

    def test_keyboard_daemon_that_does_not_come_up_is_reported_not_raised(self):
        outcome, calls = self.keyboard_daemon(subprocess.CompletedProcess([], 113, "Could not find service\n"), [])
        self.assertEqual(outcome, "not started after 0 ms: launchctl kickstart exited 113")
        self.assertEqual(len(calls), 2)
        outcome, _ = self.keyboard_daemon(subprocess.CompletedProcess([], 0, "45073\n"),
                                          ["Ss 0:00.01 /Library/Developer/CoreSimulator/xpcproxy_sim"] * 120)
        self.assertEqual(outcome, "pid 45073 not exec'd after 120000 ms")

    def test_keyboard_daemon_started_during_the_build_is_found_idle_at_once(self):
        # The early boot started kbd; kickstart may not print a running PID.
        for kickstart in (subprocess.CompletedProcess([], 0, ""), subprocess.CompletedProcess([], 37, "")):
            with self.subTest(kickstart.returncode):
                outcome, calls = self.keyboard_daemon(kickstart, ["S 0:00.61 KBD", "S 0:00.61 KBD"],
                                                      printed="\tstate = running\n\tpid = 45073\n")
                self.assertEqual(outcome, "ready after 1000 ms (pid 45073, exec at 0 ms)")
                self.assertEqual(calls[1], call([*self.sim.prefix, "spawn", self.sim.device, "launchctl", "print",
                                                 "user/501/com.apple.TextInput.kbd"], check=False, timeout=30))

    def test_boot_verifies_a_running_home_screen_and_application_registry(self):
        clock = ProbeClock()
        with (patch.object(simulator, "command", side_effect=[
                subprocess.CompletedProcess([], 0, "Finished"),
                subprocess.CompletedProcess([], 0, "- 0 com.apple.SpringBoard\n"),
                subprocess.CompletedProcess([], 0, "12 0 com.apple.SpringBoard\n"),
                subprocess.CompletedProcess([], 0, "{}")]) as run,
              patch.object(simulator, "time", clock)):
            self.sim.wait_ready()
        jobs = [*self.sim.prefix, "spawn", self.sim.device, "launchctl", "list"]
        self.assertEqual(run.call_args_list, [call([*self.sim.prefix, "bootstatus", self.sim.device, "-b"], timeout=480),
                                             call(jobs, check=False, timeout=90),
                                             call(jobs, check=False, timeout=90),
                                             call([*self.sim.prefix, "listapps", self.sim.device], check=False, timeout=90)])
        self.assertEqual(clock.sleeps, [1])

    def test_cold_boot_listapps_timeout_does_not_trigger_recovery(self):
        clock = ProbeClock()
        sim = simulator.Simulator(self.sim.device, "ios", xcrun="/private/xcrun")
        attempts = []

        def run(argv, *, timeout, check=True):
            if argv[2] == "bootstatus":
                return subprocess.CompletedProcess(argv, 0, "Finished")
            if argv[2] == "spawn":
                return subprocess.CompletedProcess(argv, 0, "12 0 com.apple.SpringBoard\n")
            self.assertEqual(argv[2], "listapps")
            attempts.append(timeout)
            if len(attempts) == 1:
                clock.now += timeout
                raise subprocess.TimeoutExpired(argv, timeout, output=self.private_container, stderr=self.private_nonce)
            self.assertGreater(timeout, 45)
            clock.now += 45  # Slower than the old 30-second limit, even on retry.
            return subprocess.CompletedProcess(argv, 0, "{}")

        with (patch.object(simulator, "time", clock), patch.object(simulator, "command", side_effect=run),
              redirect_stdout(io.StringIO()) as log, redirect_stderr(io.StringIO()) as errors):
            recover = Mock()
            simulator.retry_timeout("simulator boot readiness", sim.wait_ready, recover)
        recover.assert_not_called()
        self.assertEqual(attempts, [90, 90])
        self.assertEqual(clock.sleeps, [1])
        self.assertIn("(simctl listapps) timed out after 90s", log.getvalue())
        self.assert_timeout_redacted(log, errors)

    def test_unready_registry_spends_only_the_remaining_boot_budget(self):
        clock = ProbeClock()
        attempts = []

        def run(argv, *, timeout, check=True):
            if argv[2] == "bootstatus":
                return subprocess.CompletedProcess(argv, 0, "Finished")
            if argv[2] == "spawn":
                clock.now += 190
                return subprocess.CompletedProcess(argv, 0, "12 0 com.apple.SpringBoard\n")
            self.assertEqual(argv[2], "listapps")
            attempts.append(timeout)
            clock.expire(argv, timeout)

        with (patch.object(simulator, "time", clock), patch.object(simulator, "command", side_effect=run),
              redirect_stdout(io.StringIO()), self.assertRaises(subprocess.TimeoutExpired) as failure):
            self.sim.wait_ready()
        self.assertEqual(attempts, [90, 19])
        self.assertEqual(clock.monotonic(), 400)
        self.assertEqual(failure.exception.cmd, [*self.sim.prefix, "listapps", self.sim.device])

    def test_recovery_waits_after_pkill_before_shutting_down_device(self):
        clock = ProbeClock()
        steps = Mock()
        pkill = ["/usr/bin/pkill", "-TERM", "-u", "1000", "-f",
                 r"(^|/)com\.apple\.CoreSimulator\.CoreSimulatorService$"]
        attempts = iter(["timeout", "unavailable", "Booted", "Shutdown"])

        def run(argv, *, timeout, check=True):
            if argv == self.listing:
                state = next(attempts)
                if state == "timeout":
                    clock.expire(argv, timeout)
                if state == "unavailable":
                    return subprocess.CompletedProcess(argv, 1, "service unavailable")
                return self.device_listing(state)
            return subprocess.CompletedProcess(argv, 0, "")

        steps.run.side_effect = run
        with (patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1", "RUNNER_ENVIRONMENT": "github-hosted"}),
              patch.object(os, "getuid", return_value=1000, create=True),
              patch.object(simulator, "time", clock), patch.object(simulator, "command", steps.run),
              patch.object(self.sim, "wait_ready", steps.ready), redirect_stdout(io.StringIO()) as log):
            self.sim.recover()
        self.assertEqual(steps.mock_calls, [call.run(pkill, check=False, timeout=10),
                                           *[call.run(self.listing, check=False, timeout=60)] * 3,
                                           call.run([*self.sim.prefix, "shutdown", self.sim.device], timeout=60),
                                           call.run(self.listing, check=False, timeout=15),
                                           call.ready()])
        self.assertEqual(clock.sleeps, [1, 2, 1])
        self.assertIn("xcrun simctl list devices --json timed out after 60s", log.getvalue())

    def test_recovery_polls_transitional_state_and_retries_rejected_shutdown_once(self):
        clock = ProbeClock()
        error = subprocess.CalledProcessError(2, [*self.sim.prefix, "shutdown", self.sim.device])
        with (patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1"}),
              patch.object(simulator, "time", clock), patch.object(simulator, "restart_service"),
              patch.object(self.sim, "wait_ready") as ready,
              patch.object(simulator, "command", side_effect=[
                  self.device_listing("Shutting Down"), self.device_listing("Booted"), error,
                  self.device_listing("Booted"), self.success, self.device_listing("Shutting Down"),
                  self.device_listing("Shutdown")]) as run):
            self.sim.recover()
        self.assertEqual([entry.args[0][2] for entry in run.call_args_list],
                         ["list", "list", "shutdown", "list", "shutdown", "list", "list"])
        ready.assert_called_once_with()

    def test_recovery_waits_for_shutdown_already_in_progress_without_interrupting_it(self):
        clock = ProbeClock()
        with (patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1"}),
              patch.object(simulator, "time", clock), patch.object(simulator, "restart_service"),
              patch.object(self.sim, "wait_ready") as ready,
              patch.object(simulator, "command", side_effect=[
                  self.device_listing("Shutting Down"), self.device_listing("Shutting Down"),
                  self.device_listing("Shutdown")]) as run):
            self.sim.recover()
        self.assertEqual([entry.args[0] for entry in run.call_args_list], [self.listing] * 3)
        self.assertEqual(clock.sleeps, [1, 1])
        ready.assert_called_once_with()

    def test_recovery_fails_with_shutdown_diagnostic_when_transition_stalls(self):
        clock = ProbeClock()
        with (patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1"}),
              patch.object(simulator, "time", clock), patch.object(simulator, "restart_service"),
              patch.object(self.sim, "wait_ready") as ready,
              patch.object(simulator, "command", return_value=self.device_listing("Shutting Down")),
              self.assertRaisesRegex(simulator.SimulatorStateError, "did not reach Shutdown")):
            self.sim.recover()
        self.assertEqual(clock.monotonic(), 220)
        ready.assert_not_called()

    def test_container_rejection_only_recovers_a_confirmed_owned_shutdown(self):
        argv = [*self.sim.prefix, "get_app_container", self.sim.device, "test.bundle", "data"]
        rejection = subprocess.CalledProcessError(2, argv, output="private container error")
        for isolated, state in (("1", "Shutdown"), ("1", "Booted"), ("0", "Shutdown"), ("1", None)):
            with (self.subTest(isolated=isolated, state=state),
                  patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": isolated}),
                  patch.object(self.sim, "recover") as recover,
                  patch.object(self.sim, "call", side_effect=rejection) as container,
                  patch.object(simulator, "command", side_effect=[
                      self.device_listing(state) if state else subprocess.TimeoutExpired(self.listing, 15)]) as run,
                  redirect_stdout(io.StringIO()) as log,
                  self.assertRaises(subprocess.CalledProcessError) as failure):
                self.sim.container("test.bundle", "data")
            # Even a second rejection after recovery is terminal.
            retry = isolated == "1" and state == "Shutdown"
            self.assertIs(failure.exception, rejection)
            self.assertEqual(recover.call_count, int(retry))
            self.assertEqual(container.call_count, 1 + retry)
            self.assertEqual(run.call_count, int(isolated == "1"))
            self.assertNotIn("private container error", log.getvalue())
            self.assertNotIn(self.sim.device, log.getvalue())

    def test_container_timeout_recovers_service_and_reboots_before_retrying(self):
        with tempfile.TemporaryDirectory() as path, patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1"}):
            steps = Mock()
            steps.run.side_effect = [subprocess.TimeoutExpired(["get_app_container"], 30),
                                     subprocess.CompletedProcess([], 0, path)]
            with (patch.object(self.sim, "call", steps.run), patch.object(self.sim, "wait_ready", steps.ready),
                  patch.object(simulator, "restart_service", steps.restart),
                  patch.object(simulator, "command", steps.list_devices)):
                steps.list_devices.return_value = self.device_listing("Shutdown")
                self.assertEqual(self.sim.container("test.bundle", "app"), Path(path))
        self.assertEqual(steps.mock_calls, [call.run("get_app_container", "test.bundle", "app"), call.restart(),
                                           call.list_devices(self.listing, check=False, timeout=60), call.ready(),
                                           call.run("get_app_container", "test.bundle", "app")])

    def test_smoke_uses_uppercase_canonical_created_device(self):
        with patch.dict(sys.modules, {"simulator": simulator, "diagnostics": Mock()}):
            smoke = runpy.run_path(str(ROOT / "tools/apple/smoke-simulator.py"))
        runtime = {"identifier": "com.apple.CoreSimulator.SimRuntime.iOS-26-0", "isAvailable": True, "version": "26.0"}
        device_type = {"identifier": "iphone", "name": "iPhone"}
        with patch.dict(smoke["create_simulator"].__globals__, {"command": Mock(side_effect=[
                subprocess.CompletedProcess([], 0, json.dumps({"runtimes": [runtime]})),
                subprocess.CompletedProcess([], 0, json.dumps({"devicetypes": [device_type]})),
                subprocess.CompletedProcess([], 0, self.sim.device.replace("-", "") + "\n")])}):
            created = smoke["create_simulator"]("ios", Path("output"))
        self.assertEqual(created.device, self.sim.device.upper())

    def test_smoke_reboots_between_ctest_and_product_launch_but_never_retries_missing_bundle(self):
        argv = ["/private/xcrun", "simctl", "get_app_container", self.sim.device, "test.bundle", "app"]
        rejection = subprocess.CalledProcessError(2, argv, output="private bundle diagnostics")
        with patch.dict(sys.modules, {"simulator": simulator, "diagnostics": Mock()}):
            smoke = runpy.run_path(str(ROOT / "tools/apple/smoke-simulator.py"))
        for state in ("Shutdown", "Booted"):
            with (self.subTest(state=state), tempfile.TemporaryDirectory() as path,
                  patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1"}),
                  patch.dict(smoke["run_smoke"].__globals__, {"install_bundles": Mock()}),
                  patch.object(subprocess, "run", return_value=self.success),
                  patch.object(self.sim, "wait_ready") as ready,
                  patch.object(simulator, "restart_service") as restart,
                  patch.object(simulator, "command", side_effect=[rejection, self.device_listing(state)] + (
                      [self.device_listing(state), subprocess.CompletedProcess([], 0, path)]
                      if state == "Shutdown" else []) + [self.success]),
                  patch.object(simulator, "console_launch", return_value=subprocess.CompletedProcess(
                      [], 0, "launch test: application UI rendered")) as launch,
                  redirect_stderr(io.StringIO()) as error_log, redirect_stdout(io.StringIO()) as log):
                app = Path(path)
                (app / "Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": "test.bundle",
                                                              "CFBundleExecutable": "test"}))
                recovered = state == "Shutdown"
                self.assertEqual(smoke["run_smoke"](self.sim, app, app, app), int(not recovered))
                self.assertEqual(json.loads((app / "launch-result.json").read_text()),
                                 {"application-ui-rendered": recovered})
            self.assertEqual(restart.call_count, int(recovered))
            self.assertEqual(ready.call_count, 1 + recovered)
            self.assertEqual(launch.call_count, int(recovered))
            self.assertIn("(simctl get_app_container): exit status 2", log.getvalue() + error_log.getvalue())
            for private in ("/private/xcrun", "private bundle diagnostics", self.sim.device, "test.bundle"):
                self.assertNotIn(private, log.getvalue() + error_log.getvalue())

    def test_smoke_reports_exact_timed_out_command(self):
        script = ROOT / "tools/apple/smoke-simulator.py"
        error = self.timed_out("list", 30, output=self.private_container, stderr=self.private_nonce)
        with (tempfile.TemporaryDirectory() as output, patch.dict(sys.modules, {"simulator": simulator, "diagnostics": Mock()}),
              patch.object(sys, "argv", [str(script), "ios", "Spool.app", output, "build"]),
              patch.object(simulator, "command", side_effect=error), patch.object(simulator, "restart_service"),
              redirect_stdout(io.StringIO()) as log, redirect_stderr(io.StringIO()) as errors,
              self.assertRaises(SystemExit) as failure):
            runpy.run_path(str(script), run_name="__main__")
        self.assertEqual(failure.exception.code, 1)
        self.assertEqual(errors.getvalue(), "Apple simulator smoke infrastructure failed: "
                         "TimeoutExpired (simctl list) timed out after 30s\n")
        self.assert_timeout_redacted(log, errors)

    def test_smoke_launch_and_cleanup_timeouts_are_redacted(self):
        with patch.dict(sys.modules, {"simulator": simulator, "diagnostics": Mock()}):
            smoke = runpy.run_path(str(ROOT / "tools/apple/smoke-simulator.py"))
        with (tempfile.TemporaryDirectory() as path,
              patch.dict(smoke["run_smoke"].__globals__, {"install_bundles": Mock()}),
              patch.object(subprocess, "run", return_value=self.success),
              patch.object(self.sim, "wait_ready"), patch.object(self.sim, "container", return_value=self.executable.parent),
              patch.object(self.sim, "launch", side_effect=self.timed_out("launch", 90)),
              patch.object(self.sim, "call", side_effect=[self.timed_out("terminate", 10), self.success]),
              redirect_stdout(io.StringIO()) as log, redirect_stderr(io.StringIO()) as errors):
            app = Path(path)
            (app / "Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": "test.bundle",
                                                          "CFBundleExecutable": "test"}))
            self.assertEqual(smoke["run_smoke"](self.sim, app, app, app), 1)
        self.assertIn("(simctl launch) timed out after 90s", errors.getvalue())
        self.assertIn("(simctl terminate) timed out after 10s", errors.getvalue())
        self.assert_timeout_redacted(log, errors)

    def smoke_launch(self, calls, launches=(), *, recover=None, previous_stall=False):
        with patch.dict(sys.modules, {"simulator": simulator, "diagnostics": Mock()}):
            smoke = runpy.run_path(str(ROOT / "tools/apple/smoke-simulator.py"))
        with (tempfile.TemporaryDirectory() as path,
              patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1"}),
              patch.dict(smoke["run_smoke"].__globals__, {"prepare": Mock()}),
              patch.object(self.sim, "recover", side_effect=recover) as recovery,
              patch.object(simulator, "command") as command,
              patch.object(simulator, "console_launch", side_effect=launches) as launch,
              patch.object(simulator, "consumer_seen", return_value=False),
              redirect_stdout(io.StringIO()) as log, redirect_stderr(io.StringIO()) as errors):
            app = Path(path)
            (app / "Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": "test.bundle",
                                                          "CFBundleExecutable": "test"}))
            command.side_effect = [subprocess.CompletedProcess([], 0, path) if step is None else step
                                   for step in calls]

            def run_phases(*_):
                if previous_stall:
                    (app / "traditional-infrastructure.json").write_text(json.dumps({
                        "phase": "traditional", "failure": "infrastructure: CoreSimulator control plane timed out"}))
                return int(previous_stall)

            with patch.dict(smoke["run_smoke"].__globals__, {"run_phases": run_phases}):
                self.assertEqual(smoke["run_smoke"](self.sim, app, app, app), 1)
            self.assertEqual(json.loads((app / "launch-result.json").read_text()), {"application-ui-rendered": False})
        return log.getvalue() + errors.getvalue(), launch.call_count, recovery.call_count

    def test_smoke_reports_stalled_launch_after_bounded_recovery(self):
        stalled = self.timed_out("get_app_container", 15)
        for recovery, commands, launches in (
                (None, [None, stalled, stalled], [self.timeout, self.timeout]),
                (simulator.SimulatorStateError("Apple simulator did not reach Shutdown during recovery"),
                 [None, stalled], [self.timeout])):
            with self.subTest(recovery=recovery):
                log, launch_count, recovery_count = self.smoke_launch(commands, launches, recover=recovery)
                self.assertEqual(launch_count, len(launches))
                self.assertEqual(recovery_count, 1)
                self.assertIn("application UI launch: infrastructure: CoreSimulator control plane timed out", log)
                self.assertNotIn("application UI launch: FAILED", log)

    def test_smoke_container_rejection_after_control_plane_timeout(self):
        rejection = subprocess.CalledProcessError(149, [*self.sim.prefix, "get_app_container"])
        registry_error = subprocess.CalledProcessError(149, [*self.sim.prefix, "listapps"])
        for commands, previous_stall, retries, expected_infra in (
                ([self.timed_out("get_app_container", 30), rejection], False, 1, True),
                ([rejection, self.device_listing("Booted"), registry_error], True, 0, True),
                ([rejection, self.device_listing("Booted"), self.success, self.success], True, 0, False)):
            with self.subTest(previous_stall=previous_stall, expected_infra=expected_infra):
                log, launches, recoveries = self.smoke_launch(commands, previous_stall=previous_stall)
                self.assertEqual((launches, recoveries), (0, retries))
                self.assertEqual("application UI launch: FAILED" in log, not expected_infra)
                self.assertEqual("application UI launch: infrastructure:" in log, expected_infra)

    def test_smoke_keeps_consumer_failures_and_timeouts_with_responsive_simctl(self):
        stalled = self.timed_out("get_app_container", 15)
        for commands, launches in (
                ([None, self.success], [subprocess.CompletedProcess([], -6, "test.bundle: 123\n")]),
                ([None, self.success], [subprocess.CompletedProcess([], 0, "test.bundle: 123\n")]),
                ([None, self.success, self.success, self.success], [self.timeout]),
                ([None, stalled, self.success, self.success, self.success], [self.timeout, self.timeout])):
            with self.subTest(launches=launches):
                log, launch_count, recovery_count = self.smoke_launch(commands, launches)
                self.assertEqual(launch_count, len(launches))
                self.assertEqual(recovery_count, len(launches) - 1)
                self.assertIn("application UI launch: FAILED", log)
                self.assertNotIn("application UI launch: infrastructure:", log)

    def test_timeout_detail_ignores_unrecognized_operations_and_string_commands(self):
        for error in (self.timed_out(self.private_nonce, 2.5), subprocess.TimeoutExpired(self.private_container, 2.5)):
            with self.subTest(error=type(error.cmd)):
                self.assertEqual(simulator.timeout_detail(error), "TimeoutExpired timed out after 2.5s")

    def test_silent_launch_retries_once_after_correlated_control_plane_timeout(self):
        timeout = self.timed_out("launch", 120, output=b"")
        for second in (self.success, timeout):
            with (self.subTest(second=type(second)),
                  patch.object(simulator, "console_launch", side_effect=[timeout, second]) as launch,
                  patch.object(self.sim, "call", side_effect=self.timed_out("get_app_container", 15)) as probe,
                  patch.object(simulator, "consumer_seen", return_value=False) as consumer,
                  patch.object(self.sim, "recover") as recover,
                  redirect_stdout(io.StringIO()) as log, redirect_stderr(io.StringIO()) as errors):
                if isinstance(second, Exception):
                    with self.assertRaises(subprocess.TimeoutExpired) as failure:
                        self.launch()
                    # Recovery left no consumer: CoreSimulator, not the selector.
                    self.assertTrue(simulator.control_plane_timeout(failure.exception))
                else:
                    self.assertIs(self.launch(), self.success)
                self.assertEqual(launch.call_count, 2)
                self.assertEqual(probe.call_args_list,
                                 [call("get_app_container", "test.bundle", "app", timeout=15)] *
                                 (1 + isinstance(second, Exception)))
                self.assertIn("(simctl launch) timed out after 120s; recovering", log.getvalue())
                self.assert_timeout_redacted(log, errors)
                self.assertEqual(consumer.call_count, 2 + isinstance(second, Exception))
                recover.assert_called_once()

    def test_relaunch_timeout_with_consumer_evidence_is_not_control_plane(self):
        first = self.timed_out("launch", 120, output=b"")
        hung = self.timed_out("launch", 180, output=b"selector output")
        with (patch.object(simulator, "console_launch", side_effect=[first, hung]),
              patch.object(self.sim, "call", side_effect=self.timed_out("get_app_container", 15)),
              patch.object(simulator, "consumer_seen", return_value=False),
              patch.object(self.sim, "recover"), redirect_stdout(io.StringIO()),
              self.assertRaises(subprocess.TimeoutExpired) as failure):
            self.launch()
        self.assertFalse(simulator.control_plane_timeout(failure.exception))

    def test_silent_launch_recovers_from_shutdown_race_with_mixed_case_udid(self):
        clock = ProbeClock()
        steps = Mock()
        container = [*self.sim.prefix, "get_app_container", self.sim.device, "test.bundle", "app"]
        shutdown = [*self.sim.prefix, "shutdown", self.sim.device]
        steps.console.side_effect = [self.timeout, self.success]
        steps.command.side_effect = [
            subprocess.TimeoutExpired(container, 15), self.device_listing("Booted"),
            subprocess.CalledProcessError(2, shutdown, output="Unable to shutdown device in current state: Shutdown"),
            self.device_listing("Shutdown"), self.success,
            subprocess.CompletedProcess([], 0, "12 0 com.apple.SpringBoard\n"), self.success,
        ]
        with (patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1"}),
              patch.object(simulator, "time", clock), patch.object(simulator, "restart_service", steps.restart),
              patch.object(simulator, "console_launch", steps.console),
              patch.object(simulator, "command", steps.command),
              patch.object(simulator, "consumer_seen", steps.consumer), redirect_stdout(io.StringIO())):
            steps.consumer.return_value = False
            self.assertIs(self.launch(), self.success)
        self.assertEqual([entry[0] for entry in steps.mock_calls],
                         ["console", "command", "consumer", "restart", "command", "command", "command",
                          "command", "command", "command", "consumer", "console"])
        self.assertEqual([entry.args[0][2] for entry in steps.command.call_args_list],
                         ["get_app_container", "list", "shutdown", "list", "bootstatus", "spawn", "listapps"])
        self.assertEqual(steps.console.call_args_list[0], steps.console.call_args_list[1])

    def test_silent_launch_rejection_requires_shutdown_and_no_consumer_evidence(self):
        rejection = subprocess.CalledProcessError(2, [*self.sim.prefix, "get_app_container"])
        for state, receipt_after_recovery in (("Booted", False), ("Shutdown", True), ("Shutdown", False)):
            with (self.subTest(state=state, receipt_after_recovery=receipt_after_recovery),
                  patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1"}),
                  patch.object(simulator, "command", return_value=self.device_listing(state)),
                  patch.object(self.sim, "call", side_effect=rejection),
                  patch.object(simulator, "console_launch", side_effect=[self.timeout, self.success]) as launch,
                  patch.object(simulator, "consumer_seen", return_value=False) as consumer,
                  patch.object(self.sim, "recover") as recover, redirect_stdout(io.StringIO())):
                observed = Mock(side_effect=[False, False, receipt_after_recovery])
                if state == "Shutdown" and not receipt_after_recovery:
                    self.assertIs(self.launch(observed), self.success)
                    self.assertEqual(launch.call_count, 2)
                else:
                    with self.assertRaises(subprocess.TimeoutExpired) as failure:
                        self.launch(observed)
                    self.assertIs(failure.exception, self.timeout)
                    launch.assert_called_once()
                self.assertEqual(recover.call_count, int(state == "Shutdown"))
                self.assertEqual(consumer.call_count, (2 - receipt_after_recovery) if state == "Shutdown" else 0)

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


class TestPhaseInfrastructureMarker(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.adapter = runpy.run_path(str(ROOT / "tools/run-device-tests.py"))

    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="spool-phase-marker-")
        self.addCleanup(directory.cleanup)
        self.output = Path(directory.name)
        self.marker = self.output / "traditional-infrastructure.json"

    def run_main(self, run_phase):
        argv = ["run-device-tests.py", "--platform", "ios", "--phase", "traditional",
                "--artifact-dir", str(self.output)]
        with (patch.object(sys, "argv", argv),
              patch.dict(self.adapter["main"].__globals__, {"run_phase": run_phase, "diagnostics": Mock()})):
            return self.adapter["main"]()

    @staticmethod
    def stall(operation, tagged=False):
        error = subprocess.TimeoutExpired(["xcrun", "simctl", operation, "DEVICE"], 30)
        if tagged:
            error.control_plane = True
        return error

    def test_simctl_stall_before_any_selector_outcome_marks_the_phase(self):
        for error in (self.stall("get_app_container"), self.stall("launch", tagged=True)):
            with self.subTest(error=error.cmd[2]):
                with self.assertRaises(subprocess.TimeoutExpired):
                    self.run_main(Mock(side_effect=error))
                marker = json.loads(self.marker.read_text())
                self.assertEqual(marker["phase"], "traditional")
                self.assertEqual(marker["failure"], "infrastructure: CoreSimulator control plane timed out")
                self.assertIn(f"(simctl {error.cmd[2]})", marker["detail"])
                self.assertNotIn("DEVICE", marker["detail"])

    def test_selector_outcomes_and_other_errors_never_mark_the_phase(self):
        def failed_then_stalled(args, output, state_path, results):
            results["selector"] = {"status": "failed"}
            raise self.stall("get_app_container")

        for run_phase in (Mock(side_effect=self.stall("launch")),
                          Mock(side_effect=subprocess.CalledProcessError(2, ["xcrun", "simctl", "launch"])),
                          Mock(side_effect=subprocess.TimeoutExpired(["xcrun", "dwarfdump"], 30)),
                          failed_then_stalled):
            with self.subTest(run_phase=run_phase):
                self.marker.write_text("{}")  # a stale marker never survives a new run
                with self.assertRaises(subprocess.SubprocessError):
                    self.run_main(run_phase)
                self.assertFalse(self.marker.exists())

    def test_only_startup_kills_mark_a_completed_phase(self):
        killed = {"status": "crashed", "startupKilled": True}
        for outcomes, marked in (({"a": {"status": "passed"}, "b": killed}, True),
                                 ({"a": {"status": "failed"}, "b": killed}, False),
                                 ({"a": {"status": "crashed"}}, False),
                                 ({"b": dict(killed, diagnosticFailure=True)}, False),
                                 ({"a": {"status": "passed", "diagnosticFailure": True}}, False),
                                 ({"a": {"status": "timed-out", "controlPlaneTimeout": True}}, True),
                                 ({"a": {"status": "timed-out"}}, False)):
            with self.subTest(outcomes=outcomes):
                def run_phase(args, output, state_path, results):
                    results.update(copy.deepcopy(outcomes))
                    return 1
                self.assertEqual(self.run_main(run_phase), 1)
                self.assertEqual(self.marker.exists(), marked)

    def test_only_a_listing_killed_twice_marks_the_phase(self):
        killed = self.adapter["SelectorEnumerationKilled"]("selector listing was killed twice before listing")
        with self.assertRaises(self.adapter["SelectorCrash"]):
            self.run_main(Mock(side_effect=killed))
        self.assertEqual(json.loads(self.marker.read_text()),
                         {"phase": "traditional", "failure": "infrastructure: killed before listing selectors"})
        crashed = self.adapter["SelectorCrash"]("native selector exited without a final receipt")
        with self.assertRaises(self.adapter["SelectorCrash"]):
            self.run_main(Mock(side_effect=crashed))
        self.assertFalse(self.marker.exists())

    def test_enumeration_kill_allows_fixture_setup_but_no_crash_evidence(self):
        name = self.adapter["NATIVE_DIAGNOSTIC_NAME"]
        killed = {"format": 1, "pid": 27153, "launchStarted": 1796285343.0, "launchFinished": 1796285349.8,
                  "collection": "unavailable", "launcherExitCode": 0, "crashCauses": 0,
                  "stages": [{"stage": "runner-entry"}, {"stage": "fixtures-ready"}]}
        expected = self.adapter["ENUMERATION_KILLED"]
        for change, result in (({}, expected), ({"stages": []}, expected),
                               # A listing launch is never slow enough to have hung before it was killed.
                               ({"launchFinished": 1796285343.0 + 60}, expected),
                               ({"stages": [{"stage": "selector-entry"}]}, None), ({"stages": None}, None),
                               ({"crashCauses": 1}, None), ({"collection": "matched"}, None),
                               ({"collection": "launch-unidentified"}, None),
                               ({"launcherExitCode": 1}, None), ({"pid": None}, None)):
            with self.subTest(change=change):
                (self.output / name).write_text(json.dumps(dict(killed, **change)))
                self.assertEqual(self.adapter["enumeration_kill"](self.output), result)
        (self.output / name).unlink()
        self.assertIsNone(self.adapter["enumeration_kill"](self.output))

    def test_startup_kill_requires_no_test_code_and_no_crash_evidence(self):
        name = self.adapter["NATIVE_DIAGNOSTIC_NAME"]
        before, after = self.adapter["STARTUP_KILLED"], self.adapter["RUNNER_ENTRY_KILLED"]
        # tvOS apple-media-controls, master run 47055782393: dead 1.79 s into
        # its launch with one breadcrumb, no .ips and a clean launcher exit.
        killed = {"format": 1, "pid": 27153, "launchStarted": 1796285343.0499651,
                  "launchFinished": 1796285344.843034, "collection": "unavailable", "launcherExitCode": 0,
                  "crashCauses": 0, "stages": [{"stage": "runner-entry"}]}
        entered = [{"stage": "runner-entry"}, {"stage": "fixtures-ready"}]
        for change, expected in (({}, after), ({"stages": []}, before),
                                 # Fixtures were ready: the crash handler and selectors may have run.
                                 ({"stages": entered}, None), ({"stages": [{"stage": "selector-entry"}]}, None),
                                 # Runner-entry alone, but long enough to have hung there first.
                                 ({"launchFinished": 1796285343.0499651 + 30}, None),
                                 ({"launchFinished": None}, None),
                                 ({"crashCauses": 1}, None), ({"crashCauses": None}, None),
                                 ({"stages": [], "crashCauses": 2}, None),
                                 ({"collection": "matched"}, None), ({"collection": "launch-unidentified"}, None),
                                 ({"launcherExitCode": 1}, None), ({"pid": None}, None)):
            with self.subTest(change=change):
                (self.output / name).write_text(json.dumps(dict(killed, **change)))
                self.assertEqual(self.adapter["startup_kill"](self.output), expected)
        (self.output / name).unlink()
        self.assertIsNone(self.adapter["startup_kill"](self.output))


@unittest.skipUnless(os.name == "posix", "fake simulator commands use executable scripts")
class TestJourneyControlPlane(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.adapter = runpy.run_path(str(ROOT / "tools/run-device-tests.py"))
        cls.classify = staticmethod(runpy.run_path(str(ROOT / "tools/ci/infra-failure.py"))["classify"])

    def run_journey(self, hangs, already_running=False, ownership_operation="prepare"):
        directory = tempfile.TemporaryDirectory(prefix="spool-journey-control-plane-")
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        probes = root / "probes"
        probes.write_text("")
        simctl_operation = "launch" if ownership_operation == "launch" else "spawn"
        xcrun = root / "xcrun"
        xcrun.write_text(f"""#!{sys.executable}
from pathlib import Path
import sys
import time

operation = sys.argv[2]
if operation == 'get_app_container':
    print(Path(__file__).parent)
    sys.exit(0)
if sys.argv[4:6] in (['launchctl', 'kickstart'], ['launchctl', 'print']):
    sys.exit(113)  # This simulator has no keyboard daemon to start.
if operation == 'spawn':
    assert sys.argv[4:] == ['launchctl', 'list']
elif operation != 'launch':
    sys.exit(2)
if operation == {simctl_operation!r}:
    probes = Path(__file__).with_name('probes')
    previous = len(probes.read_text().splitlines())
    with probes.open('a') as stream:
        stream.write(operation + '\\n')
    if previous < {hangs}:
        time.sleep(30)
if operation == 'spawn' and {already_running}:
    print('123 0 UIKitApplication:com.sachk.spool[test]')
""")
        controller = root / "controller"
        controller.write_text(f"""#!{sys.executable}
import json
import os
from pathlib import Path
import socket
import sys

capability = json.loads(Path(os.environ['SPOOL_E2E_DEVICE_JOURNEY_OWNER']).read_text())
request = dict(nonce=capability['nonce'], token=capability['token'], operation={ownership_operation!r},
               value=dict(arguments=['--instance=test']))
with socket.create_connection(('127.0.0.1', capability['port']), timeout=10) as peer:
    peer.sendall(json.dumps(request).encode() + b'\\n')
    with peer.makefile('rb') as stream:
        response = json.loads(stream.readline())
ok = response['ok']
if not ok:
    detail = response['error'] + (': ' + response['message'] if response.get('message') else '')
    print('app-journey: mobile journey ownership ' + request['operation'] + ' failed (' + detail + ')')
Path(sys.argv[sys.argv.index('--receipt') + 1]).write_text(json.dumps(dict(
    format=1, nonce=capability['nonce'], selector='app-journey',
    status='passed' if ok else 'failed', exitCode=int(not ok))))
sys.exit(not ok)
""")
        for executable in (xcrun, controller):
            executable.chmod(0o700)

        class IsolatedSimulator:
            device = "simulator"
            launch = None
            launches = 0

            def __init__(self, platform, phase):
                pass

            def capture(self, directory, selector):
                pass

        run_phase = self.adapter["run_phase"]
        original_command = self.adapter["command"]

        def short_simctl_timeout(arguments, **options):
            if arguments[0] == str(xcrun):
                # Only a call that is meant to hang may run out of time: a busy
                # Mac needs more than half a second to start the fake simctl.
                options["timeout"] = 2 if hangs else 30
            return original_command(arguments, **options)

        args = SimpleNamespace(platform="ios", phase="e2e", timeout=180, cleanup_regression=None)
        results = {}
        log = io.StringIO()
        with (patch.dict(os.environ, {"SPOOL_E2E_ISOLATED_DEVICE": "1", "SPOOL_TVOS_DEVICE": "simulator",
                                      "SPOOL_DEVICE_HOST_E2E": str(controller), "SPOOL_E2E_XCRUN": str(xcrun),
                                      "SPOOL_E2E_TVOS_BUNDLE": "com.sachk.spool"}),
              patch.dict(run_phase.__globals__, {"TvOS": IsolatedSimulator, "receipt": Mock(return_value=[]),
                                                "diagnostics": Mock(), "command": short_simctl_timeout}),
              redirect_stdout(log)):
            code = run_phase(args, root, root / "state.json", results)
        return code, results["app-journey"], log.getvalue(), probes.read_text().splitlines()

    def test_stalled_simctl_is_retried_and_classified_as_infrastructure(self):
        code, result, log, probes = self.run_journey(hangs=10)
        self.assertEqual(code, 1)
        self.assertEqual(result["status"], "timed-out")
        self.assertEqual(probes, ["spawn"] * 4)  # Two calls per selector attempt.
        self.assertIn("e2e/app-journey: " + self.adapter["CONTROL_PLANE_TIMEOUT"], log)
        self.assertIn("ownership prepare failed (TimeoutExpired)", log)
        self.assertEqual(self.classify(log), (True, "simulator-control-plane"))

    def test_simctl_recovers_in_the_same_journey_attempt(self):
        code, result, log, probes = self.run_journey(hangs=1)
        self.assertEqual(code, 0)
        self.assertEqual(result["status"], "passed")
        self.assertEqual(len(result["attempts"]), 1)
        self.assertEqual(probes, ["spawn", "spawn"])
        self.assertNotIn(self.adapter["CONTROL_PLANE_TIMEOUT"], log)
        # A kbd the journey could not start is reported, and the journey runs.
        self.assertIn("app-journey: ios keyboard daemon not started after", log)

    def test_non_console_launch_timeout_is_a_control_plane_stall(self):
        code, result, log, probes = self.run_journey(hangs=10, ownership_operation="launch")
        self.assertEqual(code, 1)
        self.assertEqual(result["status"], "timed-out")
        self.assertTrue(result["cleanup"]["productGone"])
        self.assertEqual(probes, ["launch"] * 4)
        self.assertIn("ownership launch failed (TimeoutExpired)", log)
        self.assertEqual(self.classify(log), (True, "simulator-control-plane"))

    def test_running_unowned_app_is_still_a_test_failure(self):
        code, result, log, probes = self.run_journey(hangs=0, already_running=True)
        self.assertEqual(code, 1)
        self.assertEqual(result["status"], "failed")
        self.assertEqual(probes, ["spawn"])
        self.assertEqual(result.get("ownershipOperation"), "prepare")
        self.assertEqual(result.get("ownershipError"),
                         "production bundle is already running; refusing unrelated app cleanup")
        self.assertIn("ownership prepare failed (RuntimeError: production bundle is already running; "
                      "refusing unrelated app cleanup)", log)
        self.assertNotIn(self.adapter["CONTROL_PLANE_TIMEOUT"], log)
        self.assertEqual(self.classify(log), (False, "test outcome: e2e/app-journey: failed"))

    def test_lost_launch_identity_exports_ownership_error_into_journey_result(self):
        code, result, log, probes = self.run_journey(hangs=0, ownership_operation="launch")
        self.assertEqual(code, 1)
        self.assertEqual(result["status"], "failed")
        self.assertEqual(probes, ["launch"])
        self.assertEqual(result.get("ownershipOperation"), "launch")
        self.assertEqual(result.get("ownershipError"),
                         "production app launch did not expose its OS process identity")
        safe = self.adapter["safe_result"](result)
        self.assertEqual(safe.get("ownershipOperation"), "launch")
        self.assertEqual(safe.get("ownershipError"),
                         "production app launch did not expose its OS process identity")
        self.assertNotIn("ownershipError", self.adapter["safe_result"]({"ownershipError": "/private/secret/path"}))
        self.assertIn("ownership launch failed (RuntimeError: production app launch did not expose "
                      "its OS process identity)", log)
        # Without a measured control-plane stall summary, lost launch identity stays a test failure.
        self.assertEqual(self.classify(log), (False, "test outcome: e2e/app-journey: failed"))
        # With diagnostics stall evidence (high load + simctl capture timeout), it classifies as infrastructure.
        with tempfile.TemporaryDirectory(prefix="spool-diag-summary-") as directory:
            diag = runpy.run_path(str(ROOT / "tools/apple/diagnostics.py"))
            root = Path(directory)
            (root / "host-top.txt").write_text(
                "Processes: 709 total, 226 running, 483 sleeping, 2997 threads\n"
                "Load Avg: 705.48, 505.34, 260.65\n"
                "CPU usage: 58.1% user, 41.98% sys, 0.0% idle\n", encoding="utf-8")
            summary = diag["summarize_capture"](root, [
                {"file": "host-top.txt", "status": 0, "seconds": 0.8},
                {"file": "simulator-launchctl.txt", "status": "timeout", "seconds": 30.1},
            ])
            self.assertEqual(summary, {"load1": 705.48, "simctlTimeouts": ["simulator-launchctl.txt"]})
        stalled_log = log.replace(
            "e2e/app-journey: failed\n",
            "e2e/app-journey: failed\n"
            "Apple simulator diagnostics summary (e2e/app-journey failed): "
            "load1=705.48 simctl_timeouts=simulator-launchctl.txt\n",
            1,
        )
        self.assertEqual(self.classify(stalled_log), (True, "simulator-launch-identity-stall"))

    def test_ci_cleanup_helpers_are_noops_outside_hosted_ci(self):
        simulator = runpy.run_path(str(ROOT / "tools/apple/simulator.py"))
        with patch.dict(os.environ, {}, clear=True):
            self.assertEqual(simulator["cleanup_stray_processes"](), [])
            self.assertFalse(simulator["shutdown_other_simulators"]())
        with (patch.dict(os.environ, {"RUNNER_ENVIRONMENT": "github-hosted", "SPOOL_E2E_ISOLATED_DEVICE": "1"}),
              patch.dict(simulator["shutdown_other_simulators"].__globals__,
                         {"command": Mock(return_value=SimpleNamespace(returncode=1))}) as env_globals):
            self.assertEqual(simulator["cleanup_stray_processes"](), [])
            self.assertTrue(simulator["shutdown_other_simulators"]())
            env_globals["command"].assert_any_call(["xcrun", "simctl", "shutdown", "all"], check=False, timeout=60)


class TestBatchedSelectors(unittest.TestCase):
    """Traditional simulator selectors share app launches; outcomes stay per selector."""

    @classmethod
    def setUpClass(cls):
        cls.adapter = runpy.run_path(str(ROOT / "tools/run-device-tests.py"))

    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="spool-batch-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        (self.root / "tmp").mkdir()

    def test_hidden_window_diagnostic_is_retained(self):
        with redirect_stdout(io.StringIO()) as output:
            self.adapter["diagnostic"]("private output\nhidden window: attached=1 released=0")
        self.assertEqual(output.getvalue(), "hidden window: attached=1 released=0\n")

    def device(self, script, console="com.sachk.spool.tests: 4242\n"):
        """A TvOS whose simulator launch writes receipts as `script(directory, nonce, names)` says."""
        device = object.__new__(self.adapter["TvOS"])
        device.bundle, device.device, device.executable = "com.sachk.spool.tests", "DEVICE", "spool-tests"
        device.container, device.app_path = self.root, str(self.root / "app")
        device.credentials = self.root / "tmp" / "tvos-credentials-result.json"
        device.binary_identities, device.launches = [], 0

        def launch(bundle, executable, arguments, timeout, *, observed, progress, env):
            names = arguments[arguments.index("--batch") + 1].split(",")
            directory = Path(arguments[arguments.index("--batch-dir") + 1])
            outcome = script(directory, arguments[arguments.index("--nonce") + 1], names)
            if isinstance(outcome, BaseException):
                raise outcome
            return subprocess.CompletedProcess([], 0, console)

        device.simulator = Mock(launch=Mock(side_effect=launch))
        return device

    @staticmethod
    def write(directory, nonce, name, status, returned=True, entered=True):
        report = {"format": 1, "nonce": nonce, "selector": name, "pid": 4242, "status": status,
                  "exitCode": {"passed": 0, "skipped": 77, "failed": 1, "running": 1}[status]}
        if returned:
            report["returned"] = True
        (directory / f"{name}.json").write_text(json.dumps(report))
        if entered:
            (directory / f"{name}.log").write_text("native stage: selector-entry\n")

    def test_one_launch_returns_every_selector_until_one_ends_the_process(self):
        cases = {
            "all pass": (lambda d, n, names: [self.write(d, n, name, "passed") for name in names] and None,
                         {"a": "passed", "b": "passed", "c": "passed"}),
            # A failed requirement exits inside b: its atexit receipt, nothing for c.
            "b exits": (lambda d, n, names: (self.write(d, n, "a", "passed"),
                                             self.write(d, n, "b", "failed", returned=False)) and None,
                        {"a": "passed", "b": "failed"}),
            "b crashes": (lambda d, n, names: (self.write(d, n, "a", "passed"), self.write(d, n, "b", "running",
                                                                                        returned=False)) and None,
                          {"a": "passed", "b": "SelectorCrash"}),
            "killed before b": (lambda d, n, names: self.write(d, n, "a", "passed") and None,
                                {"a": "passed", "b": "SelectorCrash"}),
            "nothing ran": (lambda d, n, names: None, {"a": "SelectorCrash"}),
            "b hangs": (lambda d, n, names: (self.write(d, n, "a", "passed"),
                                             self.write(d, n, "b", "running", returned=False)) and
                        subprocess.TimeoutExpired(["xcrun", "simctl", "launch"], 180),
                        {"a": "passed", "b": "TimeoutExpired"}),
        }
        for label, (script, expected) in cases.items():
            with self.subTest(label):
                device = self.device(script)
                outcomes = device.run_batch(["a", "b", "c"], 180)
                self.assertEqual({name: outcome["status"] if isinstance(outcome, dict) else type(outcome).__name__
                                  for name, (outcome, _) in outcomes.items()}, expected)
                self.assertEqual(device.launches, 1)
                last = list(outcomes)[-1]
                if last != "c":
                    self.assertEqual(device.launch["selector"], last)
                    # Only the first selector of a launch inherits the runner's breadcrumbs.
                    self.assertEqual([path.name for path in device.stage_logs],
                                     (["runner.log"] if last == "a" else []) + [f"{last}.log"])

    def test_a_crashed_selector_prints_the_cause_from_its_own_batch_log(self):
        cause = "spool-test-crash: uncaught exception of type std::runtime_error: module_unavailable"

        def crash(directory, nonce, names):
            self.write(directory, nonce, "a", "passed")
            self.write(directory, nonce, "b", "running", returned=False)
            with (directory / "b.log").open("a") as log:
                log.write(cause + "\n")
        # No launch PID line: skip the wait for a matching .ips report.
        device = self.device(crash, console="")
        # A batch never writes the per-launch log; an earlier --list or
        # --child launch can leave one behind with someone else's cause.
        device.receipt = str(self.root / "tmp" / "spool-test-receipt.json")
        Path(device.receipt + ".log").write_text("spool-test-crash: uncaught exception of type std::logic_error\n")
        outcome, _ = device.run_batch(["a", "b", "c"], 180)["b"]
        self.assertIsInstance(outcome, self.adapter["SelectorCrash"])
        output = self.root / "attempt"
        output.mkdir()
        with redirect_stdout(io.StringIO()) as printed:
            device.collect_native_diagnostic(output, "b")
        self.assertEqual(printed.getvalue().splitlines(), [f"b: {cause}"])

    def test_a_launch_killed_before_test_code_is_a_startup_kill_and_any_crash_evidence_is_not(self):
        crash = "spool-test-crash: fatal signal SIGSEGV"

        def runner(*stages):
            def script(directory, nonce, names):
                (directory / "runner.log").write_text("".join(f"native stage: {stage}\n" for stage in stages))
            return script

        def between(directory, nonce, names):
            # a returned; the process faulted before b's receipt, still writing to a's log.
            runner("runner-entry", "fixtures-ready")(directory, nonce, names)
            self.write(directory, nonce, "a", "passed")
            with (directory / "a.log").open("a") as log:
                log.write(crash + "\n")

        no_clock = SimpleNamespace(time=self.adapter["time"].time, sleep=lambda _: None,
                                   monotonic=iter(range(0, 10 ** 6, 10)).__next__)
        cases = (("killed before runner-entry", runner(), "a", self.adapter["STARTUP_KILLED"], []),
                 ("killed right after runner-entry", runner("runner-entry"), "a",
                  self.adapter["RUNNER_ENTRY_KILLED"], []),
                 ("fixtures were ready", runner("runner-entry", "fixtures-ready"), "a", None, []),
                 ("fault between batched selectors", between, "b", None, [f"b: {crash}"]))
        for label, script, ending, expected, printed in cases:
            with self.subTest(label):
                device = self.device(script)
                outcome, _ = device.run_batch(["a", "b"], 180)[ending]
                self.assertIsInstance(outcome, self.adapter["SelectorCrash"])
                output = self.root / label
                output.mkdir()
                # No .ips report exists; skip the wait for one.
                with (patch.dict(device.collect_native_diagnostic.__globals__, {"time": no_clock}),
                      redirect_stdout(io.StringIO()) as log):
                    device.collect_native_diagnostic(output, ending)
                self.assertEqual(log.getvalue().splitlines(), printed)
                self.assertEqual(self.adapter["startup_kill"](output), expected)

    def test_stale_or_invalid_receipts_never_count(self):
        def stale(directory, nonce, names):
            self.write(directory, "0" * 32, "a", "passed")
        outcome, _ = self.device(stale).run_batch(["a"], 180)["a"]
        self.assertIsInstance(outcome, self.adapter["SelectorCrash"])

        def invalid(directory, nonce, names):
            self.write(directory, nonce, "a", "passed")
            report = json.loads((directory / "a.json").read_text())
            (directory / "a.json").write_text(json.dumps(dict(report, exitCode=3)))
        outcome, _ = self.device(invalid).run_batch(["a", "b"], 180)["a"]
        self.assertIsInstance(outcome, RuntimeError)

    def test_the_keychain_consumer_reports_through_its_own_receipt_inside_a_batch(self):
        name = "tvos-credentials"
        fresh = {"case": name, "saved": True, "loaded": True, "removed": True, "writable": True}
        cases = (("round trip", lambda nonce: dict(fresh, nonce=nonce), "passed"),
                 ("keychain refused", lambda nonce: dict(fresh, nonce=nonce, saved=False), "failed"),
                 ("stale receipt", lambda nonce: dict(fresh, nonce="0" * 32), "RuntimeError"),
                 ("no receipt", None, "FileNotFoundError"))
        for label, nested, expected in cases:
            with self.subTest(label):
                def script(directory, nonce, names):
                    self.write(directory, nonce, name, "passed")
                    if nested is not None:
                        (self.root / "tmp" / f"{name}-result.json").write_text(json.dumps(nested(nonce)))
                # A receipt left by an earlier launch never counts for this one.
                (self.root / "tmp" / f"{name}-result.json").write_text(json.dumps(dict(fresh, nonce="1" * 32)))
                outcome, _ = self.device(script).run_batch([name], 180)[name]
                self.assertEqual(outcome["status"] if isinstance(outcome, dict) else type(outcome).__name__,
                                 expected)

    # How a scripted selector-listing launch ends; "listed" writes its receipt.
    LISTING_DIAGNOSTICS = {
        "killed": {"stages": [{"stage": "runner-entry"}, {"stage": "fixtures-ready"}]},
        "reported": {"collection": "matched", "stages": [{"stage": "runner-entry"}]},
        "cause": {"crashCauses": 1, "stages": [{"stage": "runner-entry"}]},
        "unidentified": {"collection": "launch-unidentified", "pid": None, "stages": []},
    }

    def run_phase(self, launches, names=("a", "b", "c"), stages=(), selectors=None, listings=()):
        """Run the traditional phase loop against scripted batch launches; a
        selector that ends a launch leaves `stages` and no crash evidence.
        Each listing launch ends as the next of `listings` says, then lists."""
        adapter = self.adapter
        test = self
        output = self.root / "artifacts"
        output.mkdir(exist_ok=True)
        scripts = iter(launches)
        listing = iter(listings)
        batches = []

        class Device(adapter["TvOS"]):
            def __init__(self, platform, phase):
                self.device, self.launches, self.launch, self.console, self.stage_logs = "DEVICE", 0, None, "", []

            def unlink(self, path):
                pass

            def execute(self, arguments, timeout):
                self.launches += 1
                self.launch = {"selector": adapter["ENUMERATION"], "started": 10.0, "pid": 7}
                self.listing = next(listing, "listed")
                self.list_receipt = {"format": 1, "nonce": arguments[-1], "status": "passed", "exitCode": 0,
                                     "selectors": list(names)}
                return 0, ""

            def read(self, path):
                if path == self.receipt and self.listing == "listed":
                    return json.dumps(self.list_receipt)
                raise FileNotFoundError(path)

            def run_batch(self, pending, timeout):
                self.launches += 1
                batches.append(list(pending))
                outcomes = {}
                for name, outcome in next(scripts).items():
                    log = test.root / f"{name}.log"
                    log.write_text("")
                    outcomes[name] = (outcome, log)
                    self.launch = {"selector": name}
                return outcomes

            def stop(self):
                pass

            def capture(self, output, selector):
                pass

            def collect_native_diagnostic(self, output, selector):
                if self.launch["selector"] == selector:
                    value = {"collection": "unavailable", "pid": 7, "launcherExitCode": 0,
                             "launchStarted": 10.0, "launchFinished": 11.5, "crashCauses": 0,
                             "stages": [{"stage": stage} for stage in stages]}
                    if selector == adapter["ENUMERATION"]:
                        value.update(test.LISTING_DIAGNOSTICS[self.listing])
                    adapter["write_journal"](output / adapter["NATIVE_DIAGNOSTIC_NAME"], value)

        Device.receipt = str(self.root / "receipt.json")
        args = SimpleNamespace(platform="ios", phase="traditional", timeout=180, cleanup_regression=None,
                               selectors=selectors)
        results = {}
        self.diagnostics = Mock()
        with (patch.dict(adapter["run_phase"].__globals__, {"TvOS": Device, "diagnostics": self.diagnostics}),
              patch.dict(os.environ, {"SPOOL_TVOS_DEVICE": "DEVICE"}),
              redirect_stdout(io.StringIO()) as log):
            try:
                code = adapter["run_phase"](args, output, output / "traditional-result.json", results)
            finally:
                self.log = log.getvalue()
        summary = json.loads((output / "safe-export" / "traditional-summary.json").read_text())
        return code, results, batches, summary, log.getvalue()

    def passed(self, name):
        return {"format": 1, "selector": name, "status": "passed", "exitCode": 0}

    def test_a_startup_kill_reruns_once_in_a_new_launch_and_is_reported(self):
        crash = self.adapter["SelectorCrash"]("native selector exited without a final receipt")
        code, results, batches, summary, log = self.run_phase(
            [{"a": self.passed("a"), "b": crash}, {"b": self.passed("b"), "c": self.passed("c")}])
        self.assertEqual(code, 0)
        self.assertEqual(batches, [["a", "b", "c"], ["b", "c"]])
        self.assertEqual([attempt["status"] for attempt in results["b"]["attempts"]], ["crashed", "passed"])
        self.assertEqual(results["b"]["attempts"][0]["infrastructureRetry"], "startup-killed")
        self.assertEqual(summary["appLaunches"], 3)  # --list and two batches, not one per selector
        self.assertEqual(summary["infrastructureRetries"],
                         [{"selector": "b", "reason": "startup-killed", "status": "passed"}])
        self.assertIn("traditional/b: retrying once after infrastructure failure (startup-killed)", log)
        exported = json.loads((self.root / "artifacts/safe-export/traditional-result.json").read_text())
        self.assertEqual(exported["results"]["b"]["attempts"][0]["infrastructureRetry"], "startup-killed")

    def test_a_first_selector_killed_right_after_runner_entry_reruns_once(self):
        crash = self.adapter["SelectorCrash"]("native selector exited without a final receipt")
        code, results, batches, summary, log = self.run_phase(
            [{"a": crash}, {"a": self.passed("a"), "b": self.passed("b"), "c": self.passed("c")}],
            stages=("runner-entry",))
        self.assertEqual(code, 0)
        self.assertEqual(batches, [["a", "b", "c"], ["a", "b", "c"]])
        self.assertIn("traditional/a: infrastructure: killed right after runner entry", log)
        self.assertEqual(summary["infrastructureRetries"],
                         [{"selector": "a", "reason": "startup-killed", "status": "passed"}])
        # Fixtures were ready, so test setup ran: a real crash, never rerun.
        code, results, batches, _, log = self.run_phase(
            [{"a": crash}, {"b": self.passed("b"), "c": self.passed("c")}], stages=("runner-entry", "fixtures-ready"))
        self.assertEqual(code, 1)
        self.assertEqual(batches, [["a", "b", "c"], ["b", "c"]])
        self.assertNotIn("traditional/a: infrastructure", log)
        self.assertNotIn("retrying", log)
        self.assertNotIn("startupKilled", results["a"])

    def test_a_listing_launch_killed_before_listing_relaunches_once(self):
        # Master run 48441775235 (2d67f3db): the listing launch died without a receipt on an overloaded
        # runner and the phase failed as a product SelectorCrash before any selector ran.
        code, results, batches, summary, log = self.run_phase(
            [{name: self.passed(name) for name in "abc"}], listings=("killed",))
        self.assertEqual(code, 0)
        self.assertEqual(batches, [["a", "b", "c"]])
        self.assertEqual(summary["appLaunches"], 3)
        self.assertEqual(summary["infrastructureRetries"],
                         [{"selector": "selector-enumeration", "reason": "enumeration-killed", "status": "passed"}])
        self.assertIn("traditional/selector-enumeration: infrastructure: killed before listing selectors", log)
        self.assertEqual(log.count("retrying once"), 1)
        self.diagnostics.capture.assert_not_called()

    def test_a_listing_launch_killed_twice_ends_the_phase_as_infrastructure(self):
        with self.assertRaises(self.adapter["SelectorEnumerationKilled"]):
            self.run_phase([], listings=("killed", "killed"))
        self.assertEqual(self.log.count("traditional/selector-enumeration: infrastructure: killed before listing "
                                        "selectors"), 2)
        self.assertEqual(self.log.count("retrying once"), 1)
        self.diagnostics.capture.assert_called_once()
        self.assertEqual(self.diagnostics.capture.call_args.kwargs["pid"], 7)

    def test_a_listing_launch_with_crash_evidence_is_a_product_crash(self):
        # A crash report, a crash cause or no launch pid to look one up by: never retried.
        for ending in ("reported", "cause", "unidentified"):
            with self.subTest(ending=ending):
                with self.assertRaises(self.adapter["SelectorCrash"]) as raised:
                    self.run_phase([], listings=(ending,))
                self.assertNotIsInstance(raised.exception, self.adapter["SelectorEnumerationKilled"])
                self.assertIn("traditional/selector-enumeration: crashed", self.log)
                self.assertNotIn("infrastructure", self.log)
                self.assertNotIn("retrying", self.log)
                self.diagnostics.capture.assert_called_once()
        # A relaunch that then crashes is a product crash too.
        with self.assertRaises(self.adapter["SelectorCrash"]) as raised:
            self.run_phase([], listings=("killed", "reported"))
        self.assertNotIsInstance(raised.exception, self.adapter["SelectorEnumerationKilled"])

    def test_a_known_selector_list_runs_in_one_launch_without_listing(self):
        listed = self.root / "selectors.txt"
        listed.write_text("a\nb\nc\n")
        code, results, batches, summary, _ = self.run_phase(
            [{name: self.passed(name) for name in "abc"}], selectors=listed)
        self.assertEqual(code, 0)
        self.assertEqual(batches, [["a", "b", "c"]])
        self.assertEqual(summary["appLaunches"], 1)
        for invalid in ("", "a\na\n", "a b/c\n"):
            with self.subTest(invalid=invalid):
                listed.write_text(invalid)
                with self.assertRaisesRegex(RuntimeError, "selector list"):
                    self.run_phase([], selectors=listed)

    def test_assertions_never_retry_and_the_batch_continues(self):
        failed = {"format": 1, "selector": "b", "status": "failed", "exitCode": 1, "returned": True}
        code, results, batches, summary, log = self.run_phase(
            [{"a": self.passed("a"), "b": failed, "c": self.passed("c")}])
        self.assertEqual(code, 1)
        self.assertEqual(batches, [["a", "b", "c"]])
        self.assertEqual(len(results["b"]["attempts"]), 1)
        self.assertNotIn("retrying", log)
        self.assertEqual(summary["infrastructureRetries"], [])

    def test_a_second_infrastructure_failure_is_final(self):
        crash = self.adapter["SelectorCrash"]("native selector exited without a final receipt")
        code, results, batches, _, log = self.run_phase(
            [{"a": crash}, {"a": crash}, {"b": self.passed("b"), "c": self.passed("c")}])
        self.assertEqual(code, 1)
        self.assertEqual(batches, [["a", "b", "c"], ["a", "b", "c"], ["b", "c"]])
        self.assertEqual(results["a"]["status"], "crashed")
        self.assertTrue(results["a"]["startupKilled"])
        self.assertEqual(log.count("traditional/a: retrying once"), 1)
        self.assertTrue(self.adapter["infrastructure_only"](results))

    def test_a_stalled_control_plane_retries_once(self):
        stall = subprocess.TimeoutExpired(["xcrun", "simctl", "launch", "DEVICE"], 120)
        stall.control_plane = True
        code, results, _, summary, log = self.run_phase(
            [{"a": stall}, {"a": self.passed("a"), "b": self.passed("b"), "c": self.passed("c")}])
        self.assertEqual(code, 0)
        self.assertEqual(results["a"]["attempts"][0]["infrastructureRetry"], "control-plane-timeout")
        self.assertIn("traditional/a: infrastructure: CoreSimulator control plane timed out", log)
        self.assertEqual(summary["infrastructureRetries"][0]["reason"], "control-plane-timeout")

    def test_a_selector_timeout_after_it_started_never_retries(self):
        hung = subprocess.TimeoutExpired(["xcrun", "simctl", "launch", "DEVICE"], 180)
        hung.consumer_started = True
        code, results, batches, _, log = self.run_phase(
            [{"a": hung}, {"b": self.passed("b"), "c": self.passed("c")}])
        self.assertEqual(code, 1)
        self.assertEqual(results["a"]["status"], "timed-out")
        self.assertNotIn("retrying", log)
        self.assertFalse(self.adapter["infrastructure_only"](results))


class TestEarlyBoot(unittest.TestCase):
    """The workflows boot the simulator while the app builds; the smoke run
    adopts it only once it became ready, and replaces it otherwise."""
    UDID = "0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0"

    def setUp(self):
        with patch.dict(sys.modules, {"simulator": simulator, "diagnostics": Mock()}):
            self.smoke = runpy.run_path(str(ROOT / "tools/apple/smoke-simulator.py"))
        directory = tempfile.TemporaryDirectory(prefix="spool-early-boot-")
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name)
        # Hosted-CI cleanup and device creation, in the order they happen.
        self.order = []
        self.cleanup = Mock(return_value=[])
        hooks = patch.dict(self.smoke["main"].__globals__, {
            "cleanup_stray_processes": self.cleanup,
            "shutdown_other_simulators": lambda: self.order.append("shutdown") or True})
        hooks.start()
        self.addCleanup(hooks.stop)

    def created(self, device):
        return Mock(side_effect=lambda *_: self.order.append("create") or device)

    def boot(self, ready, platform="tvos", keyboard=None):
        created = simulator.Simulator(self.UDID.upper(), platform)
        failure = None if ready else subprocess.TimeoutExpired(["xcrun", "simctl", "bootstatus", "DEVICE"], 480)
        with (patch.dict(self.smoke["boot"].__globals__, {"create_simulator": self.created(created),
                                                           "wait_for_probe": Mock()}),
              patch.object(created, "wait_ready", side_effect=failure),
              patch.object(created, "start_keyboard_daemon", side_effect=keyboard) as kbd,
              patch.object(created, "recover"), patch.dict(os.environ, {}),
              redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO())):
            result = self.smoke["boot"](platform, self.path)
        self.keyboard_calls = kbd.call_count
        return result

    def test_an_ios_boot_starts_the_keyboard_daemon_while_the_app_compiles(self):
        self.assertEqual(self.boot(ready=True), 0)
        self.assertEqual(self.keyboard_calls, 0)  # tvOS types nothing.
        for keyboard, outcome in ((lambda: "ready after 70000 ms", "ready after 70000 ms"),
                                  (OSError("no xcrun"), "failed: OSError")):
            with self.subTest(outcome):
                # A kbd that does not come up leaves the device ready; the
                # journey's own call kickstarts and waits again.
                self.assertEqual(self.boot(ready=True, platform="ios", keyboard=keyboard), 0)
                record = json.loads((self.path / "simulator-boot.json").read_text())
                self.assertEqual((record["status"], record["keyboard"]), ("ready", outcome))
                with redirect_stdout(io.StringIO()) as log:
                    self.smoke["wait"](self.path, limit=0)
                self.assertIn(f"- keyboard daemon: {outcome}", log.getvalue())
        # A warm-up stopped part way still leaves a booted device to adopt.
        (self.path / "simulator-boot.json").write_text(json.dumps(dict(record, status="keyboard", pid=0)))
        with redirect_stdout(io.StringIO()):
            self.assertEqual(self.smoke["adopt"]("ios", self.path).device, self.UDID.upper())

    def smoke_device(self):
        """The device the smoke run tests on, and the devices it discarded."""
        used, discarded = [], []
        fresh = simulator.Simulator("FRESH", "tvos")
        with (patch.dict(self.smoke["main"].__globals__, {
                  "create_simulator": self.created(fresh),
                  "run_smoke": lambda device, *_: used.append(device.device) or 0,
                  "discard": lambda device: discarded.append(device.device)}),
              redirect_stdout(io.StringIO())):
            self.smoke["main"]("tvos", self.path, self.path, self.path)
        return used[0], discarded

    def test_a_ready_simulator_is_adopted_and_its_boot_time_recorded(self):
        self.assertEqual(self.boot(ready=True), 0)
        record = json.loads((self.path / "simulator-boot.json").read_text())
        self.assertEqual((record["status"], record["device"]), ("ready", self.UDID.upper()))
        self.assertGreaterEqual(record["readySeconds"], 0)
        # The boot clears other simulators before creating its own...
        self.assertEqual(self.order, ["shutdown", "create"])
        # ...and the smoke run tests on it, shutting nothing else down, and
        # still discards it at the end.
        self.assertEqual(self.smoke_device(), (self.UDID.upper(), [self.UDID.upper()]))
        self.assertEqual(self.order, ["shutdown", "create"])
        self.cleanup.assert_called_once_with()

    def test_a_simulator_that_never_became_ready_is_replaced(self):
        self.assertEqual(self.boot(ready=False), 1)
        record = json.loads((self.path / "simulator-boot.json").read_text())
        self.assertEqual(record["status"], "failed")
        self.assertIn("simctl bootstatus", record["error"])
        self.assertEqual(self.smoke_device(), ("FRESH", [self.UDID.upper(), "FRESH"]))
        self.assertEqual(self.order, ["shutdown", "create", "shutdown", "create"])

    def running_boot(self):
        """The pid of a stand-in for the background `boot` process: a process
        group leader the test does not parent, like the workflows' `nohup &`."""
        launcher = ("import subprocess, sys; print(subprocess.Popen("
                    "[sys.executable, '-c', 'import time; time.sleep(60)'], start_new_session=True, "
                    "stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).pid)")
        pid = int(subprocess.run([sys.executable, "-c", launcher], capture_output=True, text=True,
                                 check=True).stdout)
        self.addCleanup(lambda: self.smoke["alive"](pid) and os.kill(pid, signal.SIGKILL))
        self.assertTrue(self.smoke["alive"](pid))
        return pid

    @unittest.skipUnless(hasattr(os, "killpg"), "POSIX process groups")
    def test_a_boot_still_running_is_stopped_before_it_is_replaced(self):
        # Left running it would boot a second simulator, or its recovery would
        # restart CoreSimulatorService under the fresh one.
        self.assertEqual(self.boot(ready=False), 1)
        record = json.loads((self.path / "simulator-boot.json").read_text())
        for status, device, discarded in (("creating", None, ["FRESH"]),
                                          ("booting", record["device"], [self.UDID.upper(), "FRESH"])):
            with self.subTest(status):
                pid = self.running_boot()
                state = dict(record, status=status, pid=pid, device=device)
                (self.path / "simulator-boot.json").write_text(json.dumps(state))
                self.assertEqual(self.smoke_device(), ("FRESH", discarded))
                self.assertFalse(self.smoke["alive"](pid))

    @unittest.skipUnless(hasattr(os, "killpg"), "POSIX process groups")
    def test_wait_stops_a_boot_that_outlasts_it(self):
        pid = self.running_boot()
        (self.path / "simulator-boot.json").write_text(json.dumps(
            {"platform": "tvos", "pid": pid, "started": time.time(), "status": "booting"}))
        with redirect_stdout(io.StringIO()) as log:
            self.assertEqual(self.smoke["wait"](self.path, limit=0), 0)
        self.assertFalse(self.smoke["alive"](pid))
        self.assertIn("early boot: unfinished", log.getvalue())
        self.assertIn("stopped the early boot (booting)", log.getvalue())

    def test_without_an_early_boot_the_smoke_run_creates_its_own(self):
        self.assertEqual(self.smoke_device(), ("FRESH", ["FRESH"]))
        self.assertEqual(self.order, ["shutdown", "create"])
        self.cleanup.assert_called_once_with()
        with redirect_stdout(io.StringIO()) as log:
            self.assertEqual(self.smoke["wait"](self.path, limit=0), 0)
        self.assertIn("early boot: missing", log.getvalue())


class TestSmokePhaseRetry(unittest.TestCase):
    def setUp(self):
        env_patch = patch.dict(os.environ, {}, clear=False)
        env_patch.start()
        self.addCleanup(env_patch.stop)
        os.environ.pop("RUNNER_ENVIRONMENT", None)
        with patch.dict(sys.modules, {"simulator": simulator, "diagnostics": Mock()}):
            self.smoke = runpy.run_path(str(ROOT / "tools/apple/smoke-simulator.py"))
        directory = tempfile.TemporaryDirectory(prefix="spool-smoke-retry-")
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name)
        (self.path / "Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": "test.bundle",
                                                                 "CFBundleExecutable": "test"}))

    @staticmethod
    def device(name):
        device = MagicMock(device=name, platform="ios")
        device.launch.return_value = subprocess.CompletedProcess([], 0, "launch test: application UI rendered")
        return device

    def run_smoke(self, first, markers, second=None):
        calls = []

        def run_tests(argv, env):
            phases = first if not calls else second or {}
            calls.append((argv, env["SPOOL_TVOS_DEVICE"]))
            if len(calls) == 1:
                for phase in markers:
                    (self.path / f"{phase}-infrastructure.json").write_text("{}")
            (self.path / "test-phases.json").write_text(json.dumps(
                {"phases": [{"phase": phase, "exitCode": code} for phase, code in phases.items()]}))
            return subprocess.CompletedProcess(argv, int(any(phases.values())))

        fresh = Mock(return_value=self.device("FRESH"))
        with (patch.dict(self.smoke["run_smoke"].__globals__, {"install_bundles": Mock()}),
              patch.object(subprocess, "run", side_effect=run_tests),
              redirect_stdout(io.StringIO()) as log, redirect_stderr(io.StringIO())):
            code = self.smoke["run_smoke"](self.device("STALLED"), self.path, self.path, self.path, fresh)
        return code, calls, fresh, log.getvalue()

    def test_marked_phase_reruns_once_on_a_fresh_simulator(self):
        code, calls, fresh, log = self.run_smoke({"traditional": 8, "e2e": 0}, ["traditional"],
                                                 {"traditional": 0})
        self.assertEqual(code, 0)
        fresh.assert_called_once()
        self.assertEqual([device for _, device in calls], ["STALLED", "FRESH"])
        self.assertNotIn("--phase", calls[0][0])
        self.assertEqual(calls[1][0][-2:], ["--phase", "traditional"])
        self.assertIn("traditional phase failed in CoreSimulator; retrying once", log)
        fresh.return_value.launch.assert_called_once()

    def test_a_second_infrastructure_failure_is_not_retried_again(self):
        code, calls, fresh, _ = self.run_smoke({"traditional": 8, "e2e": 0}, ["traditional"],
                                               {"traditional": 8})
        self.assertEqual(code, 1)
        self.assertEqual(len(calls), 2)
        fresh.assert_called_once()

    def test_unmarked_failures_never_retry(self):
        for first, markers in (({"traditional": 8, "e2e": 0}, []),
                               ({"traditional": 8, "e2e": 8}, ["traditional"]),
                               ({"traditional": 0, "e2e": 0}, ["traditional"])):
            with self.subTest(first=first, markers=markers):
                for stale in self.path.glob("*-infrastructure.json"):
                    stale.unlink()
                code, calls, fresh, _ = self.run_smoke(first, markers)
                self.assertEqual(code, int(any(first.values())))
                self.assertEqual(len(calls), 1)
                fresh.assert_not_called()

    def test_stalled_cleanup_does_not_replace_the_verdict(self):
        stalled = self.device("STALLED")
        def stall(operation, **_):
            raise subprocess.TimeoutExpired(["xcrun", "simctl", operation, "STALLED"], 30)
        stalled.call.side_effect = stall
        with (patch.dict(self.smoke["main"].__globals__, {"create_simulator": Mock(return_value=stalled),
                                                          "run_smoke": Mock(return_value=0)}),
              redirect_stderr(io.StringIO()) as errors):
            self.assertEqual(self.smoke["main"]("ios", self.path, self.path, self.path), 0)
        self.assertIn("cleanup failed: TimeoutExpired (simctl shutdown) timed out after 30s", errors.getvalue())
        self.assertIn("(simctl delete)", errors.getvalue())
        self.assertNotIn("STALLED", errors.getvalue())


class TestSimulatorTermination(unittest.TestCase):
    def test_only_fixed_facts_about_the_launch_pid_leave_the_private_logs(self):
        from apple import diagnostics
        rb = "Df runningboardd[61:3f0] [com.apple.runningboard:process] [app<application.com.sachk.spool.tests(501)>"
        simulator_log = [
            f"2026-12-03 08:13:46.101 {rb}:27153] termination reported by launchd (2, 9, 9)",
            "2026-12-03 08:13:46.102 Df launchd_sim[1:2] [UIKitApplication:com.sachk.spool.tests[1a2b][rb-legacy] "
            "[27153]:] exited due to SIGKILL | sent by runningboardd[61], ran for 790ms",
            f"2026-12-03 08:13:46.103 {rb}:27153] Process exited: <RBSProcessExitContext| specific, "
            "status:<RBSProcessExitStatus| domain:signal(2) code:SIGKILL(9)>>.",
            f"2026-12-03 08:13:46.104 {rb}:271530] termination reported by launchd (0, 0, 0)",
            "2026-12-03 08:13:46.105 Df launchd_sim[1:2] [UIKitApplication:other [99]:] exited with exit code: 3",
            "2026-12-03 08:13:46.106 Df spool-tests[27153:9] https://private.example/?token=secret",
        ]
        host_log = ["2026-12-03 08:13:46.100 Df kernel[0:1] memorystatus: killing_specific_process pid 27153 "
                    "[spool-tests] (per-process-limit 3) 1024KB - memorystatus_available_pages: 9000"]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "simulator-log.txt").write_text("\n".join(simulator_log) + "\n")
            (root / "host-log.txt").write_text("\n".join(host_log) + "\n")
            facts = diagnostics.termination(27153, (root / "simulator-log.txt", root / "missing.txt",
                                                    root / "host-log.txt"), root / "pid.txt")
            self.assertEqual(facts, ["runningboard: launchd reported (2, 9, 9)",
                                     "launchd: SIGKILL sent by runningboardd", "runningboard: signal SIGKILL",
                                     "kernel: memorystatus killing_specific_process"])
            # The private copy keeps every line naming the pid, and only those.
            self.assertEqual((root / "pid.txt").read_text().splitlines(),
                             [*simulator_log[:3], simulator_log[5], *host_log])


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

    def test_privacy_redacted_report_matches_device_id_case_insensitively(self):
        self.launch["device"] = self.launch["device"].upper()
        self.assertIsNotNone(self.match(self.payload))

    def test_subprocess_failure_result_exports_only_allowlisted_operation_and_status(self):
        for operation, expected in (("get_app_container", " (simctl get_app_container)"), ("private-operation", "")):
            with self.subTest(operation=operation):
                error = subprocess.CalledProcessError(
                    42, ["/private/xcrun", "simctl", operation, "private-device", "private-bundle"],
                    output="private output", stderr="private stderr")
                result = self.adapter["failure_result"](error)
                self.assertEqual(result["reason"], f"CalledProcessError{expected}: exit status 42")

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

    def test_spoolet_failure_export_keeps_product_liveness_and_sampler_reason(self):
        private = self.report.parent / "private"
        private.mkdir()
        (private / "host-controller-private.log").write_text(
            "app-journey-stack: unavailable.process-exited\n"
            "app-journey: production spoolet rejected key (exit=1, code=closed, elapsed_ms=227, "
            "timeout_origin=unknown, product=exited) exposed=1 width=/private/path\n")
        destination = self.report.parent / "public"
        self.adapter["export_attempt"](private, destination, {"status": "failed", "exitCode": 1})
        self.assertEqual((destination / "attempt.log").read_text().splitlines(), [
            "status=failed", "exitCode=1", "app-journey-stack: unavailable.process-exited",
            "spoolet command=key exitCode=1 code=closed elapsed_ms=227 timeoutOrigin=unknown product=exited",
        ])


class TestAndroidSelectorCrashReport(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.adapter = runpy.run_path(str(ROOT / "tools/run-device-tests.py"))

    def test_matches_victim_with_late_report_from_separate_debuggerd_pid(self):
        bundle = "com.sachk.spool.tests"
        start, finish = 1780000000, 1780000002

        def log(writer, stamp, tag, *messages):
            return "".join(f"[ {stamp:.6f} {writer}: 321 F/{tag} ]\n{message}\n\n" for message in messages)

        crash = log(1234, finish - 1, "libc", "Fatal signal 6 (SIGABRT), code -1 (SI_QUEUE) "
                    "in tid 1235 (QtThread), pid 1234 (chk.spool.tests)")
        dump = log(5678, finish + 1, "DEBUG", f"pid: 1234, tid: 1235, name: QtThread  >>> {bundle} <<<",
                   "signal 6 (SIGABRT), code -1 (SI_QUEUE), fault addr --------",
                   "Abort message: 'FORTIFY: pthread_mutex_lock called on a destroyed mutex (private)'",
                   "backtrace:")
        dump += log(8888, finish + 1, "DEBUG", "    #00 pc 00000000 /private/libc.so")
        dump += log(5678, finish + 1, "DEBUG",
                    "    #00 pc 00000000  [anon_shmem:dalvik-jit-code-cache]",
                    "    #01 pc 00001234  /private/libspool-tests_x86_64.so (private_symbol+8) "
                    "(BuildId: ABCDEF0123456789)")
        parse = self.adapter["android_crash_fields"]
        self.assertIsNone(parse(dump, bundle, 1234, start, finish))
        self.assertIsNone(parse(crash + dump, bundle, 1236, start, finish))
        self.assertIsNone(parse(crash + dump, "com.sachk.other", None, start, finish))
        self.assertIsNone(parse(crash + dump, bundle, 1234, finish + 2, finish + 3))
        result = self.adapter["safe_native_diagnostic"](parse(crash + dump, bundle, 1234, start, finish))
        self.assertEqual(result["faultingThread"], 1235)
        self.assertEqual(result["exception"], {"signal": 6, "codes": [-1]})
        self.assertEqual(result["abortKind"], "destroyed-mutex")
        self.assertEqual(result["frames"], [{"imageIndex": 0, "imageOffset": 0x1234}])
        self.assertEqual(result["images"], [{"imageIndex": 0, "module": "libspool-tests_x86_64.so",
                                             "buildId": "abcdef0123456789"}])
        self.assertNotIn("private", json.dumps(result))
        # The abort message is named from a fixed vocabulary; its text, which
        # can carry application data, is never exported.
        destroyed = "FORTIFY: pthread_mutex_lock called on a destroyed mutex (private)"
        for message, kind in (
                ("fdsan: failed to exchange ownership of file descriptor: fd 1 is owned by private", "fdsan"),
                ("terminating due to uncaught exception of type private: private", "uncaught-exception"),
                ("FORTIFY: memcpy: prevented private", "fortify"),
                ("stack corruption detected (-fstack-protector) private", "stack-corruption"),
                ("private assertion", None)):
            with self.subTest(kind=kind):
                result = self.adapter["safe_native_diagnostic"](
                    parse(crash + dump.replace(destroyed, message), bundle, 1234, start, finish))
                self.assertEqual(result.get("abortKind"), kind)
                self.assertNotIn("private", json.dumps(result))

    def test_receipt_committed_during_last_pid_probe_still_counts(self):
        android = self.adapter["Android"]
        device = android.__new__(android)
        device.bundle = "com.sachk.spool.tests"
        device.receipt = "/receipt.json"
        device.crash_launch = None
        device.read = Mock(side_effect=[FileNotFoundError, FileNotFoundError,
                                        '{"format":1,"nonce":"fresh","status":"passed"}'])
        device.call = Mock(side_effect=[subprocess.CompletedProcess([], code, "") for code in (0, 0, 1, 1, 0)])
        device.device_time = Mock(return_value=1780000000)
        with patch("time.sleep"):
            self.assertEqual(device.execute(["--nonce", "fresh"], 1), (None, ""))
        self.assertIsNone(device.crash_launch)

    def test_failed_selector_exports_only_redacted_causes(self):
        directory = tempfile.TemporaryDirectory(prefix="spool-failure-export-")
        self.addCleanup(directory.cleanup)
        private, public = Path(directory.name) / "private", Path(directory.name) / "public"
        private.mkdir()
        (private / "native-output-private.log").write_text(
            "native stage: selector-entry\n"
            "provider payload {\"token\": \"cafebabe0123456789abcdef0123456789abcdef\"}\n"
            "spool-test-require: page rejected https://media.private.example:8096/Items?api_key=secret "
            "token=deadbeef0123456789abcdef0123456789abcdef\n"
            "spool-test-require: fixture missing at /data/user/0/com.sachk.spool.tests/files/a.json\n"
            "spool-test-require: retained at /data/private\n"
            "spool-test-require: unscrubbed :// scheme\n"
            "FAIL!  : tst_Login::submit() 'accepted' returned FALSE. (Bearer SecretBearerValue1234567890)\n"
            "   Loc: [/home/runner/work/spool/spool/tests/qml/tst_login.qml(42)]\n"
            "   Loc: [/home/runner/work/spool/spool/tests/qml/tst_other.qml(7)]\n"
            "native stage: receipt-handler-entry\n"
            "native stage: receipt-handler-return saved=1\n")
        with redirect_stdout(io.StringIO()) as printed:
            self.adapter["export_attempt"](private, public, {"status": "failed", "exitCode": 1})
        lines = (public / "attempt.log").read_text().splitlines()
        self.assertEqual(lines[:2], ["status=failed", "exitCode=1"])
        # No selector-return: the selector exited from inside its own code.
        self.assertEqual(lines[2], "native stages: selector-entry receipt-handler-entry receipt-handler-return(saved=1)")
        causes = lines[3:]
        self.assertEqual(len(causes), 4, causes)
        self.assertTrue(causes[0].startswith("spool-test-require: page rejected <redacted:url>"))
        self.assertTrue(causes[1].startswith("spool-test-require: fixture missing at <redacted:path>"))
        self.assertTrue(causes[2].startswith("FAIL!  : tst_Login::submit() 'accepted' returned FALSE."))
        # A QtTest location keeps the file's name and line, for its FAIL! alone.
        self.assertEqual(causes[3], "   Loc: [tst_login.qml(42)]")
        self.assertEqual(printed.getvalue().splitlines(), lines[2:], "the job log repeats the exported lines")
        for secret in ("media.private.example", "api_key=secret", "deadbeef0123456789abcdef0123456789abcdef",
                       "SecretBearerValue1234567890", "com.sachk.spool.tests/files", "/home/runner",
                       "cafebabe0123456789abcdef0123456789abcdef", "provider payload"):
            self.assertNotIn(secret, printed.getvalue())
            for artifact in public.rglob("*"):
                self.assertNotIn(secret, artifact.read_text(), f"{secret} leaked into {artifact.name}")


class TestAppleStartupAbortDiagnostics(unittest.TestCase):
    def test_termination_extracts_voluntary_exit_status(self):
        from apple import diagnostics
        line = ("2026-12-07 02:36:05.582 Df launchd_sim[25520:14b94] "
                "[system/UIKitApplication:com.sachk.spool[6766][rb-legacy] [35633]:] "
                "exited due to exit(0), ran for 3095ms\n")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "simulator-log.txt").write_text(line)
            facts = diagnostics.termination(35633, (root / "simulator-log.txt",), root / "pid.txt")
            self.assertEqual(facts, ["launchd: exit(0)"])

    def test_diagnostics_capture_collects_app_log_console_reports_and_spooled_predicate(self):
        from apple import diagnostics
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            fake_home = root / "home"
            device = "11111111-2222-3333-4444-555555555555"
            sim_crash = fake_home / "Library/Developer/CoreSimulator/Devices" / device / "data/Library/Logs/CrashReporter"
            sim_crash.mkdir(parents=True)
            ips = sim_crash / "Spool-2026-12-07-000000.ips"
            ips.write_text('{"bug_type":"309"}\n{"pid":44722}\n')
            container = root / "container"
            log_dir = container / "Library/Caches/spool/Spool/logs"
            log_dir.mkdir(parents=True)
            (log_dir / "spool.log").write_text(
                "[    100 ms] [qt:fatal] test abort reason https://media.private.example:8096/Items?api_key=secret\n"
                "raw provider payload token=deadbeef0123456789abcdef0123456789abcdef\n"
            )
            extra_stderr = root / "stderr.log"
            extra_stderr.write_text(
                "[    110 ms] [fatal] std::terminate: boom Authorization: Bearer SecretBearerValue1234567890\n"
                "non-allowlisted line https://server.private.example/secret\n"
            )
            controller_log = root / "host-controller-private.log"
            controller_log.write_text(
                "https://controller.private.example/api token=cafebabe0123456789abcdef0123456789abcdef\n"
            )
            shot = root / "shot.png"
            shot.write_bytes(b"\x89PNG\r\n\x1a\nfake")
            dest = root / "diag"
            seen_commands = []
            # A planted access token, server URL, user id and device id in every `log show` query the
            # harness makes, in Spool's own lines (allowlisted or not, and in a continuation line) and in
            # system processes' lines.
            token, server = "5f0c3a7e9b1d4c2a8e6f0b3d7a9c1e5f", "https://media.private.example:8096"
            user, install = "a1b2c3d4e5f60718293a4b5c6d7e8f90", "9c2f1a3e-5b7d-4e6f-8a9b-0c1d2e3f4a5b"
            spool = (
                "Timestamp               Ty Process[PID:TID]\n"
                "2026-12-07 00:00:01.000 Df Spool[44722:1a2b] [com.sachk.spool:app] [    100 ms] startup: "
                "constructing QGuiApplication\n"
                "2026-12-07 00:00:01.100 F  Spool[44722:1a2b] [com.sachk.spool:app] [qt:fatal] test abort "
                "https://oslog.private.example/x token=0123456789abcdef0123456789abcdef\n"
                f"2026-12-07 00:00:01.200 Df Spool[44722:1a2b] [com.sachk.spool:app] providers: {user} on {install}\n"
                f"2026-12-07 00:00:01.250 Df Spool[44722:1a2b] [com.sachk.spool:app] signed in as {user} "
                f"from {install} with {token}\n"
                "2026-12-07 00:00:01.300 E  Spool[44722:1a2b] [com.apple.CFNetwork:Default] Task failed {\n"
                f"    NSErrorFailingURLKey={server}/Users/{user}/Items?api_key={token}\n"
                f"    DeviceId {install} AccessToken {token}\n"
                "}\n")
            answers = {
                diagnostics.APP_LOG: spool,
                diagnostics.SIMULATOR_LOG: spool + (
                    f"2026-12-07 00:00:01.350 Df spool-e2e-tests[4242:9] [com.sachk.spool:app] fixture {server} "
                    f"user {user}\n"
                    "2026-12-07 00:00:01.400 Df runningboardd[33:44] [com.apple.runningboard:process] "
                    f"[app<com.sachk.spool({install})>:44722] launch --server={server} --user={user} "
                    f"--token={token}\n"
                    "2026-12-07 00:00:01.500 Df launchd_sim[1:2] [com.apple.xpc:launchd] [44722]: exited due to "
                    "SIGABRT | sent by Spool[44722], ran for 703ms\n"),
                diagnostics.HOST_LOG: (
                    "2026-12-07 00:00:01.600 Df CoreSimulatorService[55:66] [com.apple.CoreSimulator:Device] "
                    f"launch /Users/alice/Library/Developer/CoreSimulator/Devices/{device}/data {server} {token}\n"),
            }
            answered = set()

            def fake_run(argv, **kwargs):
                seen_commands.append(argv)
                if "show" in argv and "--predicate" in argv:
                    predicate = argv[argv.index("--predicate") + 1]
                    self.assertIn(predicate, answers, "every log query the harness makes has a planted answer")
                    answered.add(predicate)
                    return subprocess.CompletedProcess(argv, 0, answers[predicate].encode())
                return subprocess.CompletedProcess(argv, 0, b"ok\n")

            real_exists = Path.exists
            with (patch.object(Path, "home", return_value=fake_home),
                  patch.object(Path, "exists", lambda self: True if self.as_posix() == "/usr/bin/vm_stat" else real_exists(self)),
                  patch.object(subprocess, "run", side_effect=fake_run),
                  redirect_stdout(io.StringIO()) as log):
                result = diagnostics.capture(
                    dest, device=device, since=time.time() - 10, pid=44722, reason="e2e/app-journey failed",
                    container=container,
                    console_output="com.sachk.spool: 44722\n[qt:fatal] boom /Users/alice/private/device.json\n"
                                   "arbitrary line https://console.private.example/auth\n",
                    product_logs=((extra_stderr, "product-launch-1-stderr.log"),),
                    extra_files=((controller_log, "host-controller.log"), (shot, "simulator.png")),
                    wait_for_reports=True)
            self.assertEqual(result, dest)
            self.assertEqual(answered, set(answers))
            # Allowlisted startup and fatal lines and the system's record of the ending survive.
            for name in ("app-process-log.txt", "simulator-log.txt"):
                self.assertIn("startup: constructing QGuiApplication", (dest / name).read_text())
                self.assertIn("[qt:fatal] test abort <redacted:url>", (dest / name).read_text())
            self.assertIn("exited due to SIGABRT", (dest / "simulator-log.txt").read_text())
            self.assertIn("exited due to SIGABRT", (dest / "pid-44722-log.txt").read_text())
            self.assertIn("test abort reason", (dest / "app-spool.log").read_text())
            self.assertIn("[qt:fatal] boom", (dest / "app-console.log").read_text())
            self.assertIn("[fatal] std::terminate: boom", (dest / "product-launch-1-stderr.log").read_text())
            self.assertFalse((dest / "host-controller.log").exists())
            self.assertTrue((dest / "simulator.png").is_file())
            self.assertTrue((dest / ips.name).is_file())
            # Planted tokens, server URLs and user paths must never reach any
            # uploaded diagnostics file.
            secrets = (
                "media.private.example", "server.private.example", "controller.private.example",
                "oslog.private.example", "console.private.example", "api_key=secret",
                "deadbeef0123456789abcdef0123456789abcdef", "cafebabe0123456789abcdef0123456789abcdef",
                "0123456789abcdef0123456789abcdef", "SecretBearerValue1234567890", "/Users/alice",
                token, server, user, install, device,
            )
            for artifact in dest.rglob("*"):
                if artifact.is_file() and not artifact.name.endswith(".png"):
                    content = artifact.read_text(encoding="utf-8", errors="replace").casefold()
                    for secret in secrets:
                        self.assertNotIn(secret.casefold(), content, f"{secret} leaked into {artifact.name}")
            index = json.loads((dest / "index.json").read_text())
            self.assertEqual(index["termination"], {"pid": 44722, "facts": ["launchd: SIGABRT sent by Spool"]})
            self.assertEqual([entry["file"] for entry in index["reports"]], [ips.name])
            self.assertIn("launchd: SIGABRT sent by Spool", log.getvalue())

    def test_smoke_launch_failure_reports_exact_cause_and_passes_diagnostics_inputs(self):
        with patch.dict(sys.modules, {"simulator": simulator, "diagnostics": Mock()}):
            smoke = runpy.run_path(str(ROOT / "tools/apple/smoke-simulator.py"))
        outcome = smoke["launch_failure_outcome"]
        self.assertEqual(outcome(subprocess.CompletedProcess([], -6, "")), "crashed (signal SIGABRT)")
        self.assertEqual(outcome(subprocess.CompletedProcess([], 134, "")), "crashed (signal SIGABRT)")
        self.assertEqual(outcome(subprocess.CompletedProcess([], 1, ""), termination_facts=("launchd: SIGABRT sent by Spool",)),
                         "crashed (signal SIGABRT)")
        # App's launchd exit code takes precedence over simctl's exit status.
        self.assertEqual(outcome(subprocess.CompletedProcess([], 1, ""), termination_facts=("launchd: exit(2)",)),
                         "exited (code 2)")
        self.assertEqual(outcome(subprocess.CompletedProcess([], 0, "com.sachk.spool: 42\n")),
                         "exited (code 0, no UI render marker)")
        self.assertEqual(outcome(subprocess.CompletedProcess([], 1, "launch test: application UI did not render within 30 seconds\n")),
                         "no UI after 30s")
        self.assertEqual(outcome(None, timed_out=subprocess.TimeoutExpired(["xcrun", "simctl", "launch"], 90)),
                         "no UI after 90s")

        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": "com.sachk.spool",
                                                             "CFBundleExecutable": "Spool"}))
            diag_mock = Mock()
            diag_dir = path / "diagnostics" / "application-ui-launch"
            diag_dir.mkdir(parents=True)
            (diag_dir / "index.json").write_text(json.dumps({"termination": {"pid": 44722, "facts": ["launchd: SIGABRT sent by Spool"]}}))
            diag_mock.capture.return_value = diag_dir
            device = MagicMock(device="DEVICE-UUID", platform="tvos")
            device.container.return_value = path
            device.launch.return_value = subprocess.CompletedProcess([], 1, "com.sachk.spool: 44722\n[qt:fatal] private\n")
            with (patch.dict(smoke["run_smoke"].__globals__, {"install_bundles": Mock(), "diagnostics": diag_mock}),
                  patch.object(subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "")),
                  redirect_stdout(io.StringIO()) as log, redirect_stderr(io.StringIO())):
                code = smoke["run_smoke"](device, path, path, path)
            self.assertEqual(code, 1)
            self.assertIn("application UI launch: FAILED\n", log.getvalue())
            self.assertIn("application UI launch detail: crashed (signal SIGABRT)\n", log.getvalue())
            self.assertNotIn("DEVICE-UUID", log.getvalue())
            self.assertNotIn("private", log.getvalue())
            _, kwargs = diag_mock.capture.call_args
            self.assertEqual(kwargs["pid"], 44722)
            self.assertEqual(kwargs["bundle"], "com.sachk.spool")
            self.assertIn("[qt:fatal] private", kwargs["console_output"])
            self.assertTrue(kwargs["screenshot"])
            self.assertTrue(kwargs["wait_for_reports"])

    def test_durable_launch_test_marker_recovers_lost_console_line_but_rejects_no_render(self):
        from apple import diagnostics
        with patch.dict(sys.modules, {"simulator": simulator, "diagnostics": diagnostics}):
            smoke = runpy.run_path(str(ROOT / "tools/apple/smoke-simulator.py"))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            container = root / "container"
            cache = container / "Library/Caches/spool/Spool"
            cache.mkdir(parents=True)
            marker = cache / "launch-test-result.json"
            # Direct contract tests on verify_launch_test_marker.
            marker.write_text(json.dumps({"format": 1, "pid": 35633, "nonce": "n1", "status": "rendered", "rendered": True}))
            self.assertTrue(diagnostics.verify_launch_test_marker("DEV", "com.sachk.spool", nonce="n1", pid=35633, container=container))
            self.assertFalse(diagnostics.verify_launch_test_marker("DEV", "com.sachk.spool", nonce="stale", pid=35633, container=container))
            self.assertFalse(diagnostics.verify_launch_test_marker("DEV", "com.sachk.spool", nonce="n1", pid=99999, container=container))
            marker.write_text(json.dumps({"format": 1, "pid": 35633, "nonce": "n1", "status": "starting", "rendered": False}))
            self.assertFalse(diagnostics.verify_launch_test_marker("DEV", "com.sachk.spool", nonce="n1", pid=35633, container=container))

            # End-to-end run_smoke check: lost console marker + exit 0 passes ONLY when durable marker matches.
            # A rendered receipt never outweighs a nonzero simctl exit: the app died after it rendered.
            app = root / "app"
            app.mkdir()
            (app / "Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": "com.sachk.spool",
                                                             "CFBundleExecutable": "Spool"}))
            for rendered, returncode, expected_code in ((True, 0, 0), (False, 0, 1), (True, 134, 1), (True, 1, 1)):
                with self.subTest(rendered=rendered, returncode=returncode):
                    out = root / f"out-{rendered}-{returncode}"
                    out.mkdir()
                    device = MagicMock(device="DEVICE-UUID", platform="tvos")
                    device.container.return_value = app

                    def fake_launch(bundle, executable, arguments, timeout, **_):
                        nonce_arg = next(arg for arg in arguments if arg.startswith("--launch-test-nonce="))
                        nonce = nonce_arg.split("=", 1)[1]
                        marker.write_text(json.dumps({
                            "format": 1, "pid": 35633, "nonce": nonce,
                            "status": "rendered" if rendered else "starting", "rendered": rendered,
                        }))
                        return subprocess.CompletedProcess([], returncode, "com.sachk.spool: 35633\n")

                    device.launch.side_effect = fake_launch
                    with (patch.dict(smoke["run_smoke"].__globals__, {"install_bundles": Mock()}),
                          patch.object(diagnostics, "resolve_data_container", return_value=container),
                          patch.object(diagnostics, "capture", return_value=None) as capture_mock,
                          patch.object(subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "")),
                          redirect_stdout(io.StringIO()) as log, redirect_stderr(io.StringIO())):
                        code = smoke["run_smoke"](device, app, out, out)
                    self.assertEqual(code, expected_code)
                    self.assertEqual(json.loads((out / "launch-result.json").read_text()),
                                     {"application-ui-rendered": expected_code == 0})
                    if expected_code == 0:
                        self.assertIn("application UI launch: passed", log.getvalue())
                        capture_mock.assert_not_called()
                    else:
                        self.assertIn("application UI launch: FAILED", log.getvalue())
                        self.assertNotIn("durable launch receipt", log.getvalue())
                        self.assertIn({0: "exited (code 0, no UI render marker)", 134: "crashed (signal SIGABRT)",
                                       1: "exited (code 1)"}[returncode], log.getvalue())
                        capture_mock.assert_called_once()

    def test_journey_owner_captures_product_stdout_stderr_and_wires_diagnostics(self):
        adapter = runpy.run_path(str(ROOT / "tools/run-device-tests.py"))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            container = root / "data"
            container.mkdir()
            (root / "host-controller-private.log").write_text(
                "https://private.server.example/api token=deadbeef0123456789abcdef0123456789abcdef\n"
            )
            owner = adapter["JourneyOwner"].__new__(adapter["JourneyOwner"])
            owner.platform = "ios"
            owner.directory = root
            owner.nonce = "a" * 32
            owner.bundle = "com.sachk.spool"
            owner.device = "DEVICE-UUID"
            owner.tool = "xcrun"
            owner.process = None
            owner.pending_launch = None
            owner.mappings = []
            owner.app_path = str(root / "app")
            owner.data_path = str(container)
            owner.launches = []
            owner.artifact_failure = False
            owner.running_pid = Mock(return_value=None)
            owner.identity = Mock(return_value=None)
            owner.persist = Mock()
            owner.call = Mock(return_value=subprocess.CompletedProcess([], 0, "com.sachk.spool: 44722\n"))
            with self.assertRaisesRegex(RuntimeError, "OS process identity"):
                owner.dispatch("launch", {"arguments": ["--instance=i"]})
            argv = owner.call.call_args.args
            self.assertEqual(argv[0], "launch")
            self.assertTrue(argv[1].startswith("--stdout="))
            self.assertTrue(argv[2].startswith("--stderr="))
            options = adapter["journey_diagnostic_options"](root, time.time() + 10)
            self.assertEqual(options["pid"], 44722)
            self.assertEqual(options["bundle"], "com.sachk.spool")
            self.assertEqual(options["container"], str(container))
            product_log_names = {name for _, name in options["product_logs"]}
            self.assertEqual(product_log_names, {"product-launch-1-stdout.log", "product-launch-1-stderr.log"})
            # Raw host-controller-private.log must never be passed to diagnostics.
            self.assertNotIn("extra_files", options)


if __name__ == "__main__":
    unittest.main()
