#!/usr/bin/env python3
"""Run the registered native selectors on an already booted isolated emulator.

CTest owns phase ordering. Every selector launches the same installed phase
bundle/APK; mobile OSes do not permit the desktop QProcess supervisor model.
A fresh, nonce-correlated native receipt is mandatory, never a console fallback.
"""
import argparse
from datetime import datetime
import hmac
import json
import os
from pathlib import Path
import plistlib
import re
import shlex
import shutil
import subprocess
import signal
import socket
import socketserver
import sys
import time
import threading
import uuid

from apple import diagnostics
from apple.simulator import (CONTROL_PLANE_TIMEOUT, Simulator, cleanup_stray_processes, control_plane_timeout,
                             failure_detail, retry_timeout)


class SelectorCrash(RuntimeError):
    """The launched consumer did not publish a final native result."""


class SelectorStartFailure(RuntimeError):
    """The platform rejected starting the native consumer."""


class SelectorEnumerationKilled(SelectorCrash):
    """Both selector-listing launches were killed from outside before listing."""


class OwnershipError(RuntimeError):
    """A controlled, privacy-safe adapter ownership rejection."""


OWNERSHIP_OPERATIONS = frozenset({"prepare", "launch", "forward", "stop", "startup-screenshot", "cleanup", "ready"})
OWNERSHIP_ERROR_MESSAGES = frozenset({
    "Android process observation requires a connected emulator",
    "owned Android process birth identity could not be read",
    "Android process birth identity is unavailable",
    "journey mapping endpoint is already owned by another consumer",
    "OS rejected creation of the owned journey mapping",
    "refusing to own an Android process predating the launch",
    "refusing to own a simulator process predating the launch",
    "owned production app survived cleanup",
    "journey image source escaped its private attempt",
    "production bundle is already running; refusing unrelated app cleanup",
    "isolated production application sandbox could not be reset",
    "invalid journey fixture endpoint",
    "production bundle is already running",
    "invalid production launch arguments",
    "production app launch did not expose its OS process identity",
    "forwarding requires an owned Android production process",
    "invalid production automation endpoint",
    "simulator screenshot requires an owned production process",
    "adapter could not retire every journey resource",
    "cleanup regression requires SPOOL_E2E_SPOOLET",
    "controller descriptor escaped its private attempt directory",
    "real mobile public controller did not initialize for cleanup regression",
    "unknown adapter ownership operation",
})

def failure_result(error):
    status = ("crashed" if isinstance(error, SelectorCrash) else
              "start-failed" if isinstance(error, SelectorStartFailure) else
              "timed-out" if isinstance(error, (TimeoutError, subprocess.TimeoutExpired)) else "failed")
    reason = str(error) if isinstance(error, (RuntimeError, TimeoutError)) else failure_detail(error)
    result = {"status": status, "exitCode": getattr(error, "exit_code", 1), "reason": reason}
    if hasattr(error, "signal"):
        result["signal"] = error.signal
    if hasattr(error, "cleanup"):
        result["cleanup"] = error.cleanup
    return result



def command(arguments, *, check=True, timeout=30, input=None, env=None):
    return subprocess.run(arguments, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, check=check, timeout=timeout, input=input, env=env)


def diagnostic(text):
    # Only controlled native test diagnostics. Never print provider/app payloads.
    markers = ("hidden window:", "video result:", "orientation:", "viewport:", "first video frame", "native presentation:", "native OSD:",
               "render context handoff did not complete", "render context was not ready",
               "failed to initialize mpv", "tvOS audio smoke:", "tvOS credentials smoke:",
               "An error was encountered processing the command", "dyld[")
    for line in text.splitlines():
        if any(marker in line for marker in markers):
            print(re.sub(r"https?://\S+", "[redacted-url]", line))


def mpv_log_requested(arguments):
    return (os.environ.get("SPOOL_TEST_MPV_LOG") == "1" and len(arguments) >= 2 and
            arguments[0] == "--child" and
            re.fullmatch(r"mpv-video-item(?:-[a-zA-Z0-9_-]+)?", arguments[1]) is not None)


class Android:
    def __init__(self, phase):
        self.bundle = "com.sachk.spool.tests" if phase == "traditional" else "com.sachk.spool.e2e_tests"
        self.adb = str(Path(os.environ["ANDROID_HOME"]) / "platform-tools" / "adb")
        if not os.environ.get("ANDROID_SERIAL", "").startswith("emulator-"):
            raise RuntimeError("ANDROID_SERIAL must identify the isolated emulator")
        self.call("shell", "run-as", self.bundle, "mkdir", "-p", "files")
        self.receipt = f"/data/user/0/{self.bundle}/files/spool-test-receipt.json"
        self.crash_launch = None

    def call(self, *arguments, **options):
        return command([self.adb, "-s", os.environ["ANDROID_SERIAL"], *arguments], **options)

    def unlink(self, path):
        self.call("shell", "run-as", self.bundle, "rm", "-f", path)

    def read(self, path):
        # Shell-v2 preserves the remote cat exit status; raw exec-out does not.
        process = self.call("shell", "-T", "run-as", self.bundle, "cat", path, check=False)
        if process.returncode:
            raise FileNotFoundError(path)
        return process.stdout
    def stop(self):
        self.call("shell", "am", "force-stop", self.bundle, check=False)

    def device_time(self):
        try:
            result = self.call("shell", "-T", "date", "+%s.%N", check=False, timeout=2)
        except (OSError, subprocess.SubprocessError):
            return None
        value = result.stdout.strip()
        if result.returncode == 0 and re.fullmatch(r"[0-9]{1,12}\.[0-9]{9}", value):
            return float(value)
        return None

    def execute(self, arguments, timeout):
        self.call("shell", "am", "force-stop", self.bundle)
        # adb joins its shell argv; quote the complete extra so the remote shell
        # does not consume selector options as am options. Qt splits on spaces.
        extra = shlex.quote(" ".join(arguments))
        # Qt's debuggable-Activity-only extra, for this native renderer fixture
        # alone. No generic host environment forwarding or production flag.
        debug_extra = (["--es", "extraenvvars_SPOOL_TEST_MPV_LOG", "1"]
                       if mpv_log_requested(arguments) else [])
        started = self.device_time()
        result = self.call("shell", "am", "start", "-W", "-n",
                           f"{self.bundle}/org.qtproject.qt.android.bindings.QtActivity",
                           "--es", "applicationArguments", extra, *debug_extra, check=False)
        if result.returncode or "Error:" in result.stdout:
            raise SelectorStartFailure("Android rejected the native test activity launch")
        deadline = time.monotonic() + timeout
        # am start -W has already waited for the activity launch. A process
        # that dies before the first pid/receipt observation is still a crash,
        # not a reason to wait for the entire selector deadline.
        missing_process = False
        pid = None

        def final_receipt():
            nonlocal pid
            try:
                report = json.loads(self.read(self.receipt))
            except FileNotFoundError:
                return False
            if (not isinstance(report, dict) or report.get("format") != 1 or
                    report.get("nonce") != arguments[-1]):
                raise RuntimeError("Android native receipt has invalid nonce/schema")
            if type(report.get("pid")) is int and report["pid"] > 0:
                pid = report["pid"]
            return report.get("status") != "running"

        try:
            while time.monotonic() < deadline:
                if final_receipt():
                    return None, ""
                process = self.call("shell", "-T", "pidof", "-s", self.bundle, check=False)
                observation = process.stdout.strip()
                if pid is None and process.returncode == 0 and re.fullmatch(r"[1-9][0-9]{0,9}", observation):
                    pid = int(observation)
                # An ADB transport error also returns nonzero, but reports a
                # message rather than a successful shell invocation of pidof.
                absent = process.returncode == 1 and not observation
                if missing_process and absent:
                    if final_receipt():
                        return None, ""
                    self.crash_launch = (pid, started, self.device_time())
                    raise SelectorCrash("native Android selector exited without a final receipt")
                missing_process = absent
                time.sleep(0.2)
            raise TimeoutError("native Android selector exceeded its deadline")
        finally:
            if self.crash_launch is None:
                self.stop()

    def collect_native_diagnostic(self, output, selector):
        if self.crash_launch is None:
            return None
        pid, started, finished = self.crash_launch
        value = {"pid": pid, "launchStarted": started, "launchFinished": finished,
                 "collection": "launch-unidentified"}
        if started is not None and finished is not None and started <= finished:
            value["collection"] = "unavailable"
            deadline = time.monotonic() + ANDROID_CRASH_GRACE
            while (remaining := deadline - time.monotonic()) > 0:
                # crash_dump writes DEBUG using its own PID. The victim PID
                # and package are in the report header, not the log prefix.
                try:
                    report = self.call("logcat", "-d", "-b", "crash", "-b", "main", "-t", "512",
                                       "-v", "long", "-v", "epoch", "-v", "usec", "-v", "printable",
                                       "DEBUG:F", "libc:F", "*:S", check=False, timeout=remaining)
                except (OSError, subprocess.SubprocessError, UnicodeError):
                    break
                if report.returncode != 0:
                    break
                matched = android_crash_fields(report.stdout, self.bundle, pid, started, finished)
                if matched is not None:
                    value.update(matched, collection="matched")
                    if matched.get("frames"):
                        break
                time.sleep(min(0.25, max(0, deadline - time.monotonic())))
        try:
            log = self.call("shell", "-T", "run-as", self.bundle, "tail", "-c", str(NATIVE_REPORT_LIMIT),
                            self.receipt + ".log", check=False, timeout=2)
            if log.returncode == 0:
                value["stages"] = parse_native_stages(log.stdout)
                print_crash_causes(selector, log.stdout)
        except (OSError, subprocess.SubprocessError, UnicodeError):
            pass
        safe = safe_native_diagnostic(value)
        write_journal(output / NATIVE_DIAGNOSTIC_NAME, safe)
        return safe.get("exception", {}).get("signal")

    def capture(self, output, selector):
        # Retain the actual native render buffer, not only the OS home screen
        # reached after the failed phase Activity has stopped.
        native_log = output / "native-output-private.log"
        if selector.startswith("mpv-video-item") and native_log.exists():
            for line in native_log.read_text().splitlines():
                if not line.startswith("native failure frame: "):
                    continue
                path = line.removeprefix("native failure frame: ")
                prefixes = (f"/data/user/0/{self.bundle}/", f"/data/data/{self.bundle}/")
                if (not path.startswith(prefixes) or "/../" in path or
                        not path.endswith("/mpv-video-item-failure.png")):
                    continue
                frame = subprocess.run(
                    [self.adb, "-s", os.environ["ANDROID_SERIAL"], "shell", "-T",
                     "run-as", self.bundle, "cat", path],
                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=15)
                if frame.returncode == 0 and frame.stdout.startswith(b"\x89PNG\r\n\x1a\n"):
                    (output / f"{selector}-native-failure.png").write_bytes(frame.stdout)
                break
        # Screenshots contain only the isolated emulator test applications.
        shot = subprocess.run([self.adb, "-s", os.environ["ANDROID_SERIAL"], "exec-out", "screencap", "-p"],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=15)
        if shot.returncode == 0:
            (output / f"{selector}-failure.png").write_bytes(shot.stdout)


NATIVE_DIAGNOSTIC_NAME = "native-crash-diagnostic.json"
# Printed after a selector's status; tools/ci/infra-failure.py matches each.
STARTUP_KILLED = "infrastructure: killed before runner entry"
RUNNER_ENTRY_KILLED = "infrastructure: killed right after runner entry"
# The selector-listing launch, which runs no selector.
ENUMERATION = "selector-enumeration"
ENUMERATION_KILLED = "infrastructure: killed before listing selectors"
# A launch that ended at runner-entry alone is a kill only this soon after it
# started; recorded kills took 0.9-6.2 s from `simctl launch`.
RUNNER_ENTRY_KILL_SECONDS = 10
# Failed selectors per phase that get host/simulator diagnostics (each ~1 min).
DIAGNOSTIC_CAPTURES = 4


def killed_launch(attempt_directory):
    """The native diagnostic of a simulator launch ended from outside, else None.

    A launched pid, a clean launcher exit, no .ips and no spool-test-crash
    line: the process was ended from outside, not by a catchable fault.
    """
    try:
        value = json.loads((attempt_directory / NATIVE_DIAGNOSTIC_NAME).read_text())
    except (OSError, ValueError):
        return None
    if (isinstance(value, dict) and value.get("collection") == "unavailable" and
            type(value.get("pid")) is int and value.get("launcherExitCode") == 0 and
            value.get("crashCauses") == 0 and isinstance(value.get("stages"), list)):
        return value
    return None


def startup_kill(attempt_directory):
    """The infrastructure line for a simulator selector killed during startup, else None.

    TestRunner writes runner-entry right after opening its log; until
    fixtures-ready it only sets up its receipt and extracts fixtures, and the
    crash handler and every selector come after that. So a kill (killed_launch)
    with no breadcrumb, or runner-entry alone within seconds of the launch,
    means no test code ran.
    """
    value = killed_launch(attempt_directory)
    if value is None:
        return None
    if value.get("stages") == []:
        return STARTUP_KILLED
    started, finished = value.get("launchStarted"), value.get("launchFinished")
    if (value.get("stages") == [{"stage": "runner-entry"}] and
            all(type(stamp) in (int, float) for stamp in (started, finished)) and
            0 <= finished - started <= RUNNER_ENTRY_KILL_SECONDS):
        return RUNNER_ENTRY_KILLED
    return None


