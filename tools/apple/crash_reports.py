#!/usr/bin/env python3
"""Put the crash reports of Spool's own processes into an Apple CI job log.

`collect` (macOS host) copies every Spool, spool-e2e-tests and spool-tests
`.ips` report written since the tests started, names the selector each crash
happened in, prints the crashed thread of every unexpected one and exports
redacted logs of every failed app journey. `summarize` prints the reports the
simulator driver already copied into its diagnostics tree.

The test supervisor's deliberate crash fixtures are recognised by their frames
and only counted. Nothing here decides an outcome; both commands exit 0.
"""

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import shutil
import subprocess
import sys
import time

import diagnostics

FRAME_COUNT = 25
DETAILED_REPORTS = 6
REPORT_COUNT = 12
REPORT_LIMIT = 4 * 1024 * 1024
LOG_LIMIT = 1024 * 1024
LOG_TAIL = 25
ANNOTATIONS = 3
# A journey that fails or crashes leaves its private directory behind.
JOURNEY_LOGS = (("app.stdout.log", "app.stdout.log"), ("app.stderr.log", "app.stderr.log"),
                ("app-data/logs/spool.log", "spool.log"), ("app-data/logs/spool.log.1", "spool.log.1"))
# tests/TestRunner.cpp crashes these on purpose for the test-supervisor selector.
FIXTURE_FRAMES = ("(anonymous namespace)::fixture(", "SpoolTests::throwUncaughtFixture(")
PROPAGATED_FRAME = "SpoolTests::propagateCrash("
# Frames of the abort machinery, skipped when naming where a crash happened.
RUNTIME_IMAGES = ("libsystem_", "libc++", "libobjc", "libdyld", "dyld")


def load(path):
    """The metadata and payload objects of an `.ips` report, or None."""
    try:
        if path.stat().st_size > REPORT_LIMIT:
            return None
        text = path.read_text(encoding="utf-8", errors="replace").lstrip()
        decoder = json.JSONDecoder()
        metadata, end = decoder.raw_decode(text)
        payload, _ = decoder.raw_decode(text[end:].lstrip())
    except (OSError, ValueError):
        return None
    return (metadata, payload) if isinstance(metadata, dict) and isinstance(payload, dict) else None


def parse_time(value):
    for layout in ("%Y-%m-%d %H:%M:%S.%f %z", "%Y-%m-%d %H:%M:%S %z"):
        try:
            return datetime.strptime(str(value), layout).timestamp()
        except ValueError:
            continue
    return None


def symbols(frames):
    return [str(frame.get("symbol", "")) for frame in frames if isinstance(frame, dict)]


def describe(path):
    """What an `.ips` report says about its crash, or None if it is unreadable."""
    loaded = load(path)
    if loaded is None:
        return None
    metadata, payload = loaded
    threads = [thread for thread in payload.get("threads") or [] if isinstance(thread, dict)]
    index = payload.get("faultingThread")
    if type(index) is int and 0 <= index < len(threads):
        thread = threads[index]
    else:
        index, thread = next(((number, thread) for number, thread in enumerate(threads) if thread.get("triggered")),
                             (None, {}))
    frames = [frame for frame in thread.get("frames") or [] if isinstance(frame, dict)]
    thrown = [frame for frame in payload.get("lastExceptionBacktrace") or [] if isinstance(frame, dict)]
    names = symbols(frames) + symbols(thrown)
    process = str(payload.get("procName") or metadata.get("app_name") or metadata.get("name") or path.name)
    if process == "spool-tests" and any(marker in name for name in names for marker in FIXTURE_FRAMES):
        kind = "expected"
    elif any(PROPAGATED_FRAME in name for name in names):
        kind = "propagated"
    else:
        kind = "unexpected"
    try:
        fallback = path.stat().st_mtime
    except OSError:
        fallback = time.time()
    return {"path": path, "process": process, "kind": kind, "payload": payload, "thread": thread,
            "threadIndex": index, "frames": frames, "thrown": thrown,
            "captured": parse_time(payload.get("captureTime")) or parse_time(metadata.get("timestamp")) or fallback,
            "images": [image if isinstance(image, dict) else {} for image in payload.get("usedImages") or []]}


