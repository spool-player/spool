#!/usr/bin/env python3
"""Decide whether a failed workflow run failed only on CI infrastructure.

Each failed or cancelled job must match one explicit signature below, in the
step that failed (or, for runner-level failures, its check-run annotations),
and its log must carry no test outcome. Anything else is a real failure and is
never retried. `.github/workflows/retry-infrastructure.yml` documents the same
list and re-runs a run once when this exits 0.

  infra-failure.py --jobs JOBS.json --evidence DIR   decide for a run
  infra-failure.py LOG...                            classify saved logs
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import sys

# Searched in the failing step of a job log.
LOG_SIGNATURES = {
    "simctl-timeout": re.compile(
        r"^(?:device test|Apple simulator smoke) infrastructure failed: TimeoutExpired \(simctl [a-z_]+\)"),
    "simulator-startup-kill": re.compile(
        r"^(?:traditional|e2e)/[A-Za-z0-9][A-Za-z0-9._-]*: "
        r"infrastructure: killed (?:before|right after) runner entry$"),
    "simulator-control-plane": re.compile(
        r"^(?:(?:traditional|e2e)/[A-Za-z0-9][A-Za-z0-9._-]*|application UI launch): "
        r"infrastructure: CoreSimulator control plane timed out$"),
    "download-http-5xx-6xx": re.compile(r"The requested URL returned error: [56][0-9]{2}\b"),
    "maven-http-429-5xx": re.compile(r"Could not GET '[^']+'\. Received status code (?:429|5[0-9]{2}) from server"),
    "chocolatey-5xx": re.compile(
        r"community\.chocolatey\.org.*Response status code does not indicate success: 5[0-9]{2}\b"),
    "plex-upstream-startup": re.compile(r"^Plex upstream: server never became ready \(infrastructure\)$"),
    "runner-shutdown": re.compile(r"The runner has received a shutdown signal"),
}
ACTIONS_SERVICE_STEP = re.compile(
    r"##\[group\]Run actions/(?:upload-artifact|download-artifact|cache(?:/restore|/save)?)@\S+")
ACTIONS_SERVICE_SIGNATURES = {
    "actions-service-network": re.compile(
        r"(?:Unable to make request|Failed to (?:Create|Finalize)Artifact): "
        r"(?:ENOTFOUND|ECONNRESET|ETIMEDOUT|EAI_AGAIN|ECONNREFUSED)\b"),
    "actions-service-5xx": re.compile(
        r"Failed request: \(5[0-9]{2}\)|Unexpected HTTP response from blob storage: 5[0-9]{2}\b|"
        r"Unable to download artifact\. Unexpected status: 5[0-9]{2}\b"),
}
# Check-run annotations of a job; a job that never started has no log.
ANNOTATION_SIGNATURES = {
    "runner-not-acquired": re.compile(r"^The job was not acquired by Runner of type hosted even after multiple attempts"),
    "runner-shutdown": LOG_SIGNATURES["runner-shutdown"],
}
# Compound multi-line signatures in the failing step.
HIGH_LOAD_THRESHOLD = 50.0
LOST_LAUNCH_IDENTITY = re.compile(
    r"^app-journey: mobile journey ownership launch failed "
    r"\(RuntimeError: production app launch did not expose its OS process identity\)$")
DIAGNOSTICS_STALL_SUMMARY = re.compile(
    r"^Apple simulator diagnostics summary \((?P<selector>(?:traditional|e2e)/[A-Za-z0-9][A-Za-z0-9._-]*) failed\): "
    r"load1=(?P<load>[0-9]+(?:\.[0-9]+)?) simctl_timeouts=(?P<timeouts>[A-Za-z0-9._,-]+)$")
SIMCTL_STALL_CAPTURES = frozenset({"simulator-launchctl.txt", "simulator-log.txt"})
COMPOUND_SIGNATURES = frozenset({"simulator-launch-identity-stall"})
# A person or a newer run cancelled it; never undo that.
ANNOTATION_VETOES = (re.compile(r"^The run was canceled by "),
                     re.compile(r"^Canceling since a higher priority waiting request"))
# Any test outcome anywhere in the log vetoes a retry.
OUTCOME = re.compile(r"^(?P<selector>(?:(?:traditional|e2e)/)?[A-Za-z0-9][A-Za-z0-9._-]*): "
                     r"(?P<status>failed|crashed|timed-out|start-failed|interrupted)$")
# The status each selector-level infrastructure line accounts for.
INFRASTRUCTURE = re.compile(r"^(?P<selector>(?:traditional|e2e)/[A-Za-z0-9][A-Za-z0-9._-]*): infrastructure: "
                            r"(?P<cause>killed (?:before|right after) runner entry|"
                            r"CoreSimulator control plane timed out)$")
EXPLAINS = {"killed before runner entry": "crashed", "killed right after runner entry": "crashed",
            "CoreSimulator control plane timed out": "timed-out"}
# A selector that printed a crash cause died of its own fault, whatever else
# the log says about it.
VETOES = (re.compile(r"spool-test-require:"), re.compile(r"spool-test-crash: "), re.compile(r"^FAIL!  : "),
          re.compile(r"^application UI launch: FAILED$"),
          re.compile(r"^[A-Za-z0-9_-]+: selector exited -?\d+"),
          re.compile(r"^Plex fake: failed$"))

PREFIX = re.compile(r"^(?:[^\t]*\t[^\t]*\t)?(?:﻿)?(?:\d{4}-\d\d-\d\dT[0-9:.]+Z ?)?")
ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")


def lines(text):
    # Accept both the API log (`<timestamp> text`) and `gh run view --log`
    # (`<job>\t<step>\t<timestamp> text`).
    return [PREFIX.sub("", ANSI.sub("", line), count=1).rstrip() for line in text.splitlines()]


def failing_step(rows):
    # The step that failed: from the last step header before the first error.
    end = next((index for index, row in enumerate(rows) if row.startswith("##[error]")), len(rows) - 1)
    start = max((index for index, row in enumerate(rows[:end]) if row.startswith("##[group]Run ")), default=0)
    return rows[start:end + 1]


def actions_service_failure(rows):
    # A later step can fail before emitting a selector outcome. Require every
    # error to match so an earlier service outage cannot hide that failure.
    service_step = False
    signature = None
    for row in rows:
        if row.startswith("##[group]Run "):
            service_step = ACTIONS_SERVICE_STEP.fullmatch(row) is not None
        elif row.startswith("##[error]"):
            if not service_step:
                return None
            match = next((name for name, pattern in ACTIONS_SERVICE_SIGNATURES.items() if pattern.search(row)), None)
            if not match:
                return None
            signature = signature or match
    return signature


def launch_identity_stall_count(rows):
    """Count e2e/app-journey failures explained by a lost launch identity
    during a measured CoreSimulator control-plane stall (simctl capture
    timeout plus very high host load)."""
    count = 0
    in_attempt = False
    lost_identity = False
    stalled_capture = False

    def flush():
        nonlocal count, in_attempt, lost_identity, stalled_capture
        if in_attempt and lost_identity and stalled_capture:
            count += 1
        in_attempt = False
        lost_identity = False
        stalled_capture = False

    for row in rows:
        if row.startswith("##[group]Run ") or row.startswith("##[error]"):
            flush()
            continue
        if match := OUTCOME.match(row):
            flush()
            if match["selector"] == "e2e/app-journey" and match["status"] == "failed":
                in_attempt = True
            continue
        if not in_attempt:
            continue
        if LOST_LAUNCH_IDENTITY.match(row):
            lost_identity = True
        elif match := DIAGNOSTICS_STALL_SUMMARY.match(row):
            timeouts = set(match["timeouts"].split(","))
            if (match["selector"] == "e2e/app-journey" and float(match["load"]) >= HIGH_LOAD_THRESHOLD
                    and (timeouts & SIMCTL_STALL_CAPTURES)):
                stalled_capture = True
    flush()
    return count


def veto(rows):
    outcomes, explained = Counter(), Counter()
    for row in rows:
        if match := INFRASTRUCTURE.match(row):
            explained[match["selector"], EXPLAINS[match["cause"]]] += 1
        elif match := OUTCOME.match(row):
            if match["status"] not in ("crashed", "timed-out") and not (
                    match["selector"] == "e2e/app-journey" and match["status"] == "failed"):
                return f"test outcome: {row}"
            outcomes[match["selector"], match["status"]] += 1
        elif any(pattern.search(row) for pattern in VETOES):
            return f"test outcome: {row}"
    explained["e2e/app-journey", "failed"] += launch_identity_stall_count(rows)
    # A crash is infrastructure only when its own diagnostic showed a kill
    # before any test code ran (no breadcrumb, or runner-entry alone), a
    # timeout only when simctl, not the selector, stopped answering, and a
    # lost launch identity only during a measured control-plane stall; any
    # other one is real.
    for (selector, status), count in outcomes.items():
        if count > explained[selector, status]:
            return f"test outcome: {selector}: {status}"
    return None


def classify(log="", annotations=""):
    """Return (True, signature) for infrastructure, else (False, reason)."""
    rows = lines(log)
    if reason := veto(rows):
        return False, reason
    notes = lines(annotations)
    if cancelled := next((row for row in notes if any(pattern.search(row) for pattern in ANNOTATION_VETOES)), None):
        return False, f"cancelled: {cancelled}"
    for row in notes:
        for name, pattern in ANNOTATION_SIGNATURES.items():
            if pattern.search(row):
                return True, name
    step = failing_step(rows) if rows else ()
    for row in step:
        for name, pattern in LOG_SIGNATURES.items():
            if pattern.search(row):
                return True, name
    if launch_identity_stall_count(step) > 0:
        return True, "simulator-launch-identity-stall"
    if signature := actions_service_failure(rows):
        return True, signature
    return False, "no infrastructure signature in the failing step"


def read(path):
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""


def decide(jobs, evidence):
    failed = [job for job in jobs if job.get("conclusion") in ("failure", "cancelled", "timed_out")]
    if not failed:
        print("no failed or cancelled jobs")
        return False
    retry = True
    for job in failed:
        if job.get("conclusion") == "timed_out":
            infrastructure, detail = False, "job timed out"
        else:
            infrastructure, detail = classify(read(evidence / f"{job['id']}.log"),
                                              read(evidence / f"{job['id']}.annotations"))
        print(f"{job.get('name', job['id'])}: {'infrastructure' if infrastructure else 'not retried'} ({detail})")
        retry &= infrastructure
    return retry


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--jobs", type=Path, help="JSON array of the run's jobs from the Actions API")
    parser.add_argument("--evidence", type=Path, help="directory of <job id>.log and <job id>.annotations")
    parser.add_argument("logs", nargs="*", type=Path, help="saved job logs to classify (dry run)")
    args = parser.parse_args()
    if args.jobs:
        if args.logs or not args.evidence:
            parser.error("--jobs needs --evidence and no log arguments")
        return 0 if decide(json.loads(args.jobs.read_text()), args.evidence) else 1
    if not args.logs:
        parser.error("pass --jobs and --evidence, or saved logs")
    results = [classify(read(path)) for path in args.logs]
    for path, (infrastructure, detail) in zip(args.logs, results):
        print(f"{path}: {'infrastructure' if infrastructure else 'not retried'} ({detail})")
    return 0 if all(infrastructure for infrastructure, _ in results) else 1


if __name__ == "__main__":
    sys.exit(main())
