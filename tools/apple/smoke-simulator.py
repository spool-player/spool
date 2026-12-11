#!/usr/bin/env python3
"""Own the disposable simulator and the installed iOS/tvOS smoke bundles."""

import json
import os
from pathlib import Path
import plistlib
import re
import signal
import subprocess
import sys
import tempfile
import time
import uuid

import diagnostics
from simulator import (CONTROL_PLANE_TIMEOUT, Simulator, cleanup_stray_processes, command, control_plane_timeout,
                       failure_detail, restart_service, retry_timeout, shutdown_other_simulators, timeout_detail,
                       wait_for_probe)


ROOT = Path(__file__).resolve().parents[2]
PHASES = ("traditional", "e2e")
# Written by `boot`, which the workflows start in the background at job start
# so the simulator boots while the app builds; the smoke run adopts it.
BOOT_RECORD = "simulator-boot.json"


def create_simulator(platform, output):
    runtime_name, device_name = ("iOS", "iPhone") if platform == "ios" else ("tvOS", "Apple TV 4K")

    def listing(kind):
        operation = lambda: command(["xcrun", "simctl", "list", kind, "--json"])
        return json.loads(retry_timeout(f"simctl list {kind}", operation, restart_service).stdout)[kind]

    runtime = max((row for row in listing("runtimes") if row["isAvailable"] and
                   row["identifier"].startswith(f"com.apple.CoreSimulator.SimRuntime.{runtime_name}-")),
                  key=lambda row: tuple(map(int, row["version"].split("."))))
    device_type = next(row for row in listing("devicetypes") if row["name"].startswith(device_name))
    # create is not idempotent. Keep the operation bounded without risking
    # a second creation if the device ID never makes it back to the client.
    created = command(["xcrun", "simctl", "create", f"Spool-{platform}-tests",
                       device_type["identifier"], runtime["identifier"]], timeout=60)
    device = str(uuid.UUID(created.stdout.strip())).upper()
    return Simulator(device, platform, boot_log=output / "simulator-boot-status.log")


def install_bundles(simulator, app):
    bundles = (app, app.parent / "tests/spool-tests.app", app.parent / "tests/spool-e2e-tests.app")
    # The simulator linker embeds application and Keychain entitlements.
    # Re-sign with only get-task-allow to avoid AMFI rejecting the host signature.
    with tempfile.TemporaryDirectory(prefix="spool-simulator-sign-") as signing:
        entitlements = Path(signing) / "debug.plist"
        entitlements.write_bytes(plistlib.dumps({"com.apple.security.get-task-allow": True}))
        for bundle in bundles:
            command(["codesign", "--force", "--sign", "-", "--timestamp=none", "--entitlements", str(entitlements),
                     "--generate-entitlement-der", str(bundle)], timeout=90)
            simulator.install(bundle)


def prepare(simulator, app):
    cleanup_stray_processes()
    retry_timeout("simulator boot readiness", simulator.wait_ready, simulator.recover)
    print(f"{simulator.platform} simulator UI service is ready", flush=True)
    install_bundles(simulator, app)


def run_phases(simulator, output, build_dir, phases=()):
    for phase in phases or PHASES:
        (output / f"{phase}-infrastructure.json").unlink(missing_ok=True)
    env = dict(os.environ, SPOOL_TVOS_DEVICE=simulator.device)
    selected = [argument for phase in phases for argument in ("--phase", phase)]
    # CTest retains fresh native receipts and runs both phases after failures.
    return subprocess.run([sys.executable, str(ROOT / "tools/run-tests.py"), "--build-dir", str(build_dir),
                           "--config", "Release", "--workers", "1", *selected], env=env).returncode


def infrastructure_phases(output, build_dir):
    """The failed phases, or none unless run-device-tests marked every one as
    a CoreSimulator failure (a simctl stall or a kill before any test code ran)."""
    try:
        journal = json.loads((Path(build_dir) / "test-phases.json").read_text())
        failed = tuple(row["phase"] for row in journal["phases"] if row["exitCode"] != 0)
    except (OSError, ValueError, KeyError, TypeError):
        return ()
    if failed and all(phase in PHASES and (output / f"{phase}-infrastructure.json").is_file() for phase in failed):
        return failed
    return ()