def selector_windows(build_dir):
    """(start, end, binary, label) of every attempt in the native result journals."""
    windows = []
    for journal in sorted(Path(build_dir).glob("*-results.json")):
        try:
            data = json.loads(journal.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        if not isinstance(data, dict) or not isinstance(data.get("results"), dict):
            continue
        phase = journal.name[:-len("-results.json")]
        binary = Path(str(data.get("binary") or "")).name
        for name, result in data["results"].items():
            attempts = result.get("attempts") if isinstance(result, dict) else None
            for number, attempt in enumerate(attempts if isinstance(attempts, list) else [], 1):
                started, finished = attempt.get("startedMs"), attempt.get("finishedMs")
                if isinstance(started, (int, float)) and isinstance(finished, (int, float)):
                    label = f"{phase}/{name}" + (f" attempt {number}" if number > 1 else "")
                    windows.append((started / 1000, finished / 1000, binary, label))
    return windows


def attribute(crash, windows):
    # A test binary crashes inside its own selector; the product inside the
    # selector that launched it. The selector sees the exit after the report.
    owners = [window for window in windows if crash["process"] in (window[2], "Spool")]
    at = crash["captured"]
    labels = [label for start, end, _, label in owners if start <= at <= end] \
        or [label for start, end, _, label in owners if start - 1 <= at <= end + 5]
    if not labels:
        return "outside any selector" if windows else ""
    if len(labels) == 1:
        return f"during {labels[0]}"
    return "during one of " + ", ".join(labels[:4]) + (", ..." if len(labels) > 4 else "")


def dwarf_uuids(binary):
    try:
        result = subprocess.run(["dwarfdump", "--uuid", str(binary)], stdout=subprocess.PIPE,
                                stderr=subprocess.DEVNULL, text=True, timeout=20, check=False)
    except (OSError, subprocess.SubprocessError):
        return set()
    return {word.upper() for line in result.stdout.splitlines() for word in line.split()[1:2]
            if line.startswith("UUID:")}


def local_image(image, image_dirs):
    """A local copy of a report's image with the same UUID, preferring its dSYM."""
    name, uuid = image.get("name"), str(image.get("uuid") or "").upper()
    if not name or not uuid:
        return None
    for directory in image_dirs:
        directory = Path(directory)
        candidates = [directory / name, *directory.glob(f"*.app/Contents/MacOS/{name}"),
                      *directory.glob(f"*.app/Contents/Frameworks/{name}")]
        for binary in candidates:
            if not binary.is_file() or uuid not in dwarf_uuids(binary):
                continue
            bundle = next((parent for parent in binary.parents if parent.suffix == ".app"), None)
            for dsym in (Path(f"{binary}.dSYM"), Path(f"{bundle}.dSYM") if bundle else None):
                if dsym is not None and dsym.is_dir() and uuid in dwarf_uuids(dsym):
                    return dsym
            return binary
    return None


def resolve(crash, image_dirs):
    """atos names for the crashed thread's frames the report left unsymbolicated."""
    wanted = {}
    for frame in crash["frames"][:FRAME_COUNT]:
        index, offset = frame.get("imageIndex"), frame.get("imageOffset")
        if not frame.get("symbol") and type(index) is int and 0 <= index < len(crash["images"]) \
                and type(offset) is int:
            wanted.setdefault(index, set()).add(offset)
    if not wanted or not image_dirs or shutil.which("atos") is None:
        return {}
    resolved = {}
    for index, offsets in wanted.items():
        image = crash["images"][index]
        binary, base = local_image(image, image_dirs), image.get("base")
        if binary is None or type(base) is not int:
            continue
        offsets = sorted(offsets)
        command = ["atos", "-o", str(binary), "-l", hex(base)]
        if image.get("arch"):
            command += ["-arch", str(image["arch"])]
        try:
            result = subprocess.run(command + [hex(base + offset) for offset in offsets], stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL, text=True, timeout=30, check=False)
        except (OSError, subprocess.SubprocessError):
            continue
        for offset, line in zip(offsets, result.stdout.splitlines()):
            if line.strip() and not line.strip().startswith("0x"):
                resolved[(index, offset)] = line.strip()
    return resolved


def frame_line(number, frame, images, resolved):
    index, offset = frame.get("imageIndex"), frame.get("imageOffset")
    image = images[index] if type(index) is int and 0 <= index < len(images) else {}
    if frame.get("symbol"):
        where = f"{frame['symbol']} + {frame.get('symbolLocation', 0)}"
        if frame.get("sourceFile"):
            where += f" ({frame['sourceFile']}:{frame.get('sourceLine', '?')})"
    else:
        where = resolved.get((index, offset)) or (f"+0x{offset:x}" if type(offset) is int else "???")
    return f"  {number:>2}  {str(image.get('name') or '???')[:28]:<28}  {where}"


def headline(crash, label):
    payload = crash["payload"]
    exception = payload.get("exception") if isinstance(payload.get("exception"), dict) else {}
    what = " ".join(str(exception[key]) for key in ("type", "signal") if exception.get(key)) or "unknown exception"
    if exception.get("subtype"):
        what += f" ({diagnostics.redact_line(str(exception['subtype']))})"
    when = datetime.fromtimestamp(crash["captured"], timezone.utc).strftime("%H:%M:%S")
    return f"{crash['process']} crashed: {what} at {when} UTC" + (f" {label}" if label else "")


def top_frame(crash):
    for frame in crash["frames"]:
        index = frame.get("imageIndex")
        image = crash["images"][index] if type(index) is int and 0 <= index < len(crash["images"]) else {}
        if frame.get("symbol") and not str(image.get("name", "")).startswith(RUNTIME_IMAGES):
            return f"{frame['symbol']} in {image.get('name', '???')}"
    return "no symbolicated frame outside the runtime"


def detail(crash, label, image_dirs=()):
    """The job-log block for one crash: what, where, why, and its crashed thread."""
    payload = crash["payload"]
    lines = [headline(crash, label)]
    termination = payload.get("termination") if isinstance(payload.get("termination"), dict) else {}
    if termination.get("indicator"):
        sender = f", sent by {termination['byProc']}" if termination.get("byProc") else ""
        lines.append(f"  termination: {termination['indicator']}{sender}")
    asi = payload.get("asi") if isinstance(payload.get("asi"), dict) else {}
    for image, messages in list(asi.items())[:4]:
        for message in (messages if isinstance(messages, list) else [messages])[:4]:
            lines.append(f"  {image}: {diagnostics.redact_line(str(message))[:300]}")
    if crash["kind"] == "propagated":
        lines.append("  (the selector re-raised the signal of the process it watched; its stack shows where it was)")
    thread = crash["thread"]
    title = f"thread {crash['threadIndex']}" if crash["threadIndex"] is not None else "crashed thread"
    if thread.get("name") or thread.get("queue"):
        title += f" ({thread.get('name') or thread.get('queue')})"
    resolved = resolve(crash, image_dirs)
    lines.append(f"  {title}, top {min(FRAME_COUNT, len(crash['frames']))} of {len(crash['frames'])} frames:")
    lines += [frame_line(number, frame, crash["images"], resolved)
              for number, frame in enumerate(crash["frames"][:FRAME_COUNT])]
    if crash["thrown"]:
        lines.append(f"  last exception backtrace, top 10 of {len(crash['thrown'])} frames:")
        lines += [frame_line(number, frame, crash["images"], {}) for number, frame in enumerate(crash["thrown"][:10])]
    return lines


def tail(path, limit=LOG_LIMIT):
    """The last `limit` bytes of a regular file as text, cut at a line start."""
    path = Path(path)
    if path.is_symlink() or not path.is_file():
        return None
    size = path.stat().st_size
    with path.open("rb") as stream:
        if size > limit:
            stream.seek(size - limit)
        data = stream.read(limit)
    if size > limit and b"\n" in data:
        data = data.split(b"\n", 1)[1]
    return data.decode("utf-8", errors="replace")


def redact_log(text):
    return "".join(diagnostics.redact_line(line).replace("journey-loopback-token", "<redacted>")[:2000] + "\n"
                   for line in text.splitlines())


def export_journeys(test_artifacts, output):
    """Redacted logs of every journey that left its directory behind, as
    (directory name, {log name: redacted text})."""
    exported = []
    for directory in sorted(Path(test_artifacts).glob("app-journey*")):
        if directory.is_symlink() or not directory.is_dir():
            continue
        logs = {}
        for source, name in JOURNEY_LOGS:
            try:
                text = tail(directory / source)
            except OSError:
                continue
            if text is None:
                continue
            logs[name] = redact_log(text)
            target = Path(output) / directory.name
            target.mkdir(parents=True, exist_ok=True)
            (target / name).write_text(logs[name], encoding="utf-8")
        exported.append((directory.name, logs))
    return exported


def emit(lines, summary=None):
    text = "".join(line + "\n" for line in lines)
    print(text, end="", flush=True)
    if summary is not None:
        with open(summary, "a", encoding="utf-8") as stream:
            stream.write(text)


def report_lines(crashes, windows, image_dirs, labels=None):
    """Job-log lines for a set of crashes: a count that names the expected
    fixtures, then every other crash in detail, the product's first."""
    unexpected = [crash for crash in crashes if crash["kind"] != "expected"]
    expected = len(crashes) - len(unexpected)
    # The product first, then a selector that re-raised its child's crash.
    unexpected.sort(key=lambda crash: (crash["kind"] == "propagated", -crash["captured"]))
    lines, annotations = [], []
    for number, crash in enumerate(unexpected):
        label = (labels or {}).get(crash["path"]) or attribute(crash, windows)
        if number < DETAILED_REPORTS:
            lines += detail(crash, label, image_dirs)
        else:
            lines.append(headline(crash, label) + f" ({crash['path'].name})")
        if crash["kind"] == "unexpected" and len(annotations) < ANNOTATIONS:
            message = f"{headline(crash, label)}; {top_frame(crash)}. The crashed thread is in the job log."
            annotations.append(f"::warning title={crash['process']} crashed::" + message.replace("%", "%25"))
    count = f"{len(unexpected)} unexpected"
    if expected:
        count += f", {expected} expected test-supervisor fixture crash{'' if expected == 1 else 'es'} ignored"
    return [f"Apple crash reports: {count}", *lines], annotations


def collect(args):
    try:
        since = float(Path(args.since_file).read_text().strip()) if args.since_file else 0.0
    except (OSError, ValueError):
        since = 0.0
    output = Path(args.output)
    reports = [path for _, _, path in diagnostics.scan_reports(None, since - 5) if path.suffix == ".ips"]
    crashes = [crash for crash in map(describe, reports) if crash is not None]
    windows = selector_windows(args.build_dir) if args.build_dir else []
    lines, annotations = report_lines(crashes, windows, args.image_dir)
    copied = [crash for crash in crashes if crash["kind"] != "expected"][:REPORT_COUNT]
    if copied:
        (output / "reports").mkdir(parents=True, exist_ok=True)
    for crash in copied:
        try:
            shutil.copyfile(crash["path"], output / "reports" / crash["path"].name)
        except OSError as error:
            lines.append(f"  {crash['path'].name}: not copied ({type(error).__name__})")
    for name, logs in export_journeys(args.test_artifacts, output) if args.test_artifacts else ():
        source = next((log for log in ("app.stderr.log", "spool.log") if logs.get(log, "").strip()), None)
        if source is None:
            lines.append(f"{name}: retained without app logs")
            continue
        last = logs[source].splitlines()[-LOG_TAIL:]
        lines.append(f"{name}: last {len(last)} lines of {source} (redacted; all of its logs are in the artifact)")
        lines += [f"  | {line}" for line in last]
    summary = None
    if copied or len(lines) > 1:
        output.mkdir(parents=True, exist_ok=True)
        summary = output / "summary.txt"
        summary.unlink(missing_ok=True)
    emit(lines, summary)
    emit(annotations)
    return 0


def summarize(args):
    crashes, labels, seen = [], {}, set()
    for root in args.root:
        root = Path(root)
        for path in sorted(root.rglob("*.ips")) if root.is_dir() else ():
            # The driver copies one report into every capture whose window holds it.
            if path.name in seen:
                continue
            crash = describe(path)
            if crash is not None:
                seen.add(path.name)
                crashes.append(crash)
                labels[path] = f"(captured in {path.parent.relative_to(root).as_posix()})"
    if crashes:
        lines, annotations = report_lines(crashes, [], (), labels)
        emit(lines)
        emit(annotations)
    else:
        print("Apple crash reports: none in the simulator diagnostics", flush=True)
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    host = commands.add_parser("collect", help="copy and print this macOS host's reports since the tests started")
    host.add_argument("--since-file", help="file holding the epoch seconds the tests started at")
    host.add_argument("--build-dir", help="build directory holding the native *-results.json journals")
    host.add_argument("--test-artifacts", help="directory holding retained app-journey-* directories")
    host.add_argument("--image-dir", action="append", default=[], help="directory of local images for atos")
    host.add_argument("--output", required=True)
    simulator = commands.add_parser("summarize", help="print the reports copied into simulator diagnostics")
    simulator.add_argument("root", nargs="+")
    args = parser.parse_args(argv)
    try:
        return collect(args) if args.command == "collect" else summarize(args)
    except Exception as error:  # Evidence collection must never fail the job.
        print(f"Apple crash reports unavailable: {type(error).__name__}: {error}", file=sys.stderr, flush=True)
        return 0


if __name__ == "__main__":
    sys.exit(main())