def enumeration_kill(attempt_directory):
    """ENUMERATION_KILLED for a selector-listing launch killed from outside, else None.

    `--list` runs no selector and installs no crash handler: TestRunner
    extracts fixtures, prints the registry and only then writes its receipt.
    A kill (killed_launch) before that receipt says nothing about Spool's code.
    """
    value = killed_launch(attempt_directory)
    if value is not None and all(stage in ({"stage": "runner-entry"}, {"stage": "fixtures-ready"})
                                 for stage in value["stages"]):
        return ENUMERATION_KILLED
    return None


def infrastructure_only(results):
    # Every outcome either passed or was a CoreSimulator kill or stall.
    return all(not result.get("diagnosticFailure") and
               (result.get("status") in ("passed", "skipped") or result.get("startupKilled") or
                result.get("controlPlaneTimeout"))
               for result in results.values())


def batched(name):
    # Journeys drive the product app, not the selector bundle.
    return not name.startswith("app-journey")


def credentials_report(device, report, nonce):
    """Admit the Keychain consumer's own receipt; a valid one may say it failed."""
    nested = json.loads(device.read(device.credentials))
    expected = {"case": "tvos-credentials", "nonce": nonce, "saved": True, "loaded": True,
                "removed": True, "writable": True}
    valid = (isinstance(nested, dict) and nested.keys() == expected.keys() and
             nested.get("case") == "tvos-credentials" and nested.get("nonce") == nonce and
             all(type(nested.get(key)) is bool for key in ("saved", "loaded", "removed", "writable")))
    if not valid:
        raise RuntimeError("fresh native Keychain/sandbox receipt is missing or invalid")
    # Preserve a reported failure, but never invent success.
    report["credentials"] = nested
    if nested != expected:
        report.update(status="failed", exitCode=1)
    return report