def parse_launch_pid(text, bundle):
    matches = set(re.findall(r"^" + re.escape(bundle) + r":\s*([1-9][0-9]*)\s*$", text, re.MULTILINE))
    return int(matches.pop()) if len(matches) == 1 else None


DARWIN_SIGNALS = {
    4: "SIGILL",
    5: "SIGTRAP",
    6: "SIGABRT",
    8: "SIGFPE",
    9: "SIGKILL",
    10: "SIGBUS",
    11: "SIGSEGV",
    12: "SIGSYS",
    15: "SIGTERM",
}


def signal_name(number):
    if number in DARWIN_SIGNALS:
        return DARWIN_SIGNALS[number]
    try:
        return signal.Signals(number).name
    except ValueError:
        return str(number)


def launch_failure_outcome(process, *, timed_out=None, called_error=None, elapsed=0, termination_facts=()):
    if timed_out is not None:
        return f"no UI after {max(1, round(timed_out.timeout))}s"
    if process is not None:
        if match := re.search(r"launch test: application UI did not render within (\d+) seconds", process.stdout):
            return f"no UI after {match[1]}s"
    # Prefer the app's own exit record from launchd/RunningBoard over simctl's
    # wrapper exit code when diagnostics captured it.
    for fact in termination_facts:
        if match := re.search(r"\b(SIG[A-Z0-9]{2,10})\b", fact):
            return f"crashed (signal {match[1]})"
    for fact in termination_facts:
        if match := re.search(r"launchd: (?:exit\((-?[0-9]+)\)|exit code (-?[0-9]+))", fact):
            code = int(match[1] if match[1] is not None else match[2])
            return "exited (code 0, no UI render marker)" if code == 0 else f"exited (code {code})"
    if process is not None:
        if process.returncode < 0:
            return f"crashed (signal {signal_name(-process.returncode)})"
        if process.returncode > 128:
            sig = process.returncode - 128
            if sig in DARWIN_SIGNALS:
                return f"crashed (signal {DARWIN_SIGNALS[sig]})"
            try:
                return f"crashed (signal {signal.Signals(sig).name})"
            except ValueError:
                pass
        if process.returncode == 0:
            return "exited (code 0, no UI render marker)"
        return f"exited (code {process.returncode})"
    if called_error is not None:
        if called_error.returncode < 0:
            return f"crashed (signal {signal_name(-called_error.returncode)})"
        return f"exited (code {called_error.returncode})"
    return f"no UI after {max(1, round(elapsed))}s"


def container_lookup_stalled(simulator, output, phases):
    # A failed lookup alone could mean the bundle is missing. If a phase on
    # this device timed out, check whether the app registry itself still fails.
    for phase in phases:
        try:
            marker = json.loads((output / f"{phase}-infrastructure.json").read_text())
            if marker["failure"] != CONTROL_PLANE_TIMEOUT:
                continue
        except (OSError, ValueError, KeyError, TypeError):
            continue
        try:
            simulator.call("listapps", timeout=15)
        except subprocess.SubprocessError:
            return True
        return False
    return False


