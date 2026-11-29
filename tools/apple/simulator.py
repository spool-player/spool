"""Bounded simctl operations for a disposable iOS or tvOS simulator."""

import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import time


def command(arguments, *, check=True, timeout=30, env=None):
    return subprocess.run(arguments, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, check=check, timeout=timeout, env=env)


def restart_service():
    # GitHub-hosted CI has a dedicated login. Leave other simulators alone on
    # developer Macs, where recovery can still reboot the owned device.
    if os.environ.get("RUNNER_ENVIRONMENT") == "github-hosted":
        result = command(["/usr/bin/pkill", "-TERM", "-u", str(os.getuid()), "-f",
                          r"(^|/)com\.apple\.CoreSimulator\.CoreSimulatorService$"],
                         check=False, timeout=10)
        # No matching process means launchd will start the service on demand.
        if result.returncode != 1:
            result.check_returncode()


def timeout_detail(error):
    argv = error.cmd
    command_line = shlex.join(map(os.fsdecode, argv)) if isinstance(argv, (list, tuple)) else str(argv)
    return f"{command_line} timed out after {error.timeout:g}s"


def recovery_notice(operation, error):
    print(f"Apple simulator: {operation}: {timeout_detail(error)}; recovering CoreSimulator", flush=True)


def wait_for_probe(argv, deadline, *, timeout, ready=lambda _: True, max_delay=1):
    budget = max(0, deadline - time.monotonic())
    delay = 1
    while (remaining := deadline - time.monotonic()) > 0:
        try:
            result = command(argv, check=False, timeout=min(timeout, remaining))
        except subprocess.TimeoutExpired as error:
            print(f"Apple simulator: {timeout_detail(error)}", flush=True)
        else:
            if result.returncode == 0 and ready(result.stdout):
                return
        if (remaining := deadline - time.monotonic()) > 0:
            time.sleep(min(delay, remaining))
            delay = min(2 * delay, max_delay)
    raise subprocess.TimeoutExpired(argv, budget)


def retry_timeout(operation, run, recover):
    try:
        return run()
    except subprocess.TimeoutExpired as error:
        recovery_notice(operation, error)
        recover()
    return run()


