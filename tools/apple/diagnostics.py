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
REPORT_LIMIT = 1024 * 1024
REPORT_COUNT = 8
LOAD_AVG = re.compile(r"Load Avg:\s*([0-9]+(?:\.[0-9]+)?)")
# Test bundles, the product app and the services that start, watch and kill them.
PROCESSES = ("spool-tests", "spool-e2e-tests", "Spool")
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
    (re.compile(r"exited with exit code: (-?[0-9]{1,10})"), lambda match: f"launchd: exit code {match[1]}"),
    (re.compile(r"termination reported by launchd \((-?[0-9]{1,10}), (-?[0-9]{1,10}), (-?[0-9]{1,10})\)"),
     lambda match: f"runningboard: launchd reported ({match[1]}, {match[2]}, {match[3]})"),
    (re.compile(r"RBSProcessExitStatus\| domain:([a-z]{1,20})\([0-9a-fx]{1,10}\) code:([A-Za-z0-9_]{1,40})"),
     lambda match: f"runningboard: {match[1]} {match[2]}"),
    (re.compile(r"memorystatus: (kill[a-z_]{0,40})"), lambda match: f"kernel: memorystatus {match[1]}"),
)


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


def summarize_capture(destination, commands):
    """Extract host 1-minute load average and timed-out simctl captures."""
    load1 = None
    top_path = destination / "host-top.txt"
    try:
        match = LOAD_AVG.search(top_path.read_text(encoding="utf-8", errors="replace"))
        if match:
            load1 = float(match[1])
    except OSError:
        pass
    simctl_timeouts = [row["file"] for row in commands
                       if row.get("status") == "timeout" and str(row.get("file", "")).startswith("simulator-")]
    return {"load1": load1, "simctlTimeouts": simctl_timeouts}


def capture(destination, *, device=None, since=None, pid=None, reason=""):
    """Write host memory/CPU state, simulator jobs and logs, and crash reports
    newer than `since` into `destination`; with the `pid` of a launch that
    ended, also how launchd, RunningBoard or jetsam ended it. Returns the
    directory or None."""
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
    summary = summarize_capture(destination, index["commands"])
    index["summary"] = summary
    print(f"Apple simulator diagnostics ({reason}): {destination}", flush=True)
    if summary["load1"] is not None or summary["simctlTimeouts"]:
        load_text = f"{summary['load1']:.2f}" if summary["load1"] is not None else "unknown"
        timeout_text = ",".join(summary["simctlTimeouts"]) or "none"
        print(f"Apple simulator diagnostics summary ({reason}): load1={load_text} simctl_timeouts={timeout_text}",
              flush=True)
    if type(pid) is int and pid > 0:
        facts = termination(pid, (destination / "simulator-log.txt", destination / "host-log.txt"),
                            destination / f"pid-{pid}-log.txt")
        index["termination"] = {"pid": pid, "facts": facts}
        print(f"Apple simulator termination of pid {pid}: "
              f"{'; '.join(facts) or 'no launchd, RunningBoard or memorystatus record'}", flush=True)
    (destination / "index.json").write_text(json.dumps(index, indent=2) + "\n")
    return destination