def run_smoke(simulator, app, output, build_dir, fresh=None):
    prepare(simulator, app)
    tests = run_phases(simulator, output, build_dir)
    retry = infrastructure_phases(output, build_dir) if tests and fresh is not None else ()
    summarize(output, simulator.platform, retry)
    if retry:
        # Recovery already restarted CoreSimulator in place. Never retry a
        # selector assertion or crash; those phases carry no marker.
        print(f"Apple simulator: {', '.join(retry)} phase failed in CoreSimulator; "
              "retrying once on a fresh simulator", flush=True)
        simulator = fresh()
        prepare(simulator, app)
        tests = run_phases(simulator, output, build_dir, retry)
        summarize(output, simulator.platform, retry, fresh_simulator=True)

    # Retain the separate product UI launch contract after either test outcome.
    metadata = plistlib.loads((app / "Info.plist").read_bytes())
    bundle = metadata["CFBundleIdentifier"]
    passed = False
    verified_via_marker = False
    stalled = False
    installed = None
    process = None
    timed_out = None
    called_error = None
    console_output = ""
    launch_nonce = uuid.uuid4().hex
    launch_started = time.time()
    try:
        installed = simulator.container(bundle, "app")
        process = simulator.launch(bundle, installed / metadata["CFBundleExecutable"],
                                   ["--launch-test", f"--launch-test-nonce={launch_nonce}"], 90)
        console_output = process.stdout
        # A nonzero exit after the UI rendered is a teardown crash or a failed
        # exit: a product failure, whatever the launch receipt says.
        if process.returncode == 0:
            if "launch test: application UI rendered" in process.stdout:
                passed = True
            else:
                launch_pid = parse_launch_pid(process.stdout, bundle)
                if diagnostics.verify_launch_test_marker(
                        simulator.device, bundle, nonce=launch_nonce, pid=launch_pid) is True:
                    passed = True
                    verified_via_marker = True
    except subprocess.TimeoutExpired as error:
        timed_out = error
        console_output = error.output or ""
        stalled = control_plane_timeout(error)
        print(f"Apple simulator application UI launch failed: {timeout_detail(error)}", file=sys.stderr)
        if not stalled:
            try:
                simulator.call("terminate", bundle, check=False, timeout=10)
            except subprocess.TimeoutExpired as error:
                print(f"Apple simulator cleanup failed: {timeout_detail(error)}", file=sys.stderr)
    except subprocess.CalledProcessError as error:
        called_error = error
        console_output = error.output or ""
        print(f"Apple simulator application UI launch failed: {failure_detail(error)}", file=sys.stderr)
        stalled = installed is None and container_lookup_stalled(simulator, output, retry or PHASES)
    (output / "launch-result.json").write_text(json.dumps({"application-ui-rendered": passed}, indent=2) + "\n")
    screenshot = output / "simulator.png"
    if stalled:
        print(f"application UI launch: {CONTROL_PLANE_TIMEOUT}", flush=True)
        console_text = (console_output.decode("utf-8", errors="replace")
                        if isinstance(console_output, (bytes, bytearray)) else str(console_output))
        diagnostics.capture(
            output / "diagnostics" / "application-ui-launch", device=simulator.device, since=launch_started,
            reason=CONTROL_PLANE_TIMEOUT, bundle=bundle, console_output=console_text)
    elif passed:
        simulator.call("io", "screenshot", str(screenshot))
        if verified_via_marker:
            print("application UI launch: console marker missing; verified via durable launch receipt", flush=True)
        print("application UI launch: passed", flush=True)
    else:
        try:
            simulator.call("io", "screenshot", str(screenshot))
        except subprocess.SubprocessError as error:
            detail = timeout_detail(error) if isinstance(error, subprocess.TimeoutExpired) else failure_detail(error)
            print(f"Apple simulator screenshot failed: {detail}", file=sys.stderr)
        console_text = (console_output.decode("utf-8", errors="replace")
                        if isinstance(console_output, (bytes, bytearray)) else str(console_output))
        launch_pid = parse_launch_pid(console_text, bundle)
        captured = diagnostics.capture(
            output / "diagnostics" / "application-ui-launch", device=simulator.device, since=launch_started,
            pid=launch_pid, reason="application UI launch failed", bundle=bundle, console_output=console_text,
            extra_files=((screenshot, "simulator.png"),), screenshot=True, wait_for_reports=True)
        termination_facts = ()
        if isinstance(captured, Path):
            index_path = captured / "index.json"
            if index_path.is_file():
                try:
                    termination_facts = tuple(json.loads(index_path.read_text()).get("termination", {}).get("facts", ()))
                except (OSError, ValueError, TypeError):
                    pass
        outcome = launch_failure_outcome(process, timed_out=timed_out, called_error=called_error,
                                         elapsed=time.time() - launch_started, termination_facts=termination_facts)
        print("application UI launch: FAILED", flush=True)
        print(f"application UI launch detail: {outcome}", flush=True)
    return int(tests != 0 or not passed)