class Batch:
    """Per-selector outcomes of batched simulator launches, in run order.

    A selector without an outcome starts a new launch with itself and every
    later batched selector (at most `limit`, 0 for all of them).
    """

    def __init__(self, device, names, timeout, limit):
        self.device = device
        self.names = names
        self.timeout = timeout
        self.limit = limit
        self.outcomes = {}

    def receipt(self, name, output):
        if name not in self.outcomes:
            pending = self.names[self.names.index(name):]
            self.outcomes = self.device.run_batch(pending[:self.limit] if self.limit > 0 else pending,
                                                  self.timeout)
        outcome, log = self.outcomes.pop(name)
        try:
            text = log.read_text(encoding="utf-8", errors="replace")
        except OSError:
            text = ""
        descriptor = os.open(output / "native-output-private.log", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
            stream.write(text)
        diagnostic(text)
        if isinstance(outcome, BaseException):
            raise outcome
        return outcome
NATIVE_REPORT_LIMIT = 1024 * 1024
NATIVE_FRAME_LIMIT = 64
ANDROID_CRASH_GRACE = 3
ANDROID_BUILD_ID = re.compile(r"(?:[0-9a-fA-F]{2}){8,32}")
# Fixed vocabulary for the tombstone's abort message, whose text can carry
# application data. The first matching prefix names it; nothing else is kept.
ANDROID_ABORT_KINDS = (
    ("FORTIFY: pthread_mutex_lock called on a destroyed mutex", "destroyed-mutex"),
    ("fdsan: ", "fdsan"),
    ("terminating due to uncaught exception", "uncaught-exception"),
    ("FORTIFY: ", "fortify"),
    ("stack corruption detected", "stack-corruption"),
)
ANDROID_IMAGE = re.compile(r"lib(?:spool-(?:e2e-)?tests_x86_64|Qt6\w{1,30}_x86_64|c|art|android_runtime|mpv)\.so")


def android_crash_fields(text, bundle, pid, started, finished):
    # Printable mode keeps an individual log message on one physical line.
    record = re.compile(r"^\[\s*(\d{1,12}\.\d{3,9})\s+(\d+):\s*\d+ F/(DEBUG|libc)\s*\]"
                        r"\n([^\n]*)\n\n", re.MULTILINE)
    header = re.compile(r"pid: (\d+), tid: (\d+), .* >>> (\S+) <<<$")
    signal_code = r"([1-9][0-9]?) \(SIG[A-Z0-9]+\), code (-?[0-9]{1,10})\b"
    frame_line = re.compile(r"\s*#([0-9]{2,3})\s+pc\s+([0-9a-fA-F]{8,16})\s+(\S+)(?: .*)?$")
    fatals = {}
    reports = []
    active = {}
    for stamp, writer, tag, message in record.findall(text[-NATIVE_REPORT_LIMIT:]):
        stamp, writer = float(stamp), int(writer)
        if not started <= stamp <= finished + ANDROID_CRASH_GRACE:
            continue
        message = message.removesuffix(r"\n")
        if tag == "libc":
            fatal = re.fullmatch(r"Fatal signal " + signal_code +
                                 r".* in tid (\d+) \(.*\), pid (\d+) \(.*\)", message)
            if fatal and stamp <= finished and writer == int(fatal[4]) and int(fatal[1]) <= 64:
                fatals[writer] = (int(fatal[3]), {"signal": int(fatal[1]), "codes": [int(fatal[2])]})
            continue
        if message.startswith(("*** ***", "pid:", "--- ---", "Guest thread information")):
            active.pop(writer, None)
        if identity := header.fullmatch(message):
            victim, thread = int(identity[1]), int(identity[2])
            if identity[3] == bundle and pid in (None, victim):
                body = []
                reports.append((stamp, victim, thread, body))
                active[writer] = body
        elif writer in active:
            active[writer].append(message)

    candidates = []
    for stamp, victim, thread, body in reports:
        fatal_thread, fatal = fatals.get(victim, (None, None))
        if stamp > finished and thread != fatal_thread:
            continue
        result = {"pid": victim, "faultingThread": thread, "frames": [], "images": []}
        images = {}
        backtrace = False
        frame_number = 0
        for message in body:
            if not backtrace:
                if message == "backtrace:":
                    backtrace = True
                elif match := re.match(r"signal " + signal_code, message):
                    if int(match[1]) <= 64:
                        result["exception"] = {"signal": int(match[1]), "codes": [int(match[2])]}
                elif message.startswith("Abort message: '"):
                    text = message.removeprefix("Abort message: '")
                    kind = next((kind for prefix, kind in ANDROID_ABORT_KINDS if text.startswith(prefix)), None)
                    if kind:
                        result["abortKind"] = kind
                continue
            if message.startswith(" NOTE:"):
                continue
            frame = frame_line.fullmatch(message)
            if not frame or int(frame[1]) != frame_number or frame_number == NATIVE_FRAME_LIMIT:
                break
            frame_number += 1
            if not frame[3].startswith("/"):
                continue
            module = frame[3].rsplit("/", 1)[-1]
            build = re.search(r" \(BuildId: (" + ANDROID_BUILD_ID.pattern + r")\)$", message)
            key = (frame[3], build[1].lower() if build else None)
            if key not in images:
                images[key] = len(images)
                image = {"imageIndex": images[key]}
                if ANDROID_IMAGE.fullmatch(module):
                    image["module"] = module
                if build:
                    image["buildId"] = key[1]
                result["images"].append(image)
            result["frames"].append({"imageIndex": images[key], "imageOffset": int(frame[2], 16)})
        if stamp > finished and result.get("exception", fatal)["signal"] != fatal["signal"]:
            continue
        if thread == fatal_thread:
            result.setdefault("exception", fatal)
        if "exception" in result or result["frames"]:
            candidates.append(result)
    if pid in fatals:
        thread, fatal = fatals[pid]
        candidates.append({"pid": pid, "faultingThread": thread, "exception": fatal})
    return max(candidates, key=lambda item: (len(item.get("frames", [])), "exception" in item), default=None)


def simulator_launch_pid(text, bundle):
    # simctl's launch line is separate from the consumer's redirected file
    # descriptors. Never search the app log or infer a PID from receipt data.
    matches = set(re.findall(r"^" + re.escape(bundle) + r":\s*([1-9][0-9]*)\s*$",
                             text, re.MULTILINE))
    return int(matches.pop()) if len(matches) == 1 else None


def ips_timestamp(value):
    if not isinstance(value, str):
        return None
    try:
        stamp = datetime.fromisoformat(value)
        return stamp.timestamp() if stamp.tzinfo is not None else None
    except ValueError:
        try:
            return datetime.strptime(value, "%Y-%m-%d %H:%M:%S.%f %z").timestamp()
        except ValueError:
            return None


def matching_simulator_report(path, launch):
    # Apple's .ips is metadata JSON followed by payload JSON, not one JSON
    # document. Raw strings are used only for private identity checks.
    if path.is_symlink() or path.stat().st_size > NATIVE_REPORT_LIMIT:
        return None
    if path.stat().st_mtime < launch["started"]:
        return None
    with path.open("rb") as stream:
        raw = stream.read(NATIVE_REPORT_LIMIT + 1)
    if len(raw) > NATIVE_REPORT_LIMIT:
        return None
    text = raw.decode("utf-8")
    decoder = json.JSONDecoder()
    metadata, boundary = decoder.raw_decode(text.lstrip())
    payload = json.loads(text.lstrip()[boundary:])
    if not isinstance(metadata, dict) or not isinstance(payload, dict):
        return None
    if type(payload.get("pid")) is not int or payload["pid"] != launch["pid"]:
        return None
    bundle_info = payload.get("bundleInfo")
    if not isinstance(bundle_info, dict) or bundle_info.get("CFBundleIdentifier") != launch["bundle"]:
        return None
    if metadata.get("bundleID", launch["bundle"]) != launch["bundle"]:
        return None
    proc_path = payload.get("procPath")
    if not isinstance(proc_path, str):
        return None
    app = Path(launch["appPath"])
    executable = launch.get("executable")
    if proc_path.startswith(launch["appPath"] + "/"):
        if launch["device"].lower() not in proc_path.lower().split("/"):
            return None
    else:
        # macOS replaces private procPath components with placeholders in IPS
        # reports. Bind that path to the installed Mach-O, not a basename alone.
        # https://developer.apple.com/documentation/xcode/interpreting-the-json-format-of-a-crash-report
        coalition = payload.get("coalitionName")
        prefix = "com.apple.CoreSimulator.SimDevice."
        if (not any(part in ("USER", "*", "...", "<private>") for part in proc_path.split("/"))
                or not isinstance(coalition, str) or not coalition.startswith(prefix)
                or coalition[len(prefix):].casefold() != launch["device"].casefold()
                or not isinstance(executable, str)
                or not proc_path.endswith("/" + app.name + "/" + executable)):
            return None
        images = payload.get("usedImages")
        identities = launch.get("binaryIdentities", [])
        if (not isinstance(images, list) or not identities
                or not any(isinstance(image, dict) and image.get("source") == "P"
                           and image.get("name") == executable
                           and [str(image.get("uuid", "")).lower(), image.get("arch")] in identities
                           for image in images)):
            return None
    captured = ips_timestamp(payload.get("captureTime"))
    if captured is None or not launch["started"] <= captured <= launch["finished"]:
        return None
    return payload


def safe_native_diagnostic(value):
    # Explicit export schema: no arbitrary symbol names, paths, report labels,
    # termination descriptions, registers, raw stacks or application data.
    result = {"format": 1}
    if not isinstance(value, dict):
        raise ValueError("native crash diagnostic schema is not an object")
    for key in ("pid", "faultingThread"):
        if type(value.get(key)) is int and value[key] >= 0:
            result[key] = value[key]
    for key in ("launchStarted", "launchFinished"):
        if type(value.get(key)) in (int, float):
            result[key] = value[key]
    if value.get("collection") in ("matched", "unavailable", "launch-unidentified"):
        result["collection"] = value["collection"]
    if value.get("abortKind") in {kind for _, kind in ANDROID_ABORT_KINDS}:
        result["abortKind"] = value["abortKind"]
    if type(value.get("launcherExitCode")) is int and -64 <= value["launcherExitCode"] <= 255:
        result["launcherExitCode"] = value["launcherExitCode"]
    if type(value.get("crashCauses")) is int and value["crashCauses"] >= 0:
        result["crashCauses"] = value["crashCauses"]
    stages = []
    source_stages = value.get("stages")
    for stage in (source_stages if isinstance(source_stages, list) else [])[:16]:
        if not isinstance(stage, dict):
            continue
        if stage.get("stage") not in ("runner-entry", "fixtures-ready", "selector-entry", "selector-return",
                                      "status-assigned", "receipt-handler-entry", "receipt-handler-return"):
            continue
        clean = {"stage": stage["stage"]}
        if stage["stage"] == "selector-return" and type(stage.get("exitCode")) is int:
            clean["exitCode"] = stage["exitCode"]
        if (stage["stage"] == "receipt-handler-return" and type(stage.get("saved")) is int
                and stage["saved"] in (0, 1)):
            clean["saved"] = int(stage["saved"])
        stages.append(clean)
    result["stages"] = stages
    for field, keys in (("exception", ("type", "signal", "codes")),
                        ("termination", ("code", "flags"))):
        source = value.get(field)
        if not isinstance(source, dict):
            continue
        clean = {key: source[key] for key in keys if key != "codes" and type(source.get(key)) is int}
        if field == "exception" and isinstance(source.get("codes"), list):
            clean["codes"] = [code for code in source["codes"][:8] if type(code) is int]
        result[field] = clean
    for field in ("frames", "lastExceptionFrames"):
        frames = []
        source_frames = value.get(field)
        for frame in (source_frames if isinstance(source_frames, list) else [])[:NATIVE_FRAME_LIMIT]:
            if (isinstance(frame, dict) and type(frame.get("imageIndex")) is int and
                    type(frame.get("imageOffset")) is int and
                    frame["imageIndex"] >= 0 and frame["imageOffset"] >= 0):
                frames.append({"imageIndex": frame["imageIndex"], "imageOffset": frame["imageOffset"]})
        result[field] = frames
    images = []
    source_images = value.get("images")
    for image in (source_images if isinstance(source_images, list) else [])[:NATIVE_FRAME_LIMIT * 2]:
        if (not isinstance(image, dict) or type(image.get("imageIndex")) is not int
                or image["imageIndex"] < 0):
            continue
        clean = {"imageIndex": image["imageIndex"]}
        identifier = image.get("uuid")
        if isinstance(identifier, str) and re.fullmatch(
                r"[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}", identifier):
            clean["uuid"] = str(uuid.UUID(identifier))
        if image.get("arch") in ("arm64", "arm64e", "arm64_32", "x86_64", "x86_64h", "arm", "i386"):
            clean["arch"] = image["arch"]
        module = image.get("module")
        if isinstance(module, str) and ANDROID_IMAGE.fullmatch(module):
            clean["module"] = module
        build_id = image.get("buildId")
        if isinstance(build_id, str) and ANDROID_BUILD_ID.fullmatch(build_id):
            clean["buildId"] = build_id.lower()
        images.append(clean)
    result["images"] = images
    return result


def native_report_fields(payload):
    # Darwin exception numbers and POSIX signal numbers, not free-form Apple
    # descriptions. Image offsets can be symbolicated against UUID-matched
    # build binaries privately; unreviewed function/symbol strings stay private.
    exception = payload.get("exception", {})
    exception = exception if isinstance(exception, dict) else {}
    types = {"EXC_BAD_ACCESS": 1, "EXC_BAD_INSTRUCTION": 2, "EXC_ARITHMETIC": 3,
             "EXC_EMULATION": 4, "EXC_SOFTWARE": 5, "EXC_BREAKPOINT": 6,
             "EXC_SYSCALL": 7, "EXC_MACH_SYSCALL": 8, "EXC_RPC_ALERT": 9,
             "EXC_CRASH": 10, "EXC_RESOURCE": 11, "EXC_GUARD": 12, "EXC_CORPSE_NOTIFY": 13}
    codes = exception.get("rawCodes", [])
    signal_name = exception.get("signal")
    number = getattr(signal, signal_name, None) if isinstance(signal_name, str) else None
    result = {"exception": {"codes": codes if isinstance(codes, list) else []},
              "termination": payload.get("termination", {})}
    if isinstance(exception.get("type"), str) and exception["type"] in types:
        result["exception"]["type"] = types[exception["type"]]
    if isinstance(number, signal.Signals):
        result["exception"]["signal"] = int(number)
    threads = payload.get("threads", [])
    faulting = payload.get("faultingThread")
    if isinstance(threads, list) and type(faulting) is int and 0 <= faulting < len(threads):
        result["faultingThread"] = faulting
        thread = threads[faulting]
        if isinstance(thread, dict) and isinstance(thread.get("frames"), list):
            result["frames"] = thread["frames"][:NATIVE_FRAME_LIMIT]
    backtrace = payload.get("lastExceptionBacktrace")
    if isinstance(backtrace, list):
        result["lastExceptionFrames"] = backtrace[:NATIVE_FRAME_LIMIT]
    indexes = {frame.get("imageIndex") for field in ("frames", "lastExceptionFrames")
               for frame in result.get(field, []) if isinstance(frame, dict)
               and type(frame.get("imageIndex")) is int}
    images = payload.get("usedImages", [])
    result["images"] = [dict(images[index], imageIndex=index) for index in sorted(indexes)
                        if isinstance(images, list) and 0 <= index < len(images)
                        and isinstance(images[index], dict)]
    return safe_native_diagnostic(result)


def native_log_tail(path):
    if not path.is_file() or path.is_symlink():
        return ""
    # Only the final bounded private log window is needed for return/atexit
    # breadcrumbs; renderer debug output must not make collection unbounded.
    with path.open("rb") as stream:
        stream.seek(max(0, path.stat().st_size - NATIVE_REPORT_LIMIT))
        return stream.read(NATIVE_REPORT_LIMIT).decode("utf-8", errors="replace")


def native_stages(path):
    return parse_native_stages(native_log_tail(path))


def print_crash_causes(selector, text):
    """Print what tests/CrashReport.cpp wrote before the selector died, under
    the desktop supervisor's rule: cause lines only, none with a URL. Returns
    how many spool-test-crash lines there were, printed or not."""
    lines = [line.strip() for line in text.splitlines() if line.startswith("spool-test-crash: ")]
    causes = [line[:512] for line in lines if line != "spool-test-crash: backtrace" and "://" not in line]
    for cause in causes[-4:]:
        print(f"{selector}: {cause}", flush=True)
    return len(lines)


FAILURE_CAUSE = re.compile(r"^(?:spool-test-require: |FAIL!  : )")
QTEST_LOCATION = re.compile(r"^\s*Loc: \[(?:.*[/\\])?([^/\\\]]{1,120}\([0-9]{1,7}\))\]\s*$")
FAILURE_CAUSES = 8


def failure_causes(text):
    """Why a selector failed, as its private log may be quoted outside the
    runner: lines of the shared require and QtTest's FAIL! with its source
    file and line, scrubbed like app logs (apple/diagnostics.py) and none
    left holding a URL."""
    causes = []
    failed_check = False
    for line in text.splitlines():
        location = QTEST_LOCATION.match(line)
        if location:
            if failed_check:
                causes.append(f"   Loc: [{location[1]}]")
            failed_check = False
            continue
        failed_check = False
        if not FAILURE_CAUSE.match(line):
            continue
        cause = diagnostics.redact_line(line)[:400]
        if "://" not in cause and "retained at" not in cause:
            causes.append(cause)
            failed_check = cause.startswith("FAIL!  : ")
    return causes[:FAILURE_CAUSES]


def parse_native_stages(text):
    pattern = re.compile(r"^native stage: (runner-entry|fixtures-ready|selector-entry|selector-return|status-assigned|"
                         r"receipt-handler-entry|receipt-handler-return)"
                         r"(?: (exitCode=-?[0-9]{1,10}|saved=[01]))?\s*$")
    stages = []
    for line in text.splitlines():
        if match := pattern.fullmatch(line):
            stage = {"stage": match[1]}
            if match[2]:
                key, number = match[2].split("=")
                stage[key] = int(number)
            stages.append(stage)
    return stages[-16:]


class TvOS:
    def __init__(self, platform, phase):
        self.bundle = "com.sachk.spool.tests" if phase == "traditional" else "com.sachk.spool.e2e-tests"
        self.device = os.environ["SPOOL_TVOS_DEVICE"]
        self.simulator = Simulator(self.device, platform)
        self.container = self.simulator.container(self.bundle, "data")
        self.receipt = str(self.container / "tmp" / "spool-test-receipt.json")
        self.credentials = self.container / "tmp" / "tvos-credentials-result.json"
        self.app_path = str(self.simulator.container(self.bundle, "app"))
        with (Path(self.app_path) / "Info.plist").open("rb") as stream:
            metadata = plistlib.load(stream)
        self.executable = metadata["CFBundleExecutable"]
        if (metadata.get("CFBundleIdentifier") != self.bundle or
                not isinstance(self.executable, str) or
                not re.fullmatch(r"[a-zA-Z0-9_-]+", self.executable)):
            raise RuntimeError("installed simulator selector bundle identity is invalid")
        binary = command(["xcrun", "dwarfdump", "--uuid", str(Path(self.app_path) / self.executable)]).stdout
        self.binary_identities = [
            [str(uuid.UUID(identifier)), arch]
            for identifier, arch in re.findall(
                r"^UUID: ([0-9a-fA-F-]{36}) \((arm64|arm64e|x86_64|x86_64h)\) ", binary, re.MULTILINE)
        ]
        if not self.binary_identities:
            raise RuntimeError("installed simulator selector binary identity is unavailable")
        self.launch = None
        self.console = ""
        # The ending selector's breadcrumbs, and every log the process wrote.
        self.stage_logs = []
        self.launch_logs = []
        self.launches = 0

    def unlink(self, path):
        Path(path).unlink(missing_ok=True)

    def read(self, path):
        return Path(path).read_text()

    def execute(self, arguments, timeout):
        self.launch = {"bundle": self.bundle, "device": self.device, "appPath": self.app_path,
                       "executable": self.executable, "binaryIdentities": self.binary_identities,
                       "started": time.time(), "pid": None,
                       "selector": (arguments[1] if len(arguments) >= 2 and arguments[0] == "--child" else
                                    ENUMERATION if arguments[:1] == ["--list"] else None),
                       "nonce": arguments[-1]}
        self.console = ""
        self.launches += 1
        launch_env = dict(os.environ)
        launch_env.pop("SIMCTL_CHILD_SPOOL_TEST_MPV_LOG", None)
        if mpv_log_requested(arguments):
            launch_env["SIMCTL_CHILD_SPOOL_TEST_MPV_LOG"] = "1"
        try:
            native_log = Path(self.receipt + ".log")
            process = self.simulator.launch(self.bundle, Path(self.app_path) / self.executable, arguments, timeout,
                                            observed=lambda: Path(self.receipt).exists() or native_log.exists(),
                                            env=launch_env)
            self.console = process.stdout
            self.launch["launcherExitCode"] = process.returncode
        except subprocess.TimeoutExpired as error:
            captured = error.stdout or ""
            self.console = captured.decode("utf-8", errors="replace") if isinstance(captured, bytes) else captured
            raise
        finally:
            self.launch["finished"] = time.time()
            self.launch["pid"] = simulator_launch_pid(self.console, self.bundle)
        if (process.returncode and
                "An error was encountered processing the command" in process.stdout and
                not Path(self.receipt).exists()):
            raise SelectorStartFailure("Apple simulator rejected the native consumer launch")
        return process.returncode, process.stdout

    def stop(self):
        self.simulator.call("terminate", self.bundle, check=False, timeout=10)

    def stages(self):
        return [stage for path in self.stage_logs for stage in native_stages(path)][-16:]

    def run_batch(self, names, timeout):
        """Run `names` in order in one app launch.

        Returns {name: report, or the exception that selector ends with} for
        every selector this launch reached; the last entry may be the one that
        ended the process early. The caller relaunches for the rest.
        """
        directory = self.container / "tmp" / "spool-test-batch"
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir(parents=True)
        nonce = uuid.uuid4().hex
        self.unlink(self.credentials)
        runner_log = directory / "runner.log"
        arguments = ["--batch", ",".join(names), "--batch-dir", str(directory), "--nonce", nonce,
                     "--log", str(runner_log)]
        self.launch = {"bundle": self.bundle, "device": self.device, "appPath": self.app_path,
                       "executable": self.executable, "binaryIdentities": self.binary_identities,
                       "started": time.time(), "pid": None, "selector": names[0], "nonce": nonce}
        self.console = ""
        self.stage_logs = [runner_log, directory / f"{names[0]}.log"]
        self.launch_logs = list(self.stage_logs)
        self.launches += 1
        launch_env = dict(os.environ)
        launch_env.pop("SIMCTL_CHILD_SPOOL_TEST_MPV_LOG", None)
        ended = None
        try:
            # Each selector's running receipt renews its own execution budget.
            process = self.simulator.launch(self.bundle, Path(self.app_path) / self.executable, arguments, timeout,
                                            observed=runner_log.exists,
                                            progress=lambda: sum(1 for _ in directory.glob("*.json")),
                                            env=launch_env)
            self.console = process.stdout
            self.launch["launcherExitCode"] = process.returncode
            if (process.returncode and "An error was encountered processing the command" in process.stdout and
                    not runner_log.exists()):
                ended = SelectorStartFailure("Apple simulator rejected the native consumer launch")
        except subprocess.TimeoutExpired as error:
            captured = error.stdout or ""
            self.console = captured.decode("utf-8", errors="replace") if isinstance(captured, bytes) else captured
            ended = error
        finally:
            self.launch["finished"] = time.time()
            self.launch["pid"] = simulator_launch_pid(self.console, self.bundle)
        outcomes = {}

        def ending(index, name):
            # This selector ended the launch: its own breadcrumbs (the runner's
            # too if it was first), and every log the process wrote.
            self.launch["selector"] = name
            logs = [directory / f"{done}.log" for done in names[:index + 1]]
            self.stage_logs = [runner_log, logs[-1]] if index == 0 else [logs[-1]]
            self.launch_logs = [runner_log, *logs]

        for index, name in enumerate(names):
            log = directory / f"{name}.log"
            try:
                report = json.loads((directory / f"{name}.json").read_text())
            except (OSError, ValueError):
                report = None
            if not isinstance(report, dict) or report.get("nonce") != nonce:
                # Not started: the process ended before or between selectors.
                # The first selector without a receipt carries that ending.
                outcomes[name] = (ended or SelectorCrash("native selector exited without a final receipt"), log)
                ending(index, name)
                break
            if report.get("status") == "running":
                outcomes[name] = (ended or SelectorCrash("native selector crashed before its final receipt"), log)
                ending(index, name)
                break
            code = report.get("exitCode")
            status = report.get("status")
            if (report.get("selector") != name or type(code) is not int or
                    status not in ("passed", "failed", "skipped") or
                    (status == "passed" and code != 0) or (status == "skipped" and code != 77) or
                    (status == "failed" and code in (0, 77))):
                outcomes[name] = (RuntimeError("native selector result is invalid"), log)
                break
            outcome = report
            if name == "tvos-credentials":
                try:
                    outcome = credentials_report(self, report, nonce)
                except (OSError, ValueError, RuntimeError) as error:
                    outcome = error
            outcomes[name] = (outcome, log)
            if not report.get("returned"):
                # The selector ended the process itself (exit or requirement).
                ending(index, name)
                break
        return outcomes

    def capture(self, output, selector):
        frame = self.container / "tmp" / "mpv-video-item-failure.png"
        if selector.startswith("mpv-video-item") and frame.exists():
            (output / f"{selector}-failure.png").write_bytes(frame.read_bytes())

    def collect_native_diagnostic(self, output, selector):
        if self.launch is None or self.launch["selector"] != selector:
            return
        # Every log this launch wrote: a fault between batched selectors can
        # land in the previous selector's log before stderr moves on.
        causes = print_crash_causes(selector, "\n".join(native_log_tail(path) for path in self.launch_logs))
        write_journal(output / "native-launch-private.json", self.launch)
        descriptor = os.open(output / "simctl-console-private.log",
                             os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
            stream.write(self.console)
        value = {"launchStarted": self.launch["started"], "launchFinished": self.launch["finished"],
                 "launcherExitCode": self.launch.get("launcherExitCode"),
                 "stages": self.stages(), "crashCauses": causes,
                 "collection": "unavailable"}
        if self.launch["pid"] is None:
            value["collection"] = "launch-unidentified"
        else:
            value["pid"] = self.launch["pid"]
            # Delayed OS report publication is bounded independently of the
            # selector timeout. No retries/relaunches, and no cleanup-generated
            # crash can match the pre-cleanup captureTime window.
            reports = (Path.home() / "Library/Logs/DiagnosticReports", Path("/Library/Logs/DiagnosticReports"))
            deadline = time.monotonic() + 5
            examined = set()
            parsed = 0
            while time.monotonic() < deadline and parsed < 128:
                for path in (path for root in reports for path in root.glob(self.executable + "*.ips")):
                    if time.monotonic() >= deadline or parsed >= 128:
                        break
                    try:
                        stat = path.stat()
                        identity = (path, stat.st_mtime_ns, stat.st_size)
                        if identity in examined or stat.st_mtime < self.launch["started"]:
                            continue
                        examined.add(identity)
                        parsed += 1
                        payload = matching_simulator_report(path, self.launch)
                    except (OSError, ValueError, UnicodeError):
                        continue
                    if payload is not None:
                        value.update(native_report_fields(payload))
                        value.update(collection="matched", stages=self.stages())
                        write_journal(output / NATIVE_DIAGNOSTIC_NAME, safe_native_diagnostic(value))
                        return
                time.sleep(min(0.25, max(0, deadline - time.monotonic())))
        write_journal(output / NATIVE_DIAGNOSTIC_NAME, safe_native_diagnostic(value))


def receipt(device, arguments, timeout, selector=None, output=None):
    nonce = uuid.uuid4().hex
    if isinstance(device, Android):
        device.crash_launch = None
    if isinstance(device, TvOS):
        # Failures before execute must never reuse the previous selector/list PID.
        device.launch = None
        device.console = ""
    device.unlink(device.receipt)
    log_path = device.receipt + ".log"
    device.unlink(log_path)
    if isinstance(device, TvOS):
        device.stage_logs = device.launch_logs = [Path(log_path)]
    if selector == "tvos-credentials":
        device.unlink(device.credentials)
        # Existing native credentials consumer requires a positional nonce.
        arguments = [*arguments, nonce]
    arguments = [*arguments, "--log", log_path, "--receipt", device.receipt, "--nonce", nonce]
    launcher_code, text = device.execute(arguments, timeout)
    log_missing = False
    try:
        text = device.read(log_path)
    except FileNotFoundError:
        log_missing = True
    if output is not None:
        descriptor = os.open(output / "native-output-private.log", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(descriptor, "w", encoding="utf-8") as log:
            log.write(text)
    diagnostic(text)
    try:
        report = json.loads(device.read(device.receipt))
    except FileNotFoundError as error:
        raise SelectorCrash("native selector exited without a final receipt") from error
    if not isinstance(report, dict) or report.get("format") != 1 or report.get("nonce") != nonce:
        raise RuntimeError("missing, stale, or invalid native test receipt")
    if report.get("status") == "running":
        raise SelectorCrash("native selector crashed before its final receipt")
    if output is not None and log_missing:
        raise RuntimeError("native selector did not retain its requested private diagnostic log")
    if selector is None:
        names = report.get("selectors")
        if launcher_code not in (None, 0):
            raise RuntimeError("native selector enumeration launcher failed")
        if report.get("status") != "passed" or type(report.get("exitCode")) is not int or report["exitCode"] != 0:
            raise RuntimeError("native selector enumeration failed")
        if (not isinstance(names, list) or not names or
                any(not isinstance(name, str) or not re.fullmatch(r"[a-zA-Z0-9_-]+", name) for name in names) or
                len(set(names)) != len(names)):
            raise RuntimeError("native selector registry is empty or invalid")
        return names
    status = report.get("status")
    code = report.get("exitCode")
    if (report.get("selector") != selector or type(code) is not int or
            status not in ("passed", "failed", "skipped") or
            (status == "passed" and code != 0) or (status == "skipped" and code != 77) or
            (status == "failed" and code in (0, 77))):
        raise RuntimeError("native selector result is invalid")
    if launcher_code not in (None, 0, code):
        raise RuntimeError("native launcher exit disagrees with the consumer receipt")
    if selector == "tvos-credentials":
        return credentials_report(device, report, nonce)
    return report


ANDROID_JOURNEY_LOG = "app-journey-logcat.txt"
ANDROID_STARTUP_LINE = re.compile(
    r"(?:\[\s*\d+ ms\] )?\bstartup: (?:exec_to_main_ms=-?\d+ static_init_ms=-?\d+\.\d+|"
    r"constructing QGuiApplication|QGuiApplication constructed|restoring saved provider accounts|"
    r"(?:prepareForUiSurface completed in|QML source loaded in|first event-loop turn at|"
    r"entering event loop at|first frame (?:begin|sync_begin|sync_end|render_begin|render_end|swapped|end) at) "
    r"\d+ ms)$")


class JourneyOwner:
    """Adapter-owned resources; the disposable host controller never owns cleanup."""

    def __init__(self, platform, directory, nonce, regression=None):
        if os.environ.get("SPOOL_E2E_ISOLATED_DEVICE") != "1":
            raise RuntimeError("mobile journey requires a driver-owned isolated emulator")
        self.platform = platform
        self.directory = directory
        self.nonce = nonce
        self.regression = regression
        self.ready = threading.Event()
        self.bundle = (os.environ.get("SPOOL_E2E_TVOS_BUNDLE", "com.sachk.spool")
                       if platform in ("tvos", "ios") else "com.sachk.spool")
        self.device = os.environ["ANDROID_SERIAL" if platform == "android" else "SPOOL_TVOS_DEVICE"]
        if platform == "android" and not self.device.startswith("emulator-"):
            raise RuntimeError("Android journey requires an isolated emulator serial")
        self.tool = (os.environ.get("SPOOL_E2E_ADB") or
                     str(Path(os.environ["ANDROID_HOME"]) / "platform-tools" / "adb")
                     if platform == "android" else os.environ.get("SPOOL_E2E_XCRUN", "xcrun"))
        self.process = None
        self.pending_launch = None
        self.mappings = []
        self.app_path = None
        self.data_path = None
        self.launches = []
        self.artifact_failure = False
        self.failure_captured = False
        self.cleanup_timeout = None
        if platform in ("tvos", "ios"):
            simulator = Simulator(self.device, platform, self.tool)
            self.app_path = str(simulator.container(self.bundle, "app"))
            self.data_path = str(simulator.container(self.bundle, "data"))
        self.persist()

    def persist_launches(self):
        write_journal(self.directory / "product-launches-private.json",
                      {"format": 1, "bundle": self.bundle, "container": self.data_path, "launches": self.launches})

    def call(self, *arguments, **options):
        if self.platform == "android":
            return command([self.tool, "-s", self.device, *arguments], **options)
        argv = [self.tool, "simctl", *arguments]
        try:
            return command(argv, **options)
        except subprocess.TimeoutExpired as error:
            # A journey can already own a live app. Retry without rebooting it.
            print(f"Apple simulator: {failure_detail(error)}; retrying journey simctl call", flush=True)
        try:
            return command(argv, **options)
        except subprocess.TimeoutExpired as error:
            # The journey's launch has no --console. This deadline measures the
            # simctl request, even when the app has already started.
            error.control_plane = True
            raise

    def persist(self):
        # Intent is durable BEFORE each mutating OS command, including its exact
        # endpoint. No capability, provider payload or product log belongs here.
        write_journal(self.directory / "ownership-private.json",
                      {"format": 1, "nonce": self.nonce, "platform": self.platform,
                       "device": self.device, "bundle": self.bundle, "process": self.process,
                       "pendingLaunch": self.pending_launch, "mappings": self.mappings})

    def running_pid(self):
        if self.platform == "android":
            result = self.call("shell", "pidof", "-s", self.bundle, check=False)
            text = result.stdout.strip()
            if result.returncode and self.call("get-state").stdout.strip() != "device":
                raise OwnershipError("Android process observation requires a connected emulator")
            return int(text) if text.isdecimal() else None
        listing = self.call("spawn", self.device, "launchctl", "list").stdout
        for line in listing.splitlines():
            fields = line.split()
            if (len(fields) == 3 and fields[0].isdecimal() and
                    fields[2].startswith(f"UIKitApplication:{self.bundle}[")):
                return int(fields[0])
        return None

    def identity(self, pid):
        if self.platform == "android":
            result = self.call("shell", "-T", "run-as", self.bundle, "cat", f"/proc/{pid}/stat", check=False)
            if result.returncode:
                if self.call("get-state").stdout.strip() != "device":
                    raise OwnershipError("Android process observation requires a connected emulator")
                exists = self.call("shell", "run-as", self.bundle, "test", "-d", f"/proc/{pid}", check=False)
                if exists.returncode != 1:
                    raise OwnershipError("owned Android process birth identity could not be read")
                return None
            fields = result.stdout.rsplit(") ", 1)
            if len(fields) != 2 or len(fields[1].split()) < 20:
                raise OwnershipError("Android process birth identity is unavailable")
            return fields[1].split()[19]  # Linux stat field 22, starttime.
        result = command(["ps", "-p", str(pid), "-o", "lstart=", "-o", "command="],
                         check=False, env=dict(os.environ, LC_ALL="C"))
        if not result.stdout.strip():
            return None
        # Simulator PIDs are host PIDs. Never signal an unrelated/recycled PID.
        text = result.stdout.strip()
        if self.app_path + "/" not in text:
            return None  # The original app is gone; a recycled PID is not ours.
        return text[:24]

    def mappings_now(self, kind):
        rows = self.call(kind, "--list").stdout.splitlines()
        return [tuple(row.split()) for row in rows if len(row.split()) == 3]

    def map(self, kind, local, remote):
        if any(row[1] == local for row in self.mappings_now(kind)):
            raise OwnershipError("journey mapping endpoint is already owned by another consumer")
        mapping = {"kind": kind, "local": local, "remote": remote, "nonce": self.nonce}
        self.mappings.append(mapping)
        self.persist()
        # --no-rebind closes the observation/creation race without replacing
        # another consumer's endpoint. Retain uncertain intents for cleanup.
        result = self.call(kind, "--no-rebind", local, remote, check=False)
        if result.returncode:
            # A definitive rejection created nothing. In particular, do not
            # remove a racing consumer's endpoint even if its tuple matches.
            self.mappings.remove(mapping)
            self.persist()
            raise OwnershipError("OS rejected creation of the owned journey mapping")

    def recover_launch(self):
        if self.pending_launch is not None and self.process is None:
            pid = self.running_pid()
            if pid:
                birth = self.identity(pid)
                if birth is None:
                    return
                if self.platform == "android" and int(birth) < self.pending_launch["minimumBirth"]:
                    raise OwnershipError("refusing to own an Android process predating the launch")
                if (self.platform in ("tvos", "ios") and
                        time.mktime(time.strptime(birth, "%a %b %d %H:%M:%S %Y")) <
                        self.pending_launch["started"] - 1):
                    raise OwnershipError("refusing to own a simulator process predating the launch")
                self.process = {"pid": pid, "birth": birth, "nonce": self.nonce}
                self.persist()

    def stop_product(self):
        self.recover_launch()
        if self.process is not None:
            pid = self.process["pid"]
            if self.identity(pid) == self.process["birth"]:
                if self.platform == "android":
                    self.call("shell", "run-as", self.bundle, "kill", "-9", str(pid), check=False)
                else:
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                deadline = time.monotonic() + 10
                while self.identity(pid) == self.process["birth"] and time.monotonic() < deadline:
                    time.sleep(0.1)
                if self.identity(pid) == self.process["birth"]:
                    raise OwnershipError("owned production app survived cleanup")
        self.process = None
        self.pending_launch = None
        self.persist()

    def capture_android_failure(self, pid, process_alive):
        # Capture the live screen before issuing any other diagnostics or stopping
        # the app. Failures of individual adb commands cannot prevent cleanup.
        try:
            shot = subprocess.run([self.tool, "-s", self.device, "exec-out", "screencap", "-p"],
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=4)
            if shot.returncode == 0 and shot.stdout.startswith(b"\x89PNG\r\n\x1a\n"):
                (self.directory / "app-journey-product-failure.png").write_bytes(shot.stdout)
        except (OSError, subprocess.SubprocessError):
            pass

        def capture(*arguments):
            try:
                result = self.call(*arguments, check=False, timeout=4)
                if result.returncode == 0:
                    return result.stdout.splitlines()
            except (OSError, subprocess.SubprocessError, UnicodeError):
                pass
            return []

        logs = {"logcat tail": capture("logcat", "-d", "-v", "threadtime", "-t", "250")}
        startup = []
        threads = []
        if pid is not None:
            logs[f"logcat pid {pid}"] = capture("logcat", "-d", "-v", "threadtime", f"--pid={pid}")[-250:]
            startup = capture("shell", "-T", "run-as", self.bundle, "grep", "-F", shlex.quote("startup: "),
                              "files/logs/spool.log")
        if process_alive:
            script = (f'for t in /proc/{pid}/task/*; do [ -r "$t/comm" ] || continue; '
                      'printf "%s\\t%s\\t%s\\n" "${t##*/}" "$(cat "$t/comm")" "$(cat "$t/wchan")"; done')
            threads = capture("shell", "-T", "run-as", self.bundle, "sh", "-c", shlex.quote(script))

        activity = capture("shell", "-T", "dumpsys", "activity", "top")
        windows = capture("shell", "-T", "dumpsys", "window")
        # Retain raw Android diagnostics locally. The upload contains only
        # structured log metadata, known startup lines, and window/thread state.
        with (self.directory / "android-diagnostics-private.log").open("w", encoding="utf-8") as private:
            for heading, lines in (*logs.items(), ("dumpsys window", windows)):
                private.write(f"[{heading}]\n" + "\n".join(lines) + "\n")

        component = r"[\w.$]+/[\w.$]+"
        safe = {heading: [] for heading in logs}
        for heading, lines in logs.items():
            for line in lines:
                entry = re.fullmatch(r"(\d\d-\d\d \d\d:\d\d:\d\d\.\d{3}\s+\d+\s+\d+ "
                                     r"[VDIWEFS] [\w.$-]+)\s*: (.*)", line)
                if entry:
                    breadcrumb = ANDROID_STARTUP_LINE.search(entry[2]) if entry[1].endswith(" Spool") else None
                    safe[heading].append(entry[1] + (": " + breadcrumb[0] if breadcrumb else ""))
        safe["activity classes"] = [match[1] + match[2] if match[2].startswith(".") else match[2]
                                    for line in activity
                                    if (match := re.match(r"\s*ACTIVITY ([\w.$]+)/([\w.$]+)\s", line))]
        safe["dumpsys window"] = []
        for line in windows:
            match = re.match(rf"\s*(Window #\d+|mCurrentFocus|mFocusedApp).*?\bu\d+ "
                             rf"((?:Splash Screen )?{component}|Splash Screen [\w.$]+)[\s}}]", line)
            if match:
                safe["dumpsys window"].append(f"{match[1]} {match[2]}")
            fields = re.findall(r"\b(?:mHasSurface=(?:true|false)|mViewVisibility=0x[0-9a-f]+)", line)
            if fields:
                safe["dumpsys window"].append(" ".join(fields))
        safe["spool.log startup"] = [match[0] for line in startup if (match := ANDROID_STARTUP_LINE.search(line))][-100:]
        safe["thread wchan"] = [line for line in threads
                               if re.fullmatch(r"\d+\t[\w.:() -]{1,15}\t[\w.]+", line)]
        (self.directory / ANDROID_JOURNEY_LOG).write_text(
            "\n".join(f"[{heading}]\n" + ("\n".join(lines) or "unavailable") for heading, lines in safe.items()) + "\n",
            encoding="utf-8")

    def cleanup(self, failed=False):
        errors = ["artifact-retain"] if self.artifact_failure else []
        pid = self.process["pid"] if self.process else None
        try:
            self.recover_launch()
            pid = self.process["pid"] if self.process else None
            if failed and self.platform == "android" and not self.failure_captured:
                self.failure_captured = True
                try:
                    process_alive = pid is not None and self.identity(pid) == self.process["birth"]
                    self.capture_android_failure(pid, process_alive)
                except (OSError, ValueError, RuntimeError, subprocess.SubprocessError):
                    pass  # Diagnostic I/O must not prevent retiring the process or mappings.
            self.stop_product()
        except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
            if control_plane_timeout(error):
                self.cleanup_timeout = error
                errors.append("product-stop-control-plane-timeout")
            else:
                errors.append("product-stop")
        for mapping in list(self.mappings):
            try:
                rows = self.mappings_now(mapping["kind"])
                matching = [row for row in rows if row[1] == mapping["local"]]
                if matching:
                    if (len(matching) != 1 or matching[0][2] != mapping["remote"] or
                            (mapping["kind"] == "forward" and matching[0][0] != self.device)):
                        raise RuntimeError("mapping ownership changed; refusing unrelated removal")
                    self.call(mapping["kind"], "--remove", mapping["local"])
                if any(row[1] == mapping["local"] for row in self.mappings_now(mapping["kind"])):
                    raise RuntimeError("owned mapping survived cleanup")
                self.mappings.remove(mapping)
                self.persist()
            except (OSError, RuntimeError, subprocess.SubprocessError):
                errors.append("mapping-remove")
        result = {"format": 1, "nonce": self.nonce, "platform": self.platform,
                  "pid": pid, "productGone": self.process is None and self.pending_launch is None,
                  "ownedMappingsGone": not self.mappings, "errors": errors}
        try:
            write_journal(self.directory / "cleanup-result.json", result)
        except OSError:
            errors.append("journal-write")
        return result

    def artifact_source(self, directory):
        source = Path(directory).resolve()
        if source.parent != self.directory.resolve() or not source.name.startswith("app-journey-"):
            raise OwnershipError("journey image source escaped its private attempt")
        return source

    def dispatch(self, operation, value):
        if operation == "prepare":
            if self.running_pid():
                raise OwnershipError("production bundle is already running; refusing unrelated app cleanup")
            if self.platform == "android":
                if "Success" not in self.call("shell", "pm", "clear", self.bundle).stdout:
                    raise OwnershipError("isolated production application sandbox could not be reset")
                # The first download asks to send notifications. Its system dialog
                # would still cover the display when we check the video plane.
                if int(self.call("shell", "getprop", "ro.build.version.sdk").stdout) >= 33:
                    self.call("shell", "pm", "grant", self.bundle, "android.permission.POST_NOTIFICATIONS")
                port = value["reversePort"]
                if type(port) is not int or not 0 < port < 65536:
                    raise OwnershipError("invalid journey fixture endpoint")
                self.map("reverse", f"tcp:{port}", f"tcp:{port}")
                return {}
            return {"container": self.data_path}
        if operation == "launch":
            if self.process is not None or self.running_pid():
                raise OwnershipError("production bundle is already running")
            arguments = value["arguments"]
            if (not isinstance(arguments, list) or not arguments or
                    any(not isinstance(arg, str) for arg in arguments)):
                raise OwnershipError("invalid production launch arguments")
            epoch = 0
            if self.platform == "android":
                epoch = int(self.call("shell", "date", "+%s").stdout.strip())
                uptime = self.call("shell", "cat", "/proc/uptime").stdout.split()[0]
                ticks = self.call("shell", "getconf", "CLK_TCK").stdout.strip()
                self.pending_launch = {"minimumBirth": int(float(uptime) * int(ticks))}
            else:
                self.pending_launch = {"started": time.time()}
            self.persist()
            launch_logs = {}
            if self.platform == "android":
                launched = self.call("shell", "am", "start", "-W", "-n",
                                     f"{self.bundle}/com.sachk.spool.SpoolActivity", "--es",
                                     "applicationArguments", shlex.quote(" ".join(arguments)))
                if "Error:" in launched.stdout:
                    raise SelectorStartFailure("Android rejected the production activity launch")
            else:
                index = len(self.launches) + 1
                stdout_path = self.directory / f"product-launch-{index}-stdout-private.log"
                stderr_path = self.directory / f"product-launch-{index}-stderr-private.log"
                for log_path in (stdout_path, stderr_path):
                    descriptor = os.open(log_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
                    os.close(descriptor)
                launch_logs = {"stdout": str(stdout_path), "stderr": str(stderr_path)}
                launched = self.call("launch", f"--stdout={stdout_path}", f"--stderr={stderr_path}",
                                     self.device, self.bundle, *arguments)
                match = re.search(r":\s*([0-9]+)\s*$", launched.stdout)
                launched_pid = int(match[1]) if match else None
                self.launches.append({"index": index, "pid": launched_pid,
                                      "started": self.pending_launch["started"], **launch_logs})
                self.persist_launches()
                if launched_pid is not None:
                    birth = self.identity(launched_pid)
                    if birth is not None:
                        self.process = {"pid": launched_pid, "birth": birth, "nonce": self.nonce}
                        self.persist()
            self.recover_launch()
            if self.process is None:
                raise OwnershipError("production app launch did not expose its OS process identity")
            if self.platform in ("tvos", "ios") and self.launches and self.launches[-1]["pid"] is None:
                self.launches[-1]["pid"] = self.process["pid"]
                self.persist_launches()
            return {"pid": self.process["pid"], "epoch": epoch}
        if operation == "forward":
            if self.platform != "android" or self.process is None:
                raise OwnershipError("forwarding requires an owned Android production process")
            port = value["port"]
            if type(port) is not int or not 0 < port < 65536:
                raise OwnershipError("invalid production automation endpoint")
            # Choose a known endpoint before adb runs; --no-rebind is the final
            # arbiter if another consumer binds it after this reservation closes.
            with socket.socket() as reservation:
                reservation.bind(("127.0.0.1", 0))
                local = reservation.getsockname()[1]
            self.map("forward", f"tcp:{local}", f"tcp:{port}")
            return {"port": local}
        if operation == "stop":
            self.stop_product()
            return {}
        if operation == "startup-screenshot":
            if self.platform == "android" or self.process is None:
                raise OwnershipError("simulator screenshot requires an owned production process")
            screenshot = self.artifact_source(value["directory"]) / "mobile-default-startup.png"
            self.call("io", self.device, "screenshot", "--type=png", str(screenshot))
            return {}
        if operation == "cleanup":
            try:
                source = self.artifact_source(value["artifacts"])
                retained = self.directory / "journey-images" / source.name
                retained.mkdir(parents=True, exist_ok=True, mode=0o700)
                for name in ("frame.png", "library-text.png", "mobile-default-startup.png", "download-failure.png"):
                    image = source / name
                    if image.is_file() and not image.is_symlink():
                        (retained / name).write_bytes(image.read_bytes())
                if (self.platform == "android" and (source / "download-failure.png").is_file()
                        and self.process is not None
                        and self.identity(self.process["pid"]) == self.process["birth"]):
                    ledger = self.call("shell", "-T", "run-as", self.bundle, "sh", "-c",
                                       "'test $(wc -c < files/downloads.json) -le 16777216 && cat files/downloads.json'",
                                       check=False)
                    if ledger.returncode == 0:
                        descriptor = os.open(self.directory / "downloads-private.json",
                                             os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
                        with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
                            stream.write(ledger.stdout)
            except (KeyError, OSError, RuntimeError):
                self.artifact_failure = True
            result = self.cleanup(failed=value.get("failed") is True)
            if self.cleanup_timeout is not None:
                raise self.cleanup_timeout
            if result["errors"]:
                raise OwnershipError("adapter could not retire every journey resource")
            return result
        if operation == "ready":
            if self.regression:
                control = os.environ.get("SPOOL_E2E_SPOOLET")
                if not control:
                    raise OwnershipError("cleanup regression requires SPOOL_E2E_SPOOLET")
                descriptor = Path(value["descriptor"])
                if not descriptor.resolve().is_relative_to(self.directory.resolve()):
                    raise OwnershipError("controller descriptor escaped its private attempt directory")
                deadline = time.monotonic() + 60
                while time.monotonic() < deadline:
                    response = command([control, "--descriptor", str(descriptor),
                                        "--timeout", "5000", "state"], check=False, timeout=10)
                    envelope = json.loads(response.stdout)
                    if envelope.get("ok") and envelope.get("result", {}).get("initialized"):
                        self.ready.set()
                        return {}
                    time.sleep(0.1)
                raise OwnershipError("real mobile public controller did not initialize for cleanup regression")
            return {}
        raise OwnershipError("unknown adapter ownership operation")


class JourneyService(socketserver.TCPServer):
    def __init__(self, owner):
        self.owner = owner
        self.control_plane_error = None
        self.ownership_error = None
        self.token = uuid.uuid4().hex + uuid.uuid4().hex
        self.regression_peer = None
        self.incomplete_frame = threading.Event()
        super().__init__(("127.0.0.1", 0), JourneyRequest)
    def handle_error(self, request, client_address):
        # No traceback/request payload may disclose the bearer capability.
        pass



class JourneyRequest(socketserver.StreamRequestHandler):
    def handle(self):
        deadline = time.monotonic() + 5
        frame = bytearray()
        try:
            while len(frame) < 65536:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return
                self.connection.settimeout(remaining)
                data = self.connection.recv(min(4096, 65536 - len(frame)))
                if not data or time.monotonic() >= deadline:
                    return
                frame.extend(data)
                separator = frame.find(b"\n")
                if separator >= 0:
                    if separator != len(frame) - 1:
                        return
                    request = json.loads(frame[:-1])
                    break
                if self.client_address == self.server.regression_peer:
                    self.server.incomplete_frame.set()
            else:
                return
        except (OSError, ValueError):
            return
        self.connection.settimeout(5)
        if (not isinstance(request, dict) or request.get("nonce") != self.server.owner.nonce or
                not isinstance(request.get("token"), str) or
                not hmac.compare_digest(request["token"], self.server.token)):
            return
        try:
            result = self.server.owner.dispatch(request["operation"], request.get("value", {}))
            response = {"ok": True, "result": result}
        except (OSError, KeyError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
            # Exception text/argv and OS output may contain private values.
            if control_plane_timeout(error) and request.get("operation") != "cleanup":
                self.server.control_plane_error = error
            response = {"ok": False, "error": type(error).__name__}
            if isinstance(error, OwnershipError) and str(error) in OWNERSHIP_ERROR_MESSAGES:
                message = str(error)
                response["error"] = "RuntimeError"
                response["message"] = message
                self.server.ownership_error = {
                    "operation": str(request.get("operation", "")),
                    "error": "RuntimeError",
                    "message": message,
                }
        try:
            self.wfile.write(json.dumps(response).encode() + b"\n")
        except OSError:
            # Host death cannot cancel the already-recorded OS operation.
            pass

class SlowRequest:
    """A real unauthenticated drip peer, bounded even against the old reader."""

    def __init__(self, service):
        self.closed = False
        self.elapsed_ms = None
        self.socket = socket.socket()
        self.socket.bind(("127.0.0.1", 0))
        service.regression_peer = self.socket.getsockname()
        service.incomplete_frame.clear()
        self.socket.settimeout(5)
        self.socket.connect(service.server_address)
        self.started = time.monotonic()
        self.socket.sendall(b"{")
        self.thread = threading.Thread(target=self.observe, daemon=True)
        self.thread.start()
        if not service.incomplete_frame.wait(5):
            self.thread.join(9)
            raise RuntimeError("slow request was not admitted at the real adapter socket boundary")

    def observe(self):
        next_byte = self.started + 1
        try:
            while time.monotonic() - self.started < 8:
                self.socket.settimeout(0.1)
                try:
                    data = self.socket.recv(1)
                    if not data:
                        self.closed = True
                        break
                except socket.timeout:
                    pass
                if time.monotonic() >= next_byte:
                    self.socket.sendall(b" ")
                    next_byte += 1
        except OSError:
            self.closed = True
        finally:
            self.elapsed_ms = int((time.monotonic() - self.started) * 1000)
            self.socket.close()

    def result(self):
        self.thread.join(9)
        return {"slowClientRejected": self.closed and self.elapsed_ms is not None and self.elapsed_ms <= 7000,
                "slowClientCloseElapsedMs": self.elapsed_ms}



def app_journey(platform, output, timeout, regression=None):
    # The SAME host e2e controller drives the real mobile product. Only the
    # adapter owns the product/mappings, so killing that controller is safe.
    path_string = os.environ.get("SPOOL_DEVICE_HOST_E2E", "")
    if not path_string:
        raise RuntimeError("SPOOL_DEVICE_HOST_E2E must name the built host e2e controller")
    output.mkdir(parents=True, exist_ok=True, mode=0o700)
    nonce = uuid.uuid4().hex
    path = output / "app-journey-receipt.json"
    owner = JourneyOwner(platform, output, nonce, regression)
    service = JourneyService(owner)
    capability = output / "adapter-capability-private.json"
    write_journal(capability, {"format": 1, "platform": platform, "nonce": nonce,
                              "port": service.server_address[1], "token": service.token})
    environment = dict(os.environ, SPOOL_E2E_DEVICE_JOURNEY_OWNER=str(capability),
                       SPOOL_E2E_ARTIFACT_DIR=str(output))
    if platform == "android":
        environment["SPOOL_E2E_ADB"] = owner.tool
    thread = threading.Thread(target=service.serve_forever, daemon=True)
    thread.start()
    process = None
    cleanup = None
    log = None
    started = time.time()
    injected = False
    slow_request = None
    try:
        descriptor = os.open(output / "host-controller-private.log", os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        log = os.fdopen(descriptor, "wb")
        if platform == "ios":
            # The journey's first text field would otherwise start kbd while
            # the app waits on it (Simulator.start_keyboard_daemon). The safe
            # export relays this line with the journey's own, pass or fail.
            outcome = Simulator(owner.device, platform, owner.tool).start_keyboard_daemon()
            log.write(f"app-journey: ios keyboard daemon {outcome}\n".encode())
            log.flush()
        process = subprocess.Popen([str(Path(path_string).resolve()), "--child", "app-journey",
                                    "--device", platform, "--receipt", str(path), "--nonce", nonce],
                                   stdout=log, stderr=subprocess.STDOUT, env=environment)
        deadline = time.monotonic() + max(timeout, 600)
        while process.poll() is None:
            if regression and owner.ready.is_set() and not injected:
                # Stop only this controller after genuine public readiness, so
                # the slow peer cannot prevent the journey reaching its boundary.
                os.kill(process.pid, signal.SIGSTOP)
                slow_request = SlowRequest(service)
                injected = True
                if regression == "timeout":
                    # Exercise the actual timeout/kill path after observing a
                    # live production app through authenticated public spoolet.
                    deadline = time.monotonic() + 1
                else:
                    process.kill()
            if time.monotonic() >= deadline:
                process.kill()
                process.wait()
                error = TimeoutError("host mobile journey exceeded its deadline")
                error.exit_code = process.returncode
                if process.returncode < 0:
                    error.signal = -process.returncode
                raise error
            time.sleep(0.05)
        if process.returncode < 0:
            error = SelectorCrash("host mobile journey terminated by an OS signal")
            error.exit_code = process.returncode
            error.signal = -process.returncode
            raise error
        if regression and not injected:
            raise RuntimeError("controller exited before the real cleanup regression boundary")
        try:
            report = json.loads(path.read_text())
        except FileNotFoundError as error:
            raise SelectorCrash("host mobile journey exited without a final receipt") from error
        if isinstance(report, dict) and report.get("status") == "running":
            raise SelectorCrash("host mobile journey crashed before its final receipt")
        if (not isinstance(report, dict) or report.get("format") != 1 or report.get("nonce") != nonce or
                report.get("selector") != "app-journey" or report.get("status") not in ("passed", "failed") or
                type(report.get("exitCode")) is not int or report["exitCode"] != process.returncode or
                (report["status"] == "passed") != (process.returncode == 0)):
            raise RuntimeError("host mobile journey did not produce a fresh final native result")
    finally:
        active_error = sys.exc_info()[1]
        if process is not None and process.poll() is None:
            process.kill()
            process.wait()
        # Wait for any in-flight OS mutation before retiring its recorded intent.
        service.shutdown()
        thread.join()
        service.server_close()
        cleanup = owner.cleanup(failed=active_error is not None or (process is not None and process.returncode != 0))
        journey_timeout = service.control_plane_error
        if active_error is None and report["status"] == "passed":
            # A cleanup timeout can fail a passed journey. Preserve a real
            # test failure when the control plane only stalled during cleanup.
            journey_timeout = journey_timeout or owner.cleanup_timeout
        active_error = journey_timeout or active_error
        if active_error is not None:
            active_error.cleanup = cleanup
        if log is not None:
            log.close()
        try:
            capability.unlink(missing_ok=True)
        except OSError:
            cleanup["errors"].append("capability-unlink")
        outcome = failure_result(active_error) if active_error is not None else dict(report)
        outcome.update(format=1, nonce=nonce, selector="app-journey", platform=platform,
                       started=started, finished=time.time(), cleanup=cleanup,
                       publicControllerReady=owner.ready.is_set(), faultInjected=injected)
        if service.ownership_error is not None:
            outcome["ownershipOperation"] = service.ownership_error["operation"]
            outcome["ownershipError"] = service.ownership_error["message"]
        if slow_request is not None:
            outcome.update(slow_request.result())
        if process is not None:
            outcome.update(controllerPid=process.pid, controllerExitCode=process.returncode)
        try:
            write_journal(output / "controller-result.json", outcome)
            write_journal(output / "cleanup-result.json", cleanup)
        except OSError:
            cleanup["errors"].append("journal-write")
        if journey_timeout is not None:
            raise journey_timeout
    if cleanup["errors"]:
        error = RuntimeError("adapter could not retire every journey resource")
        error.cleanup = cleanup
        raise error
    if service.ownership_error is not None:
        report["ownershipOperation"] = service.ownership_error["operation"]
        report["ownershipError"] = service.ownership_error["message"]
    report["cleanup"] = cleanup
    return report


class MappingConsumer:
    """Independent real Android reverse consumer, kept alive across host failure."""

    def __init__(self, device, directory):
        self.device = device
        self.token = uuid.uuid4().hex
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen()
        self.listener.settimeout(20)
        self.port = self.listener.getsockname()[1]
        self.mapping = f"tcp:{self.port}"
        private = directory / "independent-consumer-private"
        private.mkdir(parents=True, exist_ok=True, mode=0o700)
        self.owner = JourneyOwner("android", private, uuid.uuid4().hex)

    def __enter__(self):
        try:
            self.owner.map("reverse", self.mapping, self.mapping)
            return self
        except (OSError, RuntimeError, subprocess.SubprocessError):
            self.owner.cleanup()
            self.listener.close()
            raise

    def probe(self):
        failures = []

        def respond():
            try:
                connection, _ = self.listener.accept()
                with connection, connection.makefile("rb") as stream:
                    connection.settimeout(5)
                    if stream.readline(129).strip() != self.token.encode():
                        raise RuntimeError("independent mapping request nonce mismatch")
                    connection.sendall(self.token.encode() + b"\n")
            except (OSError, RuntimeError) as error:
                failures.append(type(error).__name__)

        worker = threading.Thread(target=respond, daemon=True)
        worker.start()
        process = None
        try:
            # nc half-closes on stdin EOF, which adb forwarding translates to
            # closing the whole peer. Keep stdin open until the real server has
            # returned its nonce and closed; communicate(input=...) cannot do so.
            process = subprocess.Popen(
                [self.device.adb, "-s", os.environ["ANDROID_SERIAL"], "shell", "-T",
                 "toybox", "nc", "-w", "3", "127.0.0.1", str(self.port)],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            process.stdin.write((self.token + "\n").encode())
            process.stdin.flush()
            process.wait(timeout=10)
            response = process.stdout.read(129)
        finally:
            if process is not None:
                if process.poll() is None:
                    process.kill()
                    process.wait()
                try:
                    process.stdin.close()
                except BrokenPipeError:
                    pass
                process.stdout.close()
            worker.join(20)
        if (worker.is_alive() or failures or process.returncode != 0 or
                response != (self.token + "\n").encode()):
            raise RuntimeError("independent real emulator mapping consumer stopped working")

    def __exit__(self, *_):
        self.listener.close()
        if self.owner.cleanup()["errors"]:
            raise RuntimeError("independent consumer mapping cleanup failed")


def cleanup_regression(platform, device, output, timeout, mode):
    expected = "timed-out" if mode == "timeout" else "crashed"

    def exercise():
        try:
            app_journey(platform, output, timeout, regression=mode)
        except (SelectorCrash, TimeoutError) as error:
            observed = "crashed" if isinstance(error, SelectorCrash) else "timed-out"
            cleanup = error.cleanup
            failure = json.loads((output / "controller-result.json").read_text())
            if (observed != expected or failure.get("status") != expected or
                    failure.get("nonce") != cleanup["nonce"] or not failure.get("faultInjected") or
                    not failure.get("publicControllerReady")):
                raise RuntimeError("cleanup regression did not reach its required real-controller fault boundary")
            if not failure.get("slowClientRejected"):
                raise RuntimeError("slow unauthenticated peer exceeded the bounded request-frame retirement deadline")
        else:
            raise RuntimeError("cleanup regression did not observe its required host failure")
        write_journal(output / "cleanup-result.json", cleanup)
        if (not cleanup["productGone"] or not cleanup["ownedMappingsGone"] or cleanup["errors"] or
                type(cleanup["pid"]) is not int or cleanup["pid"] <= 0):
            raise RuntimeError("host failure left owned production resources alive")
        if platform == "android" and not all((output / name).is_file()
                                             for name in (ANDROID_JOURNEY_LOG, "app-journey-product-failure.png")):
            raise RuntimeError("Android cleanup did not retain the pre-stop launch diagnostics")
        # An independently installed native consumer must still launch and
        # publish its actual nonce-correlated public result after cleanup.
        receipt(device, ["--list"], timeout)
        return {"format": 1, "nonce": cleanup["nonce"], "status": "passed", "exitCode": 0,
                "failure": failure, "cleanup": cleanup, "otherConsumerWorks": True}

    if platform == "android":
        with MappingConsumer(device, output) as consumer:
            consumer.probe()
            result = exercise()
            consumer.probe()
        return result
    return exercise()


def safe_result(value):
    # Schema construction, never recursive copying of arbitrary native JSON.
    result = {}
    for key in ("format", "exitCode", "signal", "pid", "controllerPid", "controllerExitCode",
                "slowClientCloseElapsedMs"):
        if type(value.get(key)) is int:
            result[key] = value[key]
    for key in ("started", "finished"):
        if type(value.get(key)) in (int, float):
            result[key] = value[key]
    for key in ("productGone", "ownedMappingsGone", "otherConsumerWorks",
                "safeExportVerified", "diagnosticFailure", "resumeSkipped",
                "publicControllerReady", "faultInjected", "slowClientRejected",
                "startupKilled", "controlPlaneTimeout"):
        if type(value.get(key)) is bool:
            result[key] = value[key]
    if isinstance(value.get("nonce"), str) and re.fullmatch("[a-f0-9]{32}", value["nonce"]):
        result["nonce"] = value["nonce"]
    if value.get("platform") in ("android", "tvos", "ios"):
        result["platform"] = value["platform"]
    if value.get("infrastructureRetry") in ("startup-killed", "control-plane-timeout"):
        result["infrastructureRetry"] = value["infrastructureRetry"]
    if value.get("ownershipOperation") in OWNERSHIP_OPERATIONS:
        result["ownershipOperation"] = value["ownershipOperation"]
    if value.get("ownershipError") in OWNERSHIP_ERROR_MESSAGES:
        result["ownershipError"] = value["ownershipError"]
    if isinstance(value.get("selector"), str) and re.fullmatch("[a-zA-Z0-9_-]+", value["selector"]):
        result["selector"] = value["selector"]
    if value.get("status") in ("pending", "running", "passed", "failed", "skipped", "crashed",
                               "timed-out", "start-failed", "interrupted"):
        result["status"] = value["status"]
    if isinstance(value.get("errors"), list):
        result["errors"] = [error for error in value["errors"]
                            if error in ("product-stop", "product-stop-control-plane-timeout", "mapping-remove", "journal-write",
                                         "capability-unlink", "artifact-retain")]
    for key in ("cleanup", "failure"):
        if isinstance(value.get(key), dict):
            result[key] = safe_result(value[key])
    if isinstance(value.get("attempts"), list):
        result["attempts"] = [safe_result(attempt) for attempt in value["attempts"] if isinstance(attempt, dict)]
    return result


def export_attempt(private, destination, result):
    destination.mkdir(parents=True, exist_ok=True)
    write_journal(destination / "native-result.json", safe_result(result))
    controller = private / "controller-result.json"
    if controller.is_file() and not controller.is_symlink():
        write_journal(destination / "controller-result.json", safe_result(json.loads(controller.read_text())))
    diagnostic_receipt = private / NATIVE_DIAGNOSTIC_NAME
    if diagnostic_receipt.is_file() and not diagnostic_receipt.is_symlink():
        write_journal(destination / NATIVE_DIAGNOSTIC_NAME,
                      safe_native_diagnostic(json.loads(diagnostic_receipt.read_text())))
    journey_log = private / ANDROID_JOURNEY_LOG
    if journey_log.is_file() and not journey_log.is_symlink():
        shutil.copyfile(journey_log, destination / ANDROID_JOURNEY_LOG)
    # Only named screenshots at the journey's top level. Never traverse app
    # data roots, registry descriptors, OCR text or raw product/controller logs.
    images = list(private.glob("*-failure.png"))
    journeys = [*private.glob("app-journey-*"), *(private / "journey-images").glob("app-journey-*")]
    for journey in journeys:
        if journey.is_dir() and not journey.is_symlink():
            # The native controller records this before propagating a signal
            # observed from the separately owned product process.
            crash = journey / "mobile-crash-evidence.json"
            if (result.get("status") == "crashed" and crash.is_file() and not crash.is_symlink()
                    and crash.stat().st_size <= 4096):
                try:
                    evidence = json.loads(crash.read_text())
                except (OSError, ValueError):
                    evidence = None
                if (isinstance(evidence, dict) and type(evidence.get("signal")) is int
                        and evidence["signal"] == result.get("signal")
                        and type(evidence.get("pid")) is int and evidence["pid"] > 0
                        and evidence.get("platform") in ("android", "tvos", "ios")):
                    exported = {key: evidence[key] for key in ("platform", "pid", "signal")}
                    if evidence["platform"] == "android" and evidence.get("abortKind") == "destroyed-mutex":
                        exported["abortKind"] = "destroyed-mutex"
                    frames = evidence.get("frames", [])
                    if evidence["platform"] == "android" and isinstance(frames, list):
                        exported["frames"] = [
                            {"module": frame["module"], "offset": frame["offset"]}
                            for frame in frames[:12]
                            if isinstance(frame, dict) and isinstance(frame.get("module"), str)
                            and re.fullmatch(r"lib(?:spool_x86_64|Qt6(?:Core|Gui|Quick|Qml|OpenGL)"
                                             r"|mpv|c|EGL|GLESv2|art|android_runtime)\.so", frame["module"])
                            and isinstance(frame.get("offset"), str)
                            and re.fullmatch(r"[0-9a-f]{1,16}", frame["offset"])]
                    write_journal(destination / "mobile-crash-evidence.json", exported)
            images.extend(journey / name for name in
                          ("frame.png", "library-text.png", "mobile-default-startup.png", "download-failure.png"))
    for image in images:
        if image.is_file() and not image.is_symlink():
            data = image.read_bytes()
            if data.startswith(b"\x89PNG\r\n\x1a\n"):
                relative = (Path(image.parent.name) / image.name if image.parent.name.startswith("app-journey-")
                            else image.relative_to(private))
                target = destination / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
    # Generated controlled attempt log; never copy child stdout/stderr, only
    # a failed selector's runner stages, which say whether it returned or was
    # exited under, and its redacted causes. The job log repeats both.
    safe = safe_result(result)
    lines = [f"status={safe.get('status', 'invalid')}", f"exitCode={safe.get('exitCode', 'unknown')}"]
    if safe.get("status") not in ("passed", "skipped"):
        text = native_log_tail(private / "native-output-private.log")
        stages = " ".join(stage["stage"] + "".join(f"({key}={value})" for key, value in stage.items() if key != "stage")
                          for stage in parse_native_stages(text))
        for line in ([f"native stages: {stages}"] if stages else []) + failure_causes(text):
            lines.append(line)
            print(line, flush=True)
    log = private / "host-controller-private.log"
    if log.is_file() and not log.is_symlink():
        pattern = re.compile(
            r"^app-journey: production spoolet rejected ([a-z_-]{1,32}) "
            r"\(exit=(-?[0-9]+), code=([a-z_]{1,64}), elapsed_ms=([0-9]+), "
            r"timeout_origin=(unknown|server|client_write|client_response), product=(alive|exited)\)")
        reason_pattern = re.compile(r'^app-journey: ([A-Za-z0-9 ,.:;()=_\x27"-]{1,400})$')
        with log.open(encoding="utf-8", errors="replace") as stream:
            for line in stream:
                stripped = line.rstrip("\r\n")
                if re.fullmatch(r"app-journey-stack: [A-Za-z0-9_:,~.-]{1,12000}", stripped):
                    lines.append(stripped)
                    print(stripped, flush=True)
                    continue
                if re.fullmatch(r"app-journey-pause: observations=[0-9]+, timeouts=[0-9]+, "
                                r"position_sample_age_ms=-?[0-9]+, mpv_event_age_ms=-?[0-9]+, "
                                r"pause_request_age_ms=-?[0-9]+, mpv_end_reason=-?[0-9]{1,10}, "
                                r"mpv_end_error=-?[0-9]{1,10}", stripped):
                    lines.append(stripped)
                    print(stripped, flush=True)
                    continue
                match = pattern.match(stripped)
                if match:
                    operation, code, error, elapsed, origin, product = match.groups()
                    controlled = (f"spoolet command={operation} exitCode={int(code)} code={error} "
                                  f"elapsed_ms={int(elapsed)} timeoutOrigin={origin} product={product}")
                    lines.append(controlled)
                    print("app-journey: " + controlled, flush=True)
                    continue
                reason_match = reason_pattern.match(stripped)
                if reason_match:
                    reason = reason_match.group(1)[:240]
                    if ("retained at" not in reason and "://" not in reason and
                            "/" not in reason and not re.search(r"[a-fA-F0-9]{24,}", reason)):
                        lines.append("reason=" + reason)
                        print("app-journey: " + reason, flush=True)
    (destination / "attempt.log").write_text("\n".join(lines) + "\n", encoding="utf-8")
    allowed = {"native-result.json", "controller-result.json", "attempt.log", "frame.png", "library-text.png",
               "mobile-default-startup.png", "mobile-crash-evidence.json", NATIVE_DIAGNOSTIC_NAME, ANDROID_JOURNEY_LOG}
    files = [path for path in destination.rglob("*") if path.is_file()]
    if any(path.is_symlink() or (path.name not in allowed and not path.name.endswith("-failure.png"))
           for path in files):
        raise RuntimeError("safe artifact export contains a non-allowlisted file")
    # Capability files and their bearer token cannot enter the exported schema.
    serialized = json.dumps(safe_result(result))
    for capability in private.glob("app-journey-*/device.json"):
        token = json.loads(capability.read_text()).get("token")
        if isinstance(token, str) and token and token in serialized:
            raise RuntimeError("safe artifact export contains a private capability")


def write_journal(path, value):
    temporary = path.with_name(path.name + ".tmp")
    descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
        stream.write(json.dumps(value, indent=2) + "\n")
        stream.flush()
        os.fsync(stream.fileno())
    temporary.replace(path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--platform", choices=("android", "tvos", "ios"), required=True)
    parser.add_argument("--phase", choices=("traditional", "e2e"), required=True)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--selectors", type=Path,
                        help="the bundle's selectors, one per line, instead of a listing launch")
    parser.add_argument("--cleanup-regression", choices=("timeout", "crash"),
                        help="run only a real-emulator host-failure cleanup regression")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    if args.cleanup_regression and args.phase != "e2e":
        parser.error("--cleanup-regression requires --phase e2e")
    output = args.artifact_dir.resolve()
    if args.platform == "android":
        override = os.environ.get("ANDROID_LAUNCH_TEST_DIR")
        output = Path(override).resolve() if override else output / os.environ.get("SPOOL_ANDROID_FORM_FACTOR", "phone")
    output.mkdir(parents=True, exist_ok=True)
    state_path = output / f"{args.phase}{suffix(args)}-result.json"
    # The Apple smoke driver retries a phase once on a fresh simulator only
    # when this marker says CoreSimulator, not a selector, failed it.
    marker = output / f"{args.phase}{suffix(args)}-infrastructure.json"
    marker.unlink(missing_ok=True)
    results = {}
    try:
        code = run_phase(args, output, state_path, results)
    except SelectorEnumerationKilled:
        write_journal(marker, {"phase": args.phase, "failure": ENUMERATION_KILLED})
        raise
    except subprocess.TimeoutExpired as error:
        if control_plane_timeout(error) and infrastructure_only(results):
            write_journal(marker, {"phase": args.phase, "failure": CONTROL_PLANE_TIMEOUT,
                                   "detail": failure_detail(error)})
        if args.platform != "android":
            diagnostics.capture(output / "diagnostics" / f"{args.phase}-infrastructure-{int(time.time())}",
                                device=os.environ.get("SPOOL_TVOS_DEVICE"),
                                reason=f"{args.phase} phase: {failure_detail(error)}")
        raise
    if code and infrastructure_only(results):
        if any(result.get("controlPlaneTimeout") for result in results.values()):
            write_journal(marker, {"phase": args.phase, "failure": CONTROL_PLANE_TIMEOUT})
        elif any(result.get("startupKilled") for result in results.values()):
            write_journal(marker, {"phase": args.phase, "failure": STARTUP_KILLED})
    return code


def journey_diagnostic_options(attempt_directory, fallback_since):
    # Keep raw host-controller-private.log private (safe-export/attempt.log
    # already exports its allowlisted lines). Product stdout/stderr go through
    # diagnostics.export_safe_log so tokens, URLs and paths never enter the
    # uploaded diagnostics artifact.
    options = {"since": fallback_since, "screenshot": True, "wait_for_reports": True}
    extra = []
    product_logs = []
    for shot in (*attempt_directory.glob("app-journey-*/mobile-default-startup.png"),
                 *(attempt_directory / "journey-images").glob("app-journey-*/mobile-default-startup.png")):
        if shot.is_file() and not shot.is_symlink():
            extra.append((shot, "mobile-default-startup.png"))
            break
    launches_path = attempt_directory / "product-launches-private.json"
    if launches_path.is_file() and not launches_path.is_symlink():
        try:
            record = json.loads(launches_path.read_text())
        except (OSError, ValueError):
            record = {}
        if isinstance(record, dict):
            if isinstance(record.get("bundle"), str) and record["bundle"]:
                options["bundle"] = record["bundle"]
            if isinstance(record.get("container"), str) and record["container"]:
                options["container"] = record["container"]
            launches = [item for item in record.get("launches", []) if isinstance(item, dict)]
            for item in launches:
                index = item.get("index", 0)
                for stream in ("stdout", "stderr"):
                    path = item.get(stream)
                    if isinstance(path, str) and path:
                        product_logs.append((Path(path), f"product-launch-{index}-{stream}.log"))
            if launches:
                last = launches[-1]
                if type(last.get("pid")) is int and last["pid"] > 0:
                    options["pid"] = last["pid"]
                if type(last.get("started")) in (int, float):
                    options["since"] = min(fallback_since, last["started"])
    if product_logs:
        options["product_logs"] = tuple(product_logs)
    if extra:
        options["extra_files"] = tuple(extra)
    return options


def suffix(args):
    return f"-cleanup-{args.cleanup_regression}" if args.cleanup_regression else ""


def list_selectors(device, args, output, retried):
    """The bundle's selectors, from a listing launch.

    A simulator listing launch that dies without a receipt is relaunched once
    when it was killed from outside (enumeration_kill); a second such death
    raises SelectorEnumerationKilled so main() marks the phase. Any crash
    evidence makes the death a product crash, never retried.
    """
    for attempt in (1, 2):
        try:
            names = receipt(device, ["--list"], args.timeout)
        except (TimeoutError, subprocess.TimeoutExpired):
            if isinstance(device, TvOS):
                try:
                    device.stop()
                except subprocess.SubprocessError:
                    pass
            raise
        except SelectorCrash as error:
            if not isinstance(device, TvOS):
                raise
            directory = output / ENUMERATION / f"attempt-{attempt}-{uuid.uuid4().hex[:8]}"
            directory.mkdir(parents=True, exist_ok=False, mode=0o700)
            try:
                device.collect_native_diagnostic(directory, ENUMERATION)
            except (OSError, ValueError, RuntimeError):
                print(f"{ENUMERATION}: native crash diagnostic unavailable", flush=True)
            kill = enumeration_kill(directory)
            print(f"{args.phase}/{ENUMERATION}: {kill or 'crashed'}", flush=True)
            if kill and attempt == 1:
                print(f"{args.phase}/{ENUMERATION}: retrying once after infrastructure failure (enumeration-killed)",
                      flush=True)
                continue
            launch = device.launch or {}
            diagnostics.capture(output / "diagnostics" / args.phase / f"{ENUMERATION}-{directory.name}",
                                device=device.device, since=launch.get("started"), pid=launch.get("pid"),
                                reason=f"{args.phase}/{ENUMERATION} {'killed' if kill else 'crashed'}")
            if kill:
                raise SelectorEnumerationKilled("selector listing was killed twice before listing") from error
            raise
        if attempt == 2:
            retried.append({"selector": ENUMERATION, "reason": "enumeration-killed", "status": "passed"})
        return names


def run_phase(args, output, state_path, results):
    device = Android(args.phase) if args.platform == "android" else TvOS(args.platform, args.phase)
    retried = []
    if args.cleanup_regression:
        names = [f"app-journey-cleanup-{args.cleanup_regression}"]
    elif getattr(args, "selectors", None):
        names = args.selectors.read_text(encoding="utf-8").split()
        if (not names or len(set(names)) != len(names) or
                any(not re.fullmatch(r"[a-zA-Z0-9_-]+", name) for name in names)):
            raise RuntimeError("selector list is empty or invalid")
    else:
        names = list_selectors(device, args, output, retried)
        if args.phase == "e2e":
            # Complete native GPU selectors even when other selectors fail.
            names.append("app-journey")
            if os.environ.get("SPOOL_TEST_DEVICE_CLEANUP_REGRESSIONS") == "1":
                names.extend(("app-journey-cleanup-timeout", "app-journey-cleanup-crash"))
    resume = os.environ.get("SPOOL_TEST_RESUME") == "1"
    retry = os.environ.get("SPOOL_TEST_RETRY_FAILED") == "1"
    if retry and not resume:
        raise RuntimeError("retry-failed requires resume; previous results must remain intact")
    if resume and state_path.exists():
        previous = json.loads(state_path.read_text())
        if (not isinstance(previous, dict) or previous.get("platform") != args.platform or
                previous.get("selectors") != names or not isinstance(previous.get("results"), dict)):
            raise RuntimeError("resume journal belongs to another platform or selector registry")
        results.update(previous["results"])
        for name, result in results.items():
            if result.get("status") == "running":
                interrupted = {key: value for key, value in result.items() if key != "attempts"}
                interrupted.update(status="interrupted",
                                   reason="supervisor interrupted; native exit was not observed")
                interrupted.pop("exitCode", None)
                result.update(interrupted)
                result["attempts"] = result.get("attempts", []) + [interrupted]
            if result.get("status") == "crashed":
                result["resumeSkipped"] = True

    def persist():
        write_journal(state_path, {"platform": args.platform, "selectors": names, "results": results})
        safe = output / "safe-export"
        safe.mkdir(parents=True, exist_ok=True)
        write_journal(safe / state_path.name,
                      {"platform": args.platform, "selectors": names,
                       "results": {name: safe_result(result) for name, result in results.items()}})

    def should_run(previous):
        # Supervisor interruption is unknown, not a product crash. Resume it
        # while retaining its attempt; only observed crashes stay resume-skipped.
        resumable = previous.get("status") in ("pending", "interrupted")
        retriable = retry and previous.get("status") in ("failed", "timed-out", "start-failed")
        return not previous or resumable or retriable

    todo = [name for name in names if should_run(results.get(name, {}))]
    if isinstance(device, TvOS) and args.phase == "e2e" and getattr(device, "simulator", None) is not None:
        cleanup_stray_processes()
        retry_timeout("simulator boot status before e2e", device.simulator.wait_bootstatus, device.simulator.recover)
    batch = None
    if isinstance(device, TvOS) and args.phase == "traditional" and not args.cleanup_regression:
        batch = Batch(device, [name for name in todo if batched(name)], args.timeout,
                      int(os.environ.get("SPOOL_DEVICE_TEST_BATCH", "0")))
    phase_started = time.time()
    captures = 0
    persist()
    for name in todo:
        infrastructure_retry = None
        while True:
            attempts = results.get(name, {}).get("attempts", [])
            started = time.time()
            results[name] = {"status": "running", "started": started, "attempts": attempts}
            persist()
            attempt_directory = output / name / f"attempt-{len(attempts) + 1}-{uuid.uuid4().hex[:8]}"
            attempt_directory.mkdir(parents=True, exist_ok=False, mode=0o700)
            try:
                if name == "tvos-credentials":
                    (output / "credentials-result.json").unlink(missing_ok=True)
                if name == "app-journey":
                    result = app_journey(args.platform, attempt_directory, args.timeout)
                elif name.startswith("app-journey-cleanup-"):
                    result = cleanup_regression(args.platform, device, attempt_directory,
                                                args.timeout, name.removeprefix("app-journey-cleanup-"))
                elif batch is not None and name in batch.names:
                    result = batch.receipt(name, attempt_directory)
                else:
                    result = receipt(device, ["--child", name], args.timeout, name, attempt_directory)
            except (OSError, ValueError, RuntimeError, subprocess.SubprocessError, TimeoutError) as error:
                # Subprocess exception strings can contain full argv. Only controlled
                # errors are retained, never native stdout or command payloads.
                result = failure_result(error)
                stalled = isinstance(device, TvOS) and control_plane_timeout(error)
                if stalled:
                    result["controlPlaneTimeout"] = True
                # JourneyOwner cleaned the production bundle. Do not confuse it
                # with the separate native selector bundle (especially on tvOS).
                already_gone = isinstance(device, Android) and device.crash_launch is not None
                if not name.startswith("app-journey") and not already_gone:
                    try:
                        device.stop()
                    except subprocess.TimeoutExpired:
                        # A stalled control plane also stalls terminate.
                        result["diagnosticFailure"] = not stalled
                    except (OSError, subprocess.SubprocessError):
                        result["diagnosticFailure"] = True
            cleanup_path = attempt_directory / "cleanup-result.json"
            if "cleanup" not in result and cleanup_path.exists():
                result["cleanup"] = json.loads(cleanup_path.read_text())
            cleanup_errors = result.get("cleanup", {}).get("errors")
            if cleanup_errors and not (result.get("controlPlaneTimeout") and
                                       cleanup_errors == ["product-stop-control-plane-timeout"]):
                result["diagnosticFailure"] = True
            result.update(started=started, finished=time.time())
            result["attempts"] = attempts + [dict(result)]
            results[name] = result
            # Save the terminal result before optional diagnostic work can fail or
            # be interrupted. Each retry retains its earlier receipts and captures.
            persist()
            print(f"{args.phase}/{name}: {result['status']}", flush=True)
            if result["status"] not in ("passed", "skipped"):
                if (not name.startswith("app-journey") and
                        (isinstance(device, TvOS) or (isinstance(device, Android) and result["status"] == "crashed"))):
                    try:
                        number = device.collect_native_diagnostic(attempt_directory, name)
                        if number is not None:
                            result["signal"] = result["attempts"][-1]["signal"] = number
                            persist()
                    except (OSError, ValueError, RuntimeError):
                        print(f"{name}: native crash diagnostic unavailable", flush=True)
                kill = result["status"] == "crashed" and isinstance(device, TvOS) and startup_kill(attempt_directory)
                if kill:
                    result["startupKilled"] = result["attempts"][-1]["startupKilled"] = True
                    persist()
                    print(f"{args.phase}/{name}: {kill}", flush=True)
                if result.get("controlPlaneTimeout"):
                    print(f"{args.phase}/{name}: {CONTROL_PLANE_TIMEOUT}", flush=True)
                if not (isinstance(device, Android) and name.startswith("app-journey")):
                    try:
                        device.capture(attempt_directory, name)
                    except (OSError, subprocess.SubprocessError):
                        print(f"{name}: failure capture unavailable", flush=True)
                if isinstance(device, TvOS) and captures < DIAGNOSTIC_CAPTURES:
                    captures += 1
                    # The pid of the launch this selector ended names how it ended.
                    launch = device.launch if device.launch and device.launch.get("selector") == name else {}
                    capture_kwargs = {"device": device.device, "since": started, "pid": launch.get("pid"),
                                      "reason": f"{args.phase}/{name} {result['status']}"}
                    if name.startswith("app-journey"):
                        capture_kwargs.update(journey_diagnostic_options(attempt_directory, started))
                    diagnostics.capture(output / "diagnostics" / args.phase / f"{name}-{attempt_directory.name}",
                                        **capture_kwargs)
            if "credentials" in result:
                try:
                    write_journal(output / "credentials-result.json", result["credentials"])
                except OSError:
                    result["diagnosticFailure"] = True
                    persist()
                    print(f"{name}: credential receipt artifact unavailable", flush=True)
            try:
                export_attempt(attempt_directory,
                               output / "safe-export" / args.phase / name / attempt_directory.name, result)
                if name.startswith("app-journey-cleanup-"):
                    result["safeExportVerified"] = True
                    result["attempts"][-1]["safeExportVerified"] = True
                    export_attempt(attempt_directory,
                                   output / "safe-export" / args.phase / name / attempt_directory.name, result)
            except (OSError, ValueError, RuntimeError):
                result["diagnosticFailure"] = True
                result["attempts"][-1]["diagnosticFailure"] = True
                print(f"{name}: safe artifact export unavailable", flush=True)
            persist()
            # CoreSimulator, not the selector, ended this attempt: no test code
            # ran (startup kill) or the control plane stopped answering. Run it
            # once more; assertions and crashes after a breadcrumb never rerun.
            kind = ("startup-killed" if result.get("startupKilled") else
                    "control-plane-timeout" if result.get("controlPlaneTimeout") else None)
            # A new journey cannot safely start with unresolved ownership
            # from its previous attempt. The phase driver can replace the device.
            if kind is None or infrastructure_retry is not None or cleanup_errors:
                break
            infrastructure_retry = kind
            result["infrastructureRetry"] = result["attempts"][-1]["infrastructureRetry"] = kind
            persist()
            print(f"{args.phase}/{name}: retrying once after infrastructure failure ({kind})", flush=True)
        if infrastructure_retry is not None:
            retried.append({"selector": name, "reason": infrastructure_retry, "status": results[name]["status"]})
    summary = {"phase": args.phase, "selectors": len(todo), "seconds": round(time.time() - phase_started, 1),
               "infrastructureRetries": retried}
    if isinstance(device, TvOS):
        summary["appLaunches"] = device.launches
    write_journal(output / "safe-export" / f"{args.phase}{suffix(args)}-summary.json", summary)
    print(f"{args.phase}: {summary['selectors']} selectors" +
          (f" in {device.launches} app launches" if isinstance(device, TvOS) else "") +
          f", {summary['seconds']:g}s, {len(retried)} infrastructure retries", flush=True)
    return int(any(result.get("status") not in ("passed", "skipped") or result.get("diagnosticFailure")
                   for result in results.values()))


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"device test infrastructure failed: {failure_detail(error)}", flush=True)
        raise SystemExit(1)
