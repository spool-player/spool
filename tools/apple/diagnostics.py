"""Bounded host and simulator evidence for a failed Apple simulator selector or phase.

Nothing here decides an outcome. Every command has its own deadline and every
file a size cap, so a stalled CoreSimulator or a flood of crash reports can
neither hang the job nor bloat the uploaded artifact.
"""

import json
import os
from pathlib import Path
import shutil
import subprocess
import time

TEXT_LIMIT = 1024 * 1024
REPORT_LIMIT = 1024 * 1024
REPORT_COUNT = 8
# Test bundles, the product app and the services that start, watch and kill them.
PROCESSES = ("spool-tests", "spool-e2e-tests", "Spool")
SIMULATOR_LOG = ('process IN {"spool-tests", "spool-e2e-tests", "Spool", "runningboardd", "SpringBoard", '
                 '"PineBoard", "launchd_sim"} OR eventMessage CONTAINS[c] "jetsam" OR '
                 'eventMessage CONTAINS[c] "memorystatus" OR eventMessage CONTAINS[c] "memory pressure"')
HOST_LOG = ('process == "CoreSimulatorService" OR (process == "kernel" AND (eventMessage CONTAINS[c] "jetsam" OR '
            'eventMessage CONTAINS[c] "memorystatus" OR eventMessage CONTAINS[c] "memory pressure"))')


def report_roots(device):
    home = Path.home()
    roots = [home / "Library/Logs/DiagnosticReports", Path("/Library/Logs/DiagnosticReports")]
    if device:
        roots.append(home / "Library/Developer/CoreSimulator/Devices" / device / "data/Library/Logs/DiagnosticReports")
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


def copy_reports(destination, device, since):
    reports = []
    for root in report_roots(device):
        try:
            candidates = list(root.glob("*.ips"))
        except OSError:
            continue
        for path in candidates:
            try:
                stat = path.stat()
            except OSError:
                continue
            if path.name.startswith(PROCESSES) and stat.st_mtime >= since:
                reports.append((stat.st_mtime, stat.st_size, path))
    copied = []
    for _, size, path in sorted(reports, reverse=True)[:REPORT_COUNT]:
        if size > REPORT_LIMIT:
            copied.append({"file": path.name, "status": "skipped: larger than limit", "bytes": size})
            continue
        try:
            shutil.copyfile(path, destination / path.name)
            copied.append({"file": path.name, "bytes": size})
        except OSError as error:
            copied.append({"file": path.name, "status": f"unavailable: {type(error).__name__}"})
    return copied


def capture(destination, *, device=None, since=None, reason=""):
    """Write host memory/CPU state, simulator jobs and logs, and crash reports
    newer than `since` into `destination`. Returns the directory or None."""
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
        ]
    index = {"reason": reason, "captured": time.time(), "since": since,
             "commands": [run(argv, destination / name, timeout) for argv, name, timeout in commands],
             "reports": copy_reports(destination, device, since - 5)}
    (destination / "index.json").write_text(json.dumps(index, indent=2) + "\n")
    print(f"Apple simulator diagnostics ({reason}): {destination}", flush=True)
    return destination