def summarize(output, platform, retried=(), fresh_simulator=False):
    """Print each phase's launches, duration and in-job infrastructure retries,
    and add them to the GitHub job summary."""
    rows = []
    for phase in PHASES:
        try:
            summary = json.loads((output / "safe-export" / f"{phase}-summary.json").read_text())
        except (OSError, ValueError):
            continue
        retries = ", ".join(f"{row['selector']} ({row['reason']}, then {row['status']})"
                            for row in summary.get("infrastructureRetries", [])) or "none"
        rows.append(f"| {phase}{' (fresh simulator)' if fresh_simulator else ''} | {summary.get('selectors')} | "
                    f"{summary.get('appLaunches', '-')} | {summary.get('seconds')} | {retries} |")
    if not rows:
        return
    lines = [f"### {'iOS' if platform == 'ios' else 'tvOS'} simulator tests", "",
             "| Phase | Selectors | App launches | Seconds | Selectors retried after an infrastructure failure |",
             "| --- | --- | --- | --- | --- |", *rows]
    if retried and not fresh_simulator:
        lines.append(f"\nCoreSimulator failed the {', '.join(retried)} phase; it reruns once on a fresh simulator.")
    text = "\n".join(lines) + "\n"
    print(text, flush=True)
    if path := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(path, "a", encoding="utf-8") as stream:
            stream.write(text + "\n")


def discard(simulator):
    # The device is disposable; a stalled cleanup must not replace the verdict.
    for operation in ("shutdown", "delete"):
        try:
            simulator.call(operation, check=operation == "delete", timeout=30)
        except subprocess.SubprocessError as error:
            detail = timeout_detail(error) if isinstance(error, subprocess.TimeoutExpired) else failure_detail(error)
            print(f"Apple simulator cleanup failed: {detail}", file=sys.stderr, flush=True)


def write_record(path, value):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n")
    temporary.replace(path)


def boot(platform, output):
    """Create and boot the job's simulator, recording when it became ready."""
    output.mkdir(parents=True, exist_ok=True)
    # This process owns the device it creates, so recovery may reboot it.
    os.environ["SPOOL_E2E_ISOLATED_DEVICE"] = "1"
    record = output / BOOT_RECORD
    state = {"platform": platform, "pid": os.getpid(), "started": time.time(), "status": "creating"}
    write_record(record, state)
    try:
        # At job start CoreSimulatorService can take minutes to answer its
        # first request; wait for it rather than failing the early boot.
        wait_for_probe(["xcrun", "simctl", "list", "runtimes", "--json"], time.monotonic() + 600,
                       timeout=180, max_delay=8)
        state["serviceSeconds"] = round(time.time() - state["started"], 1)
        # Stray build processes are cleared at test time, not here: the app
        # is compiling while this runs.
        shutdown_other_simulators()
        simulator = create_simulator(platform, output)
        state.update(device=simulator.device, status="booting")
        write_record(record, state)
        retry_timeout("simulator boot readiness", simulator.wait_ready, simulator.recover)
        if platform == "ios":
            # kbd takes over a minute to start on a loaded runner; start it
            # while the app compiles. The app-journey checks it again.
            state["status"] = "keyboard"
            write_record(record, state)
            try:
                state["keyboard"] = simulator.start_keyboard_daemon()
            except (OSError, subprocess.SubprocessError) as error:
                state["keyboard"] = f"failed: {failure_detail(error)}"
        state["status"] = "ready"
    except (OSError, ValueError, RuntimeError, StopIteration, subprocess.SubprocessError) as error:
        detail = timeout_detail(error) if isinstance(error, subprocess.TimeoutExpired) else failure_detail(error)
        state.update(status="failed", error=detail)
    state["finished"] = time.time()
    state["readySeconds"] = round(state["finished"] - state["started"], 1)
    write_record(record, state)
    print(f"Apple simulator early boot {state['status']} after {state['readySeconds']:g}s"
          + (f": {state['error']}" if "error" in state else ""), flush=True)
    return 0 if state["status"] == "ready" else 1


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def stop_boot(state):
    """End a background boot that is still running. Left alone it would boot a
    second simulator, or its recovery would restart CoreSimulatorService under
    the simulator that replaces it."""
    pid = state.get("pid")
    if state.get("status") in ("ready", "failed") or not isinstance(pid, int) or pid <= 1 or pid == os.getpid() \
            or not alive(pid):
        return
    try:
        os.killpg(pid, signal.SIGTERM)
    except OSError:
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            return
    deadline = time.monotonic() + 15
    while alive(pid) and time.monotonic() < deadline:
        time.sleep(0.5)
    print(f"Apple simulator: stopped the early boot ({state.get('status')})", flush=True)


