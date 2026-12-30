#!/usr/bin/env python3
"""Run every traditional result before starting real GPU GUI e2e.

Native binaries isolate their selectors and retain JSON result journals. CTest
also owns external Python/shell consumer checks; neither phase short-circuits
when the other fails. --resume retains native failures and skips known crashes.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

PHASES = ("traditional", "e2e")


def default_workers():
    cores = len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else (os.cpu_count() or 1)
    if sys.platform == "darwin":
        return max(1, cores - 1)
    return min(32, cores)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--workers", type=int, help="override both CTest slots and native selector workers")
    parser.add_argument("--resume", action="store_true")
    parser.add_argument("--retry-failed", action="store_true")
    parser.add_argument("--retry-once", action="store_true",
                        help="retry each phase's failures once in isolation, leaving crashes failed")
    parser.add_argument("--ctest", default="ctest")
    parser.add_argument("--config", help="CTest configuration for multi-configuration builds (for example Release)")
    parser.add_argument("--phase", action="append", choices=PHASES,
                        help="run only this phase (repeatable); the default runs every phase in order")
    args = parser.parse_args()
    explicit_workers = args.workers is not None
    if not explicit_workers:
        args.workers = default_workers()
    if not 1 <= args.workers <= 32:
        parser.error("--workers must be between 1 and 32")
    if args.retry_failed and not args.resume:
        parser.error("--retry-failed requires --resume")
    if args.retry_once and args.resume:
        parser.error("--retry-once requires a fresh run")
    build = args.build_dir.resolve()
    if not (build / "CTestTestfile.cmake").is_file():
        parser.error("build directory has no configured CTest suite")
    ctest = shutil.which(args.ctest)
    if ctest is None:
        parser.error("ctest executable is unavailable")
    environment = os.environ.copy()
    environment["SPOOL_TEST_RESUME"] = "1" if args.resume else "0"
    environment["SPOOL_TEST_RETRY_FAILED"] = "1" if args.retry_failed else "0"
    # CTest counts cores. The native supervisor can overlap more waiting
    # selectors, except on small hosts or when a worker count was requested.
    if explicit_workers or args.workers < 4 or sys.platform == "darwin":
        environment["SPOOL_TEST_WORKERS"] = str(args.workers)
    else:
        environment.pop("SPOOL_TEST_WORKERS", None)
    # QTemporaryDir and the control sockets both need room under sun_path.
    # Start the private compositor inside this environment so it can set its
    # own XDG_RUNTIME_DIR for Wayland clients.
    if os.name == "posix":
        with tempfile.TemporaryDirectory(prefix="sp-", dir="/tmp", ignore_cleanup_errors=True) as runtime:
            # Without a server's name libpulse forks to start one of its own.
            # Fork handlers of a driver unloaded meanwhile then crash the test.
            environment.update(TMPDIR=runtime, XDG_RUNTIME_DIR=runtime, PULSE_SERVER=f"unix:{runtime}/no-sound")
            return run_phases(args, build, ctest, environment)
    return run_phases(args, build, ctest, environment)


def warn(message):
    print(f"::warning::{message}", flush=True)
    if summary := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(summary, "a", encoding="utf-8") as output:
            print(f"- ⚠️ {message}", file=output)


def report_retry(build, phase, failed_tests):
    native = "traditional-native" if phase == "traditional" else "gui-e2e-native"
    names = []
    for line in failed_tests.read_text(encoding="utf-8").splitlines():
        _, name = line.split(":", 1)
        if name == native:
            journal = json.loads((build / f"{phase}-results.json").read_text(encoding="utf-8"))
            for selector, row in journal["results"].items():
                if row["status"] == "crashed":
                    warn(f"{phase} selector {selector} crashed, not repeated")
                elif row["status"] not in ("passed", "skipped"):
                    names.append(selector)
        else:
            names.append(name)
    if names:
        warn(f"Retrying {phase} tests with one worker: {', '.join(names)}")
    return bool(names)


def run_phases(args, build, ctest, environment):
    state = {"format": 1, "buildDir": str(build), "phases": []}
    failed = False
    for phase in (phase for phase in PHASES if args.phase is None or phase in args.phase):
        phase_environment = environment.copy()
        if phase == "e2e":
            # Native graphics lifecycles share the display/driver. Their actual
            # selectors remain isolated, but GPU work is deliberately serial.
            phase_environment["SPOOL_TEST_WORKERS"] = "1"
            phase_environment.pop("QT_QUICK_BACKEND", None)
        command = [ctest, "--test-dir", str(build), "--output-on-failure", "--no-tests=error",
                   "--parallel", str(args.workers if phase == "traditional" else 1), "-L", f"^{phase}$"]
        if args.config:
            command.extend(["-C", args.config])
        if phase == "e2e" and sys.platform in ("darwin", "win32") and environment.get("GITHUB_ACTIONS") == "true":
            # A dedicated hosted CI display, never the developer's desktop.
            phase_environment["SPOOL_E2E_ISOLATED_DISPLAY"] = "1"
        # Only host Linux GUI tests use the private Weston/Xvfb session. Android
        # device CTest and tvOS simulator adapters own their native displays.
        is_device = (build / "spool-device-tests.json").is_file()
        if phase == "e2e" and sys.platform.startswith("linux") and not is_device:
            launcher = Path(__file__).resolve().with_name("test-gpu-session.sh")
            command = ["bash", str(launcher), *command]
        started = time.time()
        try:
            # CTest shares its last failure list across phases and even invocations.
            failed_tests = build / "Testing/Temporary/LastTestsFailed.log"
            if args.retry_once:
                failed_tests.unlink(missing_ok=True)
            code = subprocess.run(command, env=phase_environment, check=False).returncode
            if args.retry_once and code and failed_tests.is_file():
                shutil.copyfile(failed_tests.with_name("LastTest.log"), failed_tests.with_name(f"LastTest-{phase}.log"))
                # CTest selects failed suites and standalone checks. Inside a
                # suite the supervisor keeps passes and numbers each new log.
                if report_retry(build, phase, failed_tests):
                    command[command.index("--parallel") + 1] = "1"
                    phase_environment.update(SPOOL_TEST_WORKERS="1", SPOOL_TEST_RESUME="1", SPOOL_TEST_RETRY_FAILED="1")
                    code = subprocess.run([*command, "--rerun-failed"], env=phase_environment, check=False).returncode
        except (OSError, ValueError, KeyError) as error:
            print(f"{phase}: cannot run tests: {error}", file=sys.stderr)
            code = 2
        state["phases"].append({"phase": phase, "started": started, "finished": time.time(), "exitCode": code})
        failed |= code != 0
        path = build / "test-phases.json"
        temporary = path.with_suffix(".json.tmp")
        try:
            temporary.write_text(json.dumps(state, indent=2) + "\n", encoding="utf-8")
            temporary.replace(path)
        except OSError as error:
            failed = True
            print(f"{phase}: cannot retain phase journal: {error}", file=sys.stderr)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
