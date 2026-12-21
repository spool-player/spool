#!/usr/bin/env python3
"""Prove that the merge queue already ran the tests a master push can omit."""
import json
import os
import subprocess


# Job success alone wouldn't catch a skipped test step. A renamed or missing
# check costs a full build until this list is updated.
REQUIRED = {
    "ci-gate": {"Require every build and test job"},
    "Linux real decoder and package consumer ASan/UBSan": {
        "Exercise actual bounded decoder and provider-package consumer",
        "Prove foreign-owner admission at the actual server boundary",
    },
    "Android x86_64 APK": {
        "Run Android phone traditional and real GPU GUI e2e tests",
        "Run Android TV traditional and real GPU GUI e2e tests",
    },
    "macOS DMG (arm64)": {"Run macOS traditional and real GUI e2e tests"},
    "Windows x64 portable and installer": {"Run Windows traditional and real OpenGL GUI e2e tests"},
    "iOS / iOS (iphonesimulator arm64)": {"Run iOS traditional and real GPU GUI e2e tests"},
    "tvos / tvOS (appletvsimulator arm64)": {"Run tvOS traditional and real GPU GUI e2e tests"},
}


def api(path):
    return json.loads(subprocess.check_output(
        ["gh", "api", f"repos/spool-player/spool/actions/{path}"], stderr=subprocess.PIPE, timeout=15))


def verified_run(sha, get=api):
    result = get(f"workflows/build-artifacts.yml/runs?event=merge_group&head_sha={sha}&per_page=2")
    if result["total_count"] != 1:
        return None
    run, = result["workflow_runs"]
    if (run["event"] != "merge_group" or run["head_sha"] != sha
            or not run["head_branch"].startswith("gh-readonly-queue/master/")
            or run["status"] != "completed" or run["conclusion"] != "success"):
        return None

    response = get(f"runs/{run['id']}/jobs?filter=latest&per_page=100")
    jobs = response["jobs"]
    if len(jobs) != response["total_count"]:
        return None
    covered = set()
    for job in jobs:
        name = job["name"]
        if name not in REQUIRED:
            continue
        if (name in covered or job["run_attempt"] != run["run_attempt"]
                or job["conclusion"] != "success" or job["head_sha"] != sha):
            return None
        passed = {step["name"] for step in job["steps"] if step["conclusion"] == "success"}
        if not REQUIRED[name] <= passed:
            return None
        covered.add(name)
    return run["id"] if covered == REQUIRED.keys() else None


if __name__ == "__main__":
    try:
        run_id = verified_run(os.environ["GITHUB_SHA"])
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError, AttributeError) as error:
        print(f"::warning::Queue lookup failed ({type(error).__name__}). Running full CI.")
    else:
        if run_id:
            print(f"Using test results from merge queue run {run_id}.")
            with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as output:
                print("passed=true", file=output)
        else:
            print("No complete matching merge queue evidence. Running full CI.")