def wait(output, limit=900):
    """Wait for the background boot and report its timing. Never fails the job:
    the smoke run replaces a simulator that did not become ready."""
    record = output / BOOT_RECORD
    waited = time.time()
    while True:
        try:
            state = json.loads(record.read_text())
        except (OSError, ValueError):
            state = {}
        if (state.get("status") in ("ready", "failed") or (state and not alive(state.get("pid", 0)))
                or time.time() - waited >= limit):
            break
        time.sleep(2)
    waited = round(time.time() - waited, 1)
    status = state.get("status", "missing")
    if state and status not in ("ready", "failed"):
        status = "unfinished"
    started, finished = state.get("started"), state.get("finished")
    lines = ["### Apple simulator boot", "",
             f"- early boot: {status}" + (f" ({state['error']})" if state.get("error") else ""),
             f"- boot to ready: {state['readySeconds']:g}s" if "readySeconds" in state else "- boot to ready: -",
             *([f"- keyboard daemon: {state['keyboard']}"] if "keyboard" in state else []),
             f"- tests waited for it: {waited:g}s",
             f"- ready before the tests needed it: {max(0, time.time() - waited - finished):.0f}s"
             if finished else "- ready before the tests needed it: -"]
    text = "\n".join(lines) + "\n"
    print(text, flush=True)
    if path := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(path, "a", encoding="utf-8") as stream:
            stream.write(text + "\n")
    if started and not finished:
        print(f"Apple simulator: early boot still {state.get('status')} after "
              f"{time.time() - started:.0f}s; the smoke run will replace it", flush=True)
        stop_boot(state)
    return 0


def adopt(platform, output):
    """The simulator booted during the build, or None after discarding one that
    never became ready."""
    try:
        state = json.loads((output / BOOT_RECORD).read_text())
    except (OSError, ValueError):
        return None
    if state.get("status") != "ready":
        stop_boot(state)
    try:
        device = str(uuid.UUID(state["device"])).upper()
    except (KeyError, TypeError, ValueError, AttributeError):
        return None
    if state.get("platform") != platform:
        return None
    simulator = Simulator(device, platform, boot_log=output / "simulator-boot-status.log")
    # A device stopped while kbd was starting is booted; the journey starts kbd.
    if state.get("status") in ("ready", "keyboard"):
        print("Apple simulator: using the simulator booted during the build", flush=True)
        return simulator
    print(f"Apple simulator: early boot {state.get('status')}; replacing it", flush=True)
    discard(simulator)
    return None


def main(platform, app, output, build_dir):
    output.mkdir(parents=True, exist_ok=True)
    cleanup_stray_processes()
    simulator = adopt(platform, output)
    if simulator is None:
        # `boot` already shut the others down before creating the adopted
        # device; doing it again here would shut that device down too.
        shutdown_other_simulators()
        simulator = create_simulator(platform, output)
    owned = [simulator]

    def fresh():
        # Replace rather than reuse the stalled device and its service.
        restart_service()
        discard(owned.pop())
        owned.append(create_simulator(platform, output))
        return owned[0]

    try:
        return run_smoke(owned[0], app, output, build_dir, fresh)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        diagnostics.capture(output / "diagnostics" / "smoke-infrastructure", device=owned[0].device if owned else None,
                            reason=f"smoke infrastructure: {type(error).__name__}")
        raise
    finally:
        if owned:
            discard(owned[0])


if __name__ == "__main__":
    if sys.argv[1:2] == ["boot"]:
        # Lead a process group, so stop_boot also ends the simctl calls in flight.
        try:
            os.setpgid(0, 0)
        except OSError:
            pass
        raise SystemExit(boot(sys.argv[2], Path(sys.argv[3]).resolve()))
    if sys.argv[1:2] == ["wait"]:
        raise SystemExit(wait(Path(sys.argv[2]).resolve()))
    platform, app, output, build_dir = sys.argv[1:]
    try:
        raise SystemExit(main(platform, Path(app).resolve(), Path(output).resolve(), Path(build_dir)))
    except subprocess.TimeoutExpired as error:
        print(f"Apple simulator smoke infrastructure failed: {timeout_detail(error)}", file=sys.stderr)
        raise SystemExit(1)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"Apple simulator smoke infrastructure failed: {failure_detail(error)}", file=sys.stderr)
        raise SystemExit(1)
