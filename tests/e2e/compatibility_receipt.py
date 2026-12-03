# Sanitized receipts survive ordinary fixture setup and cleanup failures.
import argparse
from functools import wraps
import json
from pathlib import Path
import re
import signal

_active = None
_MARKERS = ("spool-test-require: ", "spool-test-crash: ")
_URL = re.compile(r"\b([a-z][a-z0-9+.-]*://)(?:[^@/\s]*@)?([^/\s?#]+)\S*", re.IGNORECASE)
_SECRET = re.compile(r"(token|password|secret|authorization|api[_-]?key)(\S*?[=:]\s*)\S+", re.IGNORECASE)


def redacted(line, limit=300):
    """One log line with only the host of each URL and no credential values, bounded."""
    return _SECRET.sub(r"\1\2<redacted>", _URL.sub(r"\1\2/<redacted>", line))[:limit]


def echo_tail(label, lines, limit=60):
    """Print the last lines of a process log, keeping any earlier failure markers."""
    lines = list(lines)
    earlier = [line for line in lines[:-limit] if line.startswith(_MARKERS)][:20]
    for line in earlier + lines[-limit:]:
        print(f"{label}| {redacted(line)}")


def selector_result(name, process):
    """A selector's receipt row. A failure says why in the log and the receipt."""
    result = {"selectorExitCode": process.returncode, "passed": process.returncode == 0}
    if process.returncode == 0:
        return result
    lines = (process.stderr or "").splitlines()
    if process.returncode < 0:
        try:
            result["selectorSignal"] = signal.Signals(-process.returncode).name
        except ValueError:
            pass
    markers = [line for line in lines if line.startswith(_MARKERS)]
    if markers:
        result["selectorFailure"] = redacted(markers[0], 200)
    print(f"{name}: selector exited {process.returncode} {result.get('selectorSignal', '')}".rstrip())
    echo_tail(f"{name} stderr", lines)
    return result


def set_phase(phase):
    if phase not in ("prerequisites", "synthetic-media", "server-startup", "selector", "cleanup"):
        raise ValueError("unknown compatibility phase")
    _active["phase"] = phase


def receipt_results():
    return _active["fixtures"]


def fixture_failure(results, name, error):
    previous = results.get(name, {})
    cleanup = "selectorExitCode" in previous
    results[name] = {**previous, "passed": False, "errorType": type(error).__name__,
                     "phase": "cleanup" if cleanup else _active["phase"]}
    if cleanup:
        results[name]["cleanupErrorType"] = type(error).__name__


def compatibility_runner(provider):
    def decorate(main):
        @wraps(main)
        def run():
            global _active
            parser = argparse.ArgumentParser(add_help=False)
            parser.add_argument("--report", type=Path)
            known, _ = parser.parse_known_args()
            if known.report is None:
                return main()
            path = known.report
            _active = {"format": 1, "provider": provider, "status": "failed",
                       "phase": "prerequisites", "fixtures": {}}
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(json.dumps(_active) + "\n", encoding="utf-8")
            code = 1
            try:
                code = main()
            except Exception as error:
                _active["errorType"] = type(error).__name__
                # Never export exception strings, endpoints or server output.
                print(provider + ": failed during " + _active["phase"] + " (" + type(error).__name__ + ")")
            finally:
                saved = json.loads(path.read_text(encoding="utf-8"))
                saved.update(_active)
                saved["status"] = "passed" if code == 0 else "failed"
                path.write_text(json.dumps(saved, indent=2) + "\n", encoding="utf-8")
                _active = None
            return code
        return run
    return decorate
