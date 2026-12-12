"""Bounded simctl operations for a disposable iOS or tvOS simulator."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import time


CONTROL_PLANE_TIMEOUT = "infrastructure: CoreSimulator control plane timed out"
KEYBOARD_DAEMON = "com.apple.TextInput.kbd"
KEYBOARD_EXECUTABLE = "kbd"


class SimulatorStateError(RuntimeError):
    """A safe diagnostic about the owned simulator state."""


def command(arguments, *, check=True, timeout=30, env=None):
    return subprocess.run(arguments, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, check=check, timeout=timeout, env=env)


STRAY_CI_PROCESSES = (
    "xcodebuild",
    "XCBBuildService",
    "SWBBuildService",
    "ninja",
    "spool-tests",
    "spool-e2e-tests",
    "spool-device-journey",
    "spoolet",
    "Spool",
)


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


def cleanup_stray_processes(*, pkill="/usr/bin/pkill", pgrep="/usr/bin/pgrep", wait_seconds=5):
    """Stop stray build or test processes before simulator e2e on hosted CI."""
    if os.name != "posix" or os.environ.get("RUNNER_ENVIRONMENT") != "github-hosted":
        return []
    uid = str(os.getuid())
    signaled = []
    for name in STRAY_CI_PROCESSES:
        result = command([pkill, "-TERM", "-u", uid, "-x", name], check=False, timeout=10)
        if result.returncode == 0:
            signaled.append(name)
    if not signaled:
        return []
    deadline = time.monotonic() + wait_seconds
    remaining = list(signaled)
    while remaining and time.monotonic() < deadline:
        remaining = [name for name in remaining
                     if command([pgrep, "-u", uid, "-x", name], check=False, timeout=5).returncode == 0]
        if remaining:
            time.sleep(0.2)
    for name in remaining:
        command([pkill, "-KILL", "-u", uid, "-x", name], check=False, timeout=10)
    return signaled


def shutdown_other_simulators(*, xcrun="xcrun"):
    """Ensure no unrelated simulators stay booted on hosted CI before e2e."""
    if os.environ.get("RUNNER_ENVIRONMENT") != "github-hosted" or os.environ.get("SPOOL_E2E_ISOLATED_DEVICE") != "1":
        return False
    command([xcrun, "simctl", "shutdown", "all"], check=False, timeout=60)
    return True


def timeout_detail(error):
    argv = error.cmd
    # Keep the global inventory probe distinguishable from other simctl list
    # calls. This exact invocation has no device or container arguments.
    if argv == ["xcrun", "simctl", "list", "devices", "--json"]:
        command_line = "xcrun simctl list devices --json"
    else:
        command_line = failure_detail(error)
    return f"{command_line} timed out after {error.timeout:g}s"


def failure_detail(error):
    # Keep command arguments, captured output, and device paths out of diagnostics.
    if isinstance(error, SimulatorStateError):
        return str(error)
    detail = type(error).__name__
    argv = getattr(error, "cmd", None)
    if isinstance(argv, (list, tuple)):
        if len(argv) > 2 and argv[1] == "simctl" and argv[2] in (
                "bootstatus", "create", "delete", "get_app_container", "install", "io",
                "launch", "list", "listapps", "shutdown", "spawn", "terminate"):
            detail += f" (simctl {argv[2]})"
        elif tuple(argv[:2]) == ("xcrun", "dwarfdump"):
            detail += " (selector binary identity)"
    if isinstance(error, subprocess.CalledProcessError):
        detail += f": exit status {error.returncode:d}"
    return detail


def control_plane_timeout(error):
    """Whether CoreSimulator, rather than a selector, stopped answering."""
    argv = getattr(error, "cmd", None)
    if not (isinstance(error, subprocess.TimeoutExpired) and isinstance(argv, (list, tuple))
            and len(argv) > 2 and argv[1] == "simctl"):
        return False
    # A launch can also time out on a hung consumer; it only counts once
    # recovery has run and the relaunch still left no consumer evidence.
    return argv[2] != "launch" or getattr(error, "control_plane", False)


def recovery_notice(operation, error):
    detail = timeout_detail(error) if isinstance(error, subprocess.TimeoutExpired) else failure_detail(error)
    print(f"Apple simulator: {operation}: {detail}; recovering CoreSimulator", flush=True)


def fail_control_plane(timeout, cause):
    detail = timeout_detail(cause) if isinstance(cause, subprocess.TimeoutExpired) else failure_detail(cause)
    print(f"Apple simulator recovery failed: {detail}", flush=True)
    timeout.control_plane = True
    raise timeout from cause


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
                return result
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

    def wait_bootstatus(self):
        try:
            status = self.call("bootstatus", "-b", timeout=480).stdout
        except subprocess.SubprocessError as error:
            self.record_boot(getattr(error, "output", ""))
            raise
        self.record_boot(status)

    def wait_ready(self):
        self.wait_bootstatus()
        ui = "com.apple.SpringBoard" if self.platform == "ios" else "com.apple.PineBoard"

        def home_screen_running(output):
            return any(len(fields) == 3 and fields[0].isdecimal() and fields[2] == ui
                       for fields in map(str.split, output.splitlines()))

        # System jobs and LaunchServices can still be busy after a cold boot.
        # Give each probe time but share one deadline before restarting anything.
        # arm64 iOS runners spent up to ~170s here after bootstatus (2026-12-01),
        # so 180s forced needless reboots that cost far more than waiting.
        deadline = time.monotonic() + 300
        wait_for_probe([*self.prefix, "spawn", self.device, "launchctl", "list"], deadline,
                       timeout=90, ready=home_screen_running)
        wait_for_probe([*self.prefix, "listapps", self.device], deadline, timeout=90)

    def start_keyboard_daemon(self, budget=120, *, sample_seconds=1):
        """Start the keyboard daemon before an app types, and wait until it is idle.

        A text field that gives up the keyboard makes UIKit hold the app's main
        thread until kbd has answered for the field's session. launchd starts
        kbd on demand when the first field takes the keyboard. On a loaded
        runner, xpcproxy took 16 s to exec it (2026-12-09) and the main thread
        resumed 1.5 s later, past spoolet's 10 s deadline. A device in use has
        kbd running long before that. The early boot calls this while the app
        compiles; the call before the journey then finds kbd idle and returns
        after one idle sample. Returns a one-line outcome; a kbd that does not
        come up is reported, not raised, so the journey shows what it meets.
        """
        started = time.monotonic()
        deadline = started + budget

        def elapsed():
            return int((time.monotonic() - started) * 1000)

        target = f"user/{os.getuid()}/{KEYBOARD_DAEMON}"
        try:
            result = self.call("spawn", "launchctl", "kickstart", "-p", target, check=False, timeout=90)
        except subprocess.TimeoutExpired as error:
            return f"not started after {elapsed()} ms: {timeout_detail(error)}"
        pid = next((word for word in reversed(result.stdout.split()) if word.isdecimal()), None)
        if result.returncode or pid is None:
            # The early boot may have started kbd already; launchd still
            # names its PID even if kickstart -p did not print it.
            pid = self.keyboard_daemon_pid()
        if pid is None:
            return f"not started after {elapsed()} ms: launchctl kickstart exited {result.returncode}"
        executed = None
        previous = None
        while (now := time.monotonic()) < deadline:
            # A simulator PID is a host PID. Until xpcproxy_sim has exec'd
            # kbd, the PID runs xpcproxy_sim. The runtime path holds spaces,
            # so the command name comes last.
            try:
                sample = command(["ps", "-o", "stat=", "-o", "time=", "-o", "comm=", "-p", pid],
                                 check=False, timeout=max(1, min(10, deadline - now)))
            except subprocess.TimeoutExpired:
                previous = None  # A loaded host; no sample, so no idle second either.
                continue
            fields = sample.stdout.strip().split(maxsplit=2)
            if sample.returncode or len(fields) != 3:
                return f"pid {pid} exited after {elapsed()} ms"
            state, cpu, name = fields
            if Path(name).name == KEYBOARD_EXECUTABLE:
                executed = executed if executed is not None else elapsed()
                # Asleep with no CPU used over a sample: started up and waiting.
                if state[0] in "SI" and cpu == previous:
                    return f"ready after {elapsed()} ms (pid {pid}, exec at {executed} ms)"
                previous = cpu if state[0] in "SI" else None
            time.sleep(max(0, min(sample_seconds, deadline - time.monotonic())))
        if executed is None:
            return f"pid {pid} not exec'd after {elapsed()} ms"
        return f"pid {pid} still busy after {elapsed()} ms (exec at {executed} ms)"

    def keyboard_daemon_pid(self):
        target = f"user/{os.getuid()}/{KEYBOARD_DAEMON}"
        try:
            result = self.call("spawn", "launchctl", "print", target, check=False, timeout=30)
        except subprocess.TimeoutExpired:
            return None
        return next((line.split("=", 1)[1].strip() for line in result.stdout.splitlines()
                     if line.strip().startswith("pid =") and line.split("=", 1)[1].strip().isdecimal()), None)

    def record_boot(self, output):
        if self.boot_log is not None and output:
            with self.boot_log.open("ab") as log:
                log.write(output.encode() if isinstance(output, str) else output)

    def device_state(self, listing):
        target = self.device.casefold()
        try:
            return next(row["state"] for rows in json.loads(listing)["devices"].values() for row in rows
                        if row["udid"].casefold() == target)
        except (AttributeError, KeyError, StopIteration, TypeError, ValueError):
            raise SimulatorStateError("Apple simulator device state is unavailable") from None

    def is_owned_and_shutdown(self):
        if os.environ.get("SPOOL_E2E_ISOLATED_DEVICE") != "1":
            return False
        try:
            return self.device_state(command([*self.prefix, "list", "devices", "--json"], timeout=15).stdout) == "Shutdown"
        except (OSError, SimulatorStateError, subprocess.SubprocessError):
            # No confirmed state: preserve the original container failure.
            return False

    def recover(self):
        if os.environ.get("SPOOL_E2E_ISOLATED_DEVICE") != "1":
            raise SimulatorStateError("simulator recovery requires a driver-owned device")
        restart_service()
        # The first request can race launchd while it brings the service back.
        listing = [*self.prefix, "list", "devices", "--json"]
        state = self.device_state(wait_for_probe(listing, time.monotonic() + 180, timeout=60, max_delay=8).stdout)
        deadline = time.monotonic() + 120
        attempts = 0
        shutdown_error = None
        while state != "Shutdown":
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise SimulatorStateError("Apple simulator did not reach Shutdown during recovery") from shutdown_error
            if state in ("Booted", "Booting"):
                if shutdown_error is not None and attempts == 2:
                    raise shutdown_error
                if attempts == 0 or shutdown_error is not None:
                    attempts += 1
                    try:
                        self.call("shutdown", timeout=min(60, remaining))
                    except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
                        # The device may already be stopping despite the client error.
                        shutdown_error = error
                    else:
                        shutdown_error = None
            elif state != "Shutting Down":
                raise SimulatorStateError("Apple simulator returned an unexpected device state during recovery")
            if (remaining := deadline - time.monotonic()) > 0:
                time.sleep(min(1, remaining))
                if time.monotonic() < deadline:
                    state = self.device_state(wait_for_probe(listing, deadline, timeout=15).stdout)
        self.wait_ready()

    def install(self, path):
        retry_timeout("simctl install", lambda: self.call("install", str(path), timeout=120), self.recover)

    def container(self, bundle, kind):
        try:
            result = self.call("get_app_container", bundle, kind)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
            if isinstance(error, subprocess.CalledProcessError) and not self.is_owned_and_shutdown():
                raise
            recovery_notice("simctl get_app_container", error)
            try:
                self.recover()
                result = self.call("get_app_container", bundle, kind)
            except (SimulatorStateError, subprocess.SubprocessError) as failure:
                if isinstance(error, subprocess.TimeoutExpired):
                    fail_control_plane(error, failure)
                raise
        path = Path(result.stdout.strip())
        if not path.is_absolute() or not path.is_dir():
            raise SimulatorStateError("installed simulator bundle container is unavailable")
        return path

    def unresponsive_launch_probe(self, bundle):
        try:
            self.call("get_app_container", bundle, "app", timeout=15)
        except subprocess.TimeoutExpired as error:
            return error
        except subprocess.CalledProcessError as rejection:
            if self.is_owned_and_shutdown():
                return rejection
        return None

    def launch(self, bundle, executable, arguments, timeout, *, observed=lambda: False, progress=None, env=None):
        argv = [*self.prefix, "launch", "--console", "--terminate-running-process", self.device, bundle, *arguments]
        started = time.time()

        def run():
            return console_launch(argv, timeout, observed, env, progress)

        try:
            return run()
        except subprocess.TimeoutExpired as error:
            if getattr(error, "consumer_started", False) or error.output or observed():
                raise
            # Only retry if the control plane also timed out or the owned device
            # is confirmed shut down. A missing bundle on a booted device is not recoverable.
            cause = self.unresponsive_launch_probe(bundle)
            if cause is None or observed() or consumer_seen(executable, started):
                raise
            recovery_notice("simctl launch", error if isinstance(cause, subprocess.TimeoutExpired) else cause)
            try:
                self.recover()
            except (SimulatorStateError, subprocess.SubprocessError) as failure:
                if observed() or consumer_seen(executable, started):
                    raise error from failure
                fail_control_plane(error, failure)
            # A launch queued in CoreSimulator may have reached the app just
            # as recovery started. Preserve any late receipt or crash report.
            if observed() or consumer_seen(executable, started):
                raise
        try:
            return run()
        except subprocess.TimeoutExpired as error:
            error.control_plane = not (getattr(error, "consumer_started", False) or error.output or
                                       self.unresponsive_launch_probe(bundle) is None or
                                       observed() or consumer_seen(executable, started))
            raise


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


def console_launch(argv, timeout, observed, env, progress=None):
    # Keep the real console exit status. Use a separate startup deadline and
    # give the native selector its full execution budget once it starts; a
    # batch launch renews that budget whenever progress() changes value.
    # A file avoids waiting on inherited console pipes after killing simctl.
    startup_timeout = 120
    last = None
    with tempfile.TemporaryFile() as console, subprocess.Popen(
            argv, stdout=console, stderr=subprocess.STDOUT, env=env) as process:
        deadline = time.monotonic() + startup_timeout
        running = False
        try:
            while process.poll() is None:
                if not running and (os.fstat(console.fileno()).st_size or observed()):
                    running = True
                    deadline = time.monotonic() + timeout
                if running and progress is not None and (token := progress()) != last:
                    last = token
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
