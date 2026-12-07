"""Bounded host and simulator evidence for a failed Apple simulator selector or phase.

Nothing here decides an outcome. Every command has its own deadline and every
file a size cap, so a stalled CoreSimulator or a flood of crash reports can
neither hang the job nor bloat the uploaded artifact.
"""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import time

TEXT_LIMIT = 1024 * 1024
IMAGE_LIMIT = 4 * 1024 * 1024
REPORT_LIMIT = 1024 * 1024
REPORT_COUNT = 8
# Test bundles, the product app and the services that start, watch and kill them.
PROCESSES = ("spool-tests", "spool-e2e-tests", "Spool")
APP_LOG = 'process == "Spool"'
SIMULATOR_LOG = ('process IN {"spool-tests", "spool-e2e-tests", "Spool", "runningboardd", "SpringBoard", '
                 '"PineBoard", "launchd_sim"} OR eventMessage CONTAINS[c] "jetsam" OR '
                 'eventMessage CONTAINS[c] "memorystatus" OR eventMessage CONTAINS[c] "memory pressure"')
HOST_LOG = ('process == "CoreSimulatorService" OR (process == "kernel" AND (eventMessage CONTAINS[c] "jetsam" OR '
            'eventMessage CONTAINS[c] "memorystatus" OR eventMessage CONTAINS[c] "memory pressure"))')
# How launchd, RunningBoard and the kernel record a process ending. Only these
# fixed fields leave the private logs (job log and index.json).
TERMINATION = (
    (re.compile(r"exited due to (SIG[A-Z0-9]{2,10})(?: \| sent by ([A-Za-z_][A-Za-z0-9_.-]{0,63})\[[0-9]+\])?"),
     lambda match: f"launchd: {match[1]}" + (f" sent by {match[2]}" if match[2] else "")),
    (re.compile(r"exited due to exit\((-?[0-9]{1,10})\)"), lambda match: f"launchd: exit({match[1]})"),
    (re.compile(r"exited with exit code: (-?[0-9]{1,10})"), lambda match: f"launchd: exit code {match[1]}"),
    (re.compile(r"termination reported by launchd \((-?[0-9]{1,10}), (-?[0-9]{1,10}), (-?[0-9]{1,10})\)"),
     lambda match: f"runningboard: launchd reported ({match[1]}, {match[2]}, {match[3]})"),
    (re.compile(r"RBSProcessExitStatus\| domain:([a-z]{1,20})\([0-9a-fx]{1,10}\) code:([A-Za-z0-9_]{1,40})"),
     lambda match: f"runningboard: {match[1]} {match[2]}"),
    (re.compile(r"memorystatus: (kill[a-z_]{0,40})"), lambda match: f"kernel: memorystatus {match[1]}"),
)


def report_roots(device):
    home = Path.home()
    roots = [
        home / "Library/Logs/DiagnosticReports",
        home / "Library/Logs/DiagnosticReports/Retired",
        Path("/Library/Logs/DiagnosticReports"),
        Path("/Library/Logs/DiagnosticReports/Retired"),
    ]
    if device:
        sim_logs = home / "Library/Developer/CoreSimulator/Devices" / device / "data/Library/Logs"
        roots.extend((
            sim_logs / "DiagnosticReports",
            sim_logs / "DiagnosticReports/Retired",
            sim_logs / "CrashReporter",
            sim_logs / "CrashReporter/Retired",
        ))
    return roots


def run(argv, path, timeout):
    started = time.monotonic()
    try:
        result = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout, check=False)
        output, status = result.stdout, result.returncode
    except subprocess.TimeoutExpired as error:
        output, status = error.output or b"", "timeout"
    except OSError as error:
        output, status = str(error).encode(), "unavailable"
    # Keep the newest lines: the failure is at the end of the window.
    path.write_bytes(output[-TEXT_LIMIT:])
    return {"file": path.name, "status": status, "seconds": round(time.monotonic() - started, 1)}


def scan_reports(device, since):
    found = {}
    for root in report_roots(device):
        candidates = []
        for pattern in ("*.ips", "*.crash"):
            try:
                candidates.extend(root.glob(pattern))
            except OSError:
                continue
        for path in candidates:
            try:
                stat = path.stat()
            except OSError:
                continue
            if path.name.startswith(PROCESSES) and stat.st_mtime >= since:
                previous = found.get(path.name)
                if previous is None or stat.st_mtime > previous[0]:
                    found[path.name] = (stat.st_mtime, stat.st_size, path)
    return sorted(found.values(), reverse=True)


def copy_reports(destination, device, since, *, wait_seconds=0):
    deadline = time.monotonic() + max(0.0, wait_seconds)
    reports = scan_reports(device, since)
    while not reports and time.monotonic() < deadline:
        time.sleep(min(0.5, max(0.0, deadline - time.monotonic())))
        reports = scan_reports(device, since)
    copied = []
    for _, size, path in reports[:REPORT_COUNT]:
        if size > REPORT_LIMIT:
            copied.append({"file": path.name, "status": "skipped: larger than limit", "bytes": size})
            continue
        try:
            shutil.copyfile(path, destination / path.name)
            copied.append({"file": path.name, "bytes": size})
        except OSError as error:
            copied.append({"file": path.name, "status": f"unavailable: {type(error).__name__}"})
    return copied


def copy_bounded_file(source, destination, *, limit=TEXT_LIMIT, tail=True):
    source = Path(source)
    try:
        if source.is_symlink() or not source.is_file():
            return None
        size = source.stat().st_size
        if not tail and size > limit:
            return {"file": destination.name, "status": "skipped: larger than limit", "bytes": size}
        with source.open("rb") as stream:
            if tail and size > limit:
                stream.seek(size - limit)
            data = stream.read(limit)
        destination.write_bytes(data)
        return {"file": destination.name, "bytes": len(data)}
    except OSError as error:
        return {"file": destination.name, "status": f"unavailable: {type(error).__name__}"}