class Simulator:
    def __init__(self, device, platform, xcrun="xcrun", boot_log=None):
        self.device = device
        self.platform = platform
        self.prefix = [xcrun, "simctl"]
        self.boot_log = boot_log

    def call(self, operation, *arguments, **options):
        return command([*self.prefix, operation, self.device, *arguments], **options)

    def wait_ready(self):
        try:
            status = self.call("bootstatus", "-b", timeout=480).stdout
        except subprocess.SubprocessError as error:
            self.record_boot(getattr(error, "output", ""))
            raise
        self.record_boot(status)
        ui = "com.apple.SpringBoard" if self.platform == "ios" else "com.apple.PineBoard"

        def home_screen_running(output):
            return any(len(fields) == 3 and fields[0].isdecimal() and fields[2] == ui
                       for fields in map(str.split, output.splitlines()))

        # System jobs and LaunchServices can still be busy after a cold boot.
        # Give each probe time but share one deadline before restarting anything.
        deadline = time.monotonic() + 180
        wait_for_probe([*self.prefix, "spawn", self.device, "launchctl", "list"], deadline,
                       timeout=90, ready=home_screen_running)
        wait_for_probe([*self.prefix, "listapps", self.device], deadline, timeout=90)

    def record_boot(self, output):
        if self.boot_log is not None and output:
            with self.boot_log.open("ab") as log:
                log.write(output.encode() if isinstance(output, str) else output)

    def recover(self):
        if os.environ.get("SPOOL_E2E_ISOLATED_DEVICE") != "1":
            raise RuntimeError("simulator recovery requires a driver-owned device")
        restart_service()
        # The first request can race launchd while it brings the service back.
        listing = [*self.prefix, "list", "devices", "--json"]
        wait_for_probe(listing, time.monotonic() + 180, timeout=60, max_delay=8)
        shutdown = self.call("shutdown", check=False, timeout=60)
        # shutdown can also report a device that is already shut down.
        if shutdown.returncode:
            states = json.loads(command(listing, timeout=60).stdout)["devices"]
            if not any(row["udid"] == self.device and row["state"] == "Shutdown"
                       for rows in states.values() for row in rows):
                shutdown.check_returncode()
        self.wait_ready()

    def install(self, path):
        retry_timeout("simctl install", lambda: self.call("install", str(path), timeout=120), self.recover)

    def container(self, bundle, kind):
        result = retry_timeout("simctl get_app_container", lambda: self.call("get_app_container", bundle, kind),
                               self.recover)
        path = Path(result.stdout.strip())
        if not path.is_absolute() or not path.is_dir():
            raise RuntimeError("installed simulator bundle container is unavailable")
        return path

    def launch(self, bundle, executable, arguments, timeout, *, observed=lambda: False, env=None):
        argv = [*self.prefix, "launch", "--console", "--terminate-running-process", self.device, bundle, *arguments]
        started = time.time()

        def run():
            return console_launch(argv, timeout, observed, env)

        try:
            return run()
        except subprocess.TimeoutExpired as error:
            if getattr(error, "consumer_started", False) or error.output or observed():
                raise
            # A silent application timeout against a responsive simulator is
            # a failure on the original attempt. Require a separate control
            # plane timeout before restarting CoreSimulator.
            try:
                self.call("get_app_container", bundle, "app", timeout=15)
            except subprocess.TimeoutExpired:
                pass
            except subprocess.CalledProcessError:
                raise error from None
            else:
                raise
            if observed() or consumer_seen(executable, started):
                raise
            recovery_notice("simctl launch", error)
            self.recover()
            # A launch queued in CoreSimulator may have reached the app just
            # as recovery started. Preserve any late receipt or crash report.
            if observed() or consumer_seen(executable, started):
                raise
        return run()


def consumer_seen(executable, started):
    # The launch client can time out before printing the PID. A live process
    # or a new crash report for this executable both prohibit a relaunch.
    listing = command(["/bin/ps", "-axww", "-o", "command="], timeout=5).stdout
    path = str(executable)
    if any(line == path or line.startswith(path + " ") for line in listing.splitlines()):
        return True
    for root in (Path.home() / "Library/Logs/DiagnosticReports", Path("/Library/Logs/DiagnosticReports")):
        for report in root.glob(executable.name + "*.ips"):
            try:
                if report.stat().st_mtime >= started:
                    return True
            except FileNotFoundError:
                continue
    return False


def console_launch(argv, timeout, observed, env):
    # Keep the real console exit status. Use a separate startup deadline and
    # give the native selector its full execution budget once it starts.
    # A file avoids waiting on inherited console pipes after killing simctl.
    startup_timeout = 120
    with tempfile.TemporaryFile() as console, subprocess.Popen(
            argv, stdout=console, stderr=subprocess.STDOUT, env=env) as process:
        deadline = time.monotonic() + startup_timeout
        running = False
        try:
            while process.poll() is None:
                if not running and (os.fstat(console.fileno()).st_size or observed()):
                    running = True
                    deadline = time.monotonic() + timeout
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    process.kill()
                    process.wait()
                    console.seek(0)
                    error = subprocess.TimeoutExpired(argv, timeout if running else startup_timeout,
                                                      output=console.read())
                    # Include a start observation even if simctl produced no
                    # output and the receipt disappeared during cleanup.
                    if running:
                        error.consumer_started = True
                    raise error
                try:
                    process.wait(timeout=min(0.2, remaining))
                except subprocess.TimeoutExpired:
                    pass
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        console.seek(0)
        return subprocess.CompletedProcess(argv, process.returncode, console.read().decode("utf-8", errors="replace"))
