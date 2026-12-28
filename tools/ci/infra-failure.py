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
    # Printed only when both selector-listing launches of a phase were killed
    # from outside before listing (no receipt, crash report or crash cause).
    "simulator-enumeration-kill": re.compile(r"^device test infrastructure failed: SelectorEnumerationKilled$"),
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
# A step whose every error is one service or hosted-image fault, and which
# printed each of the rows listed after that message. Neither step builds or
# runs Spool code, and a compiler error anywhere in the log still vetoes it.
STEP_SIGNATURES = {
    "homebrew-sandbox": (
        re.compile(r"##\[group\]Run bash tools/apple/install-build-tools\.sh"),
        re.compile(r"##\[error\]Homebrew's files could not be checked inside the macOS sandbox\.")),
    # GitHub Pages stopped syncing the uploaded site, and deploy-pages gave up
    # and cancelled the deployment it had created.
    "pages-deploy-timeout": (
        re.compile(r"##\[group\]Run actions/deploy-pages@\S+"),
        re.compile(r"##\[error\]Timeout reached, aborting!"),
        re.compile(r"Current status: syncing_files"),
        re.compile(r"Canceled deployment with ID \S+")),
}
STEP_EXIT = re.compile(r"##\[error\]Process completed with exit code [0-9]+\.")
COMPILER_ERROR = re.compile(
    r"^\S[^:]*:[0-9]+(?::[0-9]+)?: (?:fatal )?error: |\berror C[0-9]{4}: |^ninja: build stopped")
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
# Aggregate ci-gate job whose only failure is needs already classified as
# infrastructure in the same run.
GATE_SIGNATURE = "gate-follows-infra"
GATE_JOB = re.compile(r"^ci-gate(?: \([^()]+\))?$")
GATE_RESULT = re.compile(r"^(?P<need>[A-Za-z_][A-Za-z0-9_-]*): (?P<result>[a-z_-]+)(?P<rejected>  <- not accepted)?$")
# Map each `ci-gate` need key in build-artifacts.yml to its Actions job name(s).
GATE_NEEDS = {
    "toolchain": re.compile(r"^Toolchain versions$"),
    "lint": re.compile(r"^Lint scripts$"),
    "linux-sanitizers": re.compile(r"^Linux real decoder and package consumer ASan/UBSan$"),
    "linux-packages": re.compile(r"^Linux packages$"),
    "macos-dmg": re.compile(r"^macOS DMG \(.+\)$"),
    "ios": re.compile(r"^iOS / "),
    "tvos": re.compile(r"^tvos / "),
    "webos-ipk": re.compile(r"^webOS IPK$"),
    "android-apks": re.compile(r"^Android (?!universal ).+ APK$"),
    "android-device-tests": re.compile(r"^Android .+ tests$"),
    "android-universal-apk": re.compile(r"^Android universal APK$"),
    "windows-x64": re.compile(r"^Windows x64 portable and installer$"),
}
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


def step_failure(rows):
    """Match a STEP_SIGNATURES entry: every step that printed an error is that
    step, every error it printed is that message, and it printed each required
    row. A retry, in the step or as a later step of the same kind, may fail the
    same way; any other error anywhere is a real failure."""
    if any(COMPILER_ERROR.search(row) for row in rows):
        return None
    steps = []
    for row in rows:
        if row.startswith("##[group]Run "):
            steps.append([row])
        elif steps:
            steps[-1].append(row)
        elif row.startswith("##[error]"):
            return None
    failed = [step for step in steps if any(row.startswith("##[error]") for row in step)]
    for name, (header, message, *required) in STEP_SIGNATURES.items():
        if failed and all(
                header.fullmatch(step[0]) and any(message.fullmatch(row) for row in step)
                and all(message.fullmatch(row) or STEP_EXIT.fullmatch(row)
                        for row in step if row.startswith("##[error]"))
                and all(any(pattern.fullmatch(row) for row in step) for pattern in required)
                for step in failed):
            return name
    return None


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
    if signature := step_failure(rows):
        return True, signature
    return False, "no infrastructure signature in the failing step"


def read(path):
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""


def is_gate_job(name):
    return GATE_JOB.fullmatch(name) is not None


def gate_not_accepted(rows):
    """Return the not-accepted needs of a ci-gate step, or None if it failed another way."""
    errors = [index for index, row in enumerate(rows) if row.startswith("##[error]")]
    if len(errors) != 1 or rows[errors[0]] != "##[error]Process completed with exit code 1.":
        return None
    step = failing_step(rows)
    if not step or step[-1] != "##[error]Process completed with exit code 1.":
        return None
    body = step[:-1]
    if body and body[0].startswith("##[group]Run "):
        body = body[1:]
        if "##[endgroup]" in body:
            body = body[body.index("##[endgroup]") + 1:]
    if not body:
        return None
    rejected = []
    for row in body:
        match = GATE_RESULT.fullmatch(row)
        if not match:
            return None
        if match["rejected"]:
            rejected.append(match["need"])
    return rejected or None


def need_matches_job(need, job_name):
    if job_name == need or job_name.startswith(f"{need} / "):
        return True
    pattern = GATE_NEEDS.get(need)
    return pattern is not None and pattern.search(job_name) is not None


def decide(jobs, evidence):
    failed = [job for job in jobs if job.get("conclusion") in ("failure", "cancelled", "timed_out")]
    if not failed:
        print("no failed or cancelled jobs")
        return False
    logs = {}
    results = {}
    for job in failed:
        job_id = job["id"]
        if job.get("conclusion") == "timed_out":
            results[job_id] = (False, "job timed out")
        else:
            log_text = read(evidence / f"{job_id}.log")
            logs[job_id] = log_text
            results[job_id] = classify(log_text, read(evidence / f"{job_id}.annotations"))

    non_gate_failed = [job for job in failed if not is_gate_job(job.get("name", ""))]
    for job in failed:
        job_id = job["id"]
        name = job.get("name", "")
        infrastructure, detail = results[job_id]
        if infrastructure or not is_gate_job(name) or detail != "no infrastructure signature in the failing step":
            continue
        rejected = gate_not_accepted(lines(logs.get(job_id, "")))
        if not rejected:
            continue
        missing, non_infra = [], []
        for need in rejected:
            matched = [other for other in non_gate_failed if need_matches_job(need, other.get("name", ""))]
            if not matched:
                missing.append(need)
            elif not all(results[other["id"]][0] for other in matched):
                non_infra.append(need)
        if not missing and not non_infra:
            results[job_id] = (True, GATE_SIGNATURE)
        elif missing:
            results[job_id] = (False, f"gate need not in failed jobs: {', '.join(missing)}")
        else:
            results[job_id] = (False, f"gate waits on non-infrastructure failure: {', '.join(non_infra)}")

    retry = True
    for job in failed:
        infrastructure, detail = results[job["id"]]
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