def resolve_data_container(device, bundle):
    if not device or not bundle:
        return None
    try:
        result = subprocess.run(["xcrun", "simctl", "get_app_container", device, bundle, "data"],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=10, check=False)
    except (OSError, subprocess.SubprocessError):
        return None
    if result.returncode != 0:
        return None
    path = Path(result.stdout.strip())
    return path if path.is_absolute() and path.is_dir() else None


def copy_app_logs(destination, *, device=None, bundle=None, container=None):
    root = Path(container) if container else resolve_data_container(device, bundle)
    if root is None:
        return []
    copied = []
    log_dir = root / "Library/Caches/logs"
    for source_name, dest_name in (("spool.log", "app-spool.log"), ("spool.log.1", "app-spool.log.1")):
        entry = copy_bounded_file(log_dir / source_name, destination / dest_name)
        if entry is not None:
            copied.append(entry)
    return copied


def termination(pid, logs, destination):
    """Copy the captured log lines that name `pid` to `destination` and return
    what they say about how it ended, in TERMINATION's fixed vocabulary."""
    token = re.compile(rf"(?<![0-9]){pid}(?![0-9])")
    lines, facts = [], []
    for path in logs:
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for line in text.splitlines():
            if not token.search(line):
                continue
            lines.append(line)
            for pattern, fact in TERMINATION:
                if (match := pattern.search(line)) and fact(match) not in facts:
                    facts.append(fact(match))
    destination.write_text("".join(line + "\n" for line in lines)[-TEXT_LIMIT:], encoding="utf-8")
    return facts[:8]


def capture(destination, *, device=None, since=None, pid=None, reason="", bundle=None, container=None,
            console_output=None, extra_files=(), screenshot=False, wait_for_reports=False):
    """Write host memory/CPU state, simulator jobs and logs, app logs, and
    crash reports newer than `since` into `destination`; with the `pid` of a
    launch that ended, also how launchd, RunningBoard or jetsam ended it.
    Returns the directory or None."""
    if os.environ.get("SPOOL_APPLE_DIAGNOSTICS") == "0" or not Path("/usr/bin/vm_stat").exists():
        return None
    destination.mkdir(parents=True, exist_ok=True)
    since = since if since is not None else time.time() - 120
    window = f"{max(60, int(time.time() - since) + 30)}s"
    commands = [
        (["/usr/bin/vm_stat"], "host-vm_stat.txt", 10),
        (["/usr/bin/memory_pressure"], "host-memory_pressure.txt", 15),
        (["/usr/bin/top", "-l", "1", "-o", "cpu", "-n", "25"], "host-top.txt", 20),
        (["/usr/bin/log", "show", "--last", window, "--style", "compact", "--predicate", HOST_LOG],
         "host-log.txt", 60),
    ]
    if device:
        commands += [
            (["xcrun", "simctl", "spawn", device, "launchctl", "list"], "simulator-launchctl.txt", 30),
            (["xcrun", "simctl", "spawn", device, "log", "show", "--last", window, "--style", "compact",
              "--predicate", SIMULATOR_LOG], "simulator-log.txt", 60),
            (["xcrun", "simctl", "spawn", device, "log", "show", "--last", window, "--style", "compact",
              "--predicate", APP_LOG], "app-process-log.txt", 30),
        ]
    command_results = [run(argv, destination / name, timeout) for argv, name, timeout in commands]
    artifacts = []
    if console_output is not None:
        raw = console_output.encode("utf-8", errors="replace") if isinstance(console_output, str) else bytes(console_output)
        capped = raw[-TEXT_LIMIT:]
        (destination / "app-console.log").write_bytes(capped)
        artifacts.append({"file": "app-console.log", "bytes": len(capped)})
    artifacts.extend(copy_app_logs(destination, device=device, bundle=bundle, container=container))
    for source, name in extra_files:
        is_image = name.endswith(".png")
        entry = copy_bounded_file(source, destination / name,
                                  limit=IMAGE_LIMIT if is_image else TEXT_LIMIT, tail=not is_image)
        if entry is not None:
            artifacts.append(entry)
    if screenshot and device and not (destination / "simulator.png").exists():
        started = time.monotonic()
        shot = destination / "simulator.png"
        try:
            result = subprocess.run(["xcrun", "simctl", "io", device, "screenshot", str(shot)],
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=15, check=False)
            status = result.returncode
        except subprocess.TimeoutExpired:
            status = "timeout"
        except OSError:
            status = "unavailable"
        command_results.append({"file": shot.name, "status": status, "seconds": round(time.monotonic() - started, 1)})
    wait_seconds = 4 if (wait_for_reports or (type(pid) is int and pid > 0)) else 0
    index = {"reason": reason, "captured": time.time(), "since": since,
             "commands": command_results,
             "artifacts": artifacts,
             "reports": copy_reports(destination, device, since - 5, wait_seconds=wait_seconds)}
    print(f"Apple simulator diagnostics ({reason}): {destination}", flush=True)
    if type(pid) is int and pid > 0:
        facts = termination(pid, (destination / "simulator-log.txt", destination / "app-process-log.txt",
                                  destination / "host-log.txt"),
                            destination / f"pid-{pid}-log.txt")
        index["termination"] = {"pid": pid, "facts": facts}
        print(f"Apple simulator termination of pid {pid}: "
              f"{'; '.join(facts) or 'no launchd, RunningBoard or memorystatus record'}", flush=True)
    (destination / "index.json").write_text(json.dumps(index, indent=2) + "\n")
    return destination
