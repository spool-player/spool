#!/usr/bin/env python3
"""Count why recent GitHub Actions runs failed, by family, job and selector.

  failure-census.py [--limit 50] [--event push|pull_request|merge_group]
                    [--since YYYY-MM-DD] [--json OUT.json] [--markdown OUT.md]

For each failed job of the last --limit failed runs it reads the job log (and
its check-run annotations), classifies it with tools/ci/infra-failure.py,
picks out the failing step, selectors and a few key lines, and assigns a
family. Logs and API answers for finished runs are cached under
$XDG_CACHE_HOME/spool-ci-census, so a second run costs a handful of calls.
It reads the core rate limit before starting and every few calls, and waits
for the reset rather than spend the last --reserve calls the shared quota has.
Printed lines have URLs, hostnames and token-shaped strings removed.
"""
import argparse
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
import gzip
import importlib.util
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import threading
import time

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("infra_failure", HERE / "infra-failure.py")
infra = importlib.util.module_from_spec(spec)
spec.loader.exec_module(infra)

TAIL_LINES = 4000
CACHE = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "spool-ci-census"


class Api:
    """`gh api` with a cache for immutable answers and a rate-limit floor."""

    def __init__(self, repo, reserve):
        self.repo, self.reserve = repo, reserve
        self.calls, self.lock, self.remaining = 0, threading.Lock(), None
        self.check_rate()

    def check_rate(self):
        core = json.loads(self.raw(["rate_limit"], counted=False))["resources"]["core"]
        self.remaining = core["remaining"]
        if self.remaining < self.reserve:
            wait = max(0, core["reset"] - time.time()) + 5
            print(f"rate limit: {self.remaining} calls left, below the reserve of {self.reserve}; "
                  f"waiting {wait / 60:.0f} min for the reset", file=sys.stderr)
            time.sleep(wait)
            self.check_rate()

    def raw(self, args, counted=True):
        if counted:
            with self.lock:
                self.calls += 1
                if self.calls % 20 == 0:
                    self.check_rate()
        for attempt in range(4):
            result = subprocess.run(["gh", "api", "--allow-escape-sequences", *args], capture_output=True)
            if result.returncode == 0:
                return result.stdout.decode("utf-8", "replace")
            error = result.stderr.decode("utf-8", "replace")
            if re.search(r"HTTP 4(?:04|10)\b", error):
                return None
            if re.search(r"rate limit|HTTP 403|HTTP 429|HTTP 5\d\d", error, re.I):
                time.sleep(30 * (attempt + 1))
                continue
            raise RuntimeError(f"gh api {args[0]}: {redact(error.strip())[:200]}")
        raise RuntimeError(f"gh api {args[0]}: gave up after retries")

    def cached(self, name, args, binary=False):
        path = CACHE / self.repo.replace("/", "_") / name
        if path.exists():
            data = gzip.decompress(path.read_bytes()).decode("utf-8", "replace")
            return None if data == "\0missing" else data
        data = self.raw(args)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(gzip.compress(("\0missing" if data is None else data).encode()))
        return data


REDACTIONS = (
    (re.compile(r"\b[a-z][a-z0-9+.-]*://\S+", re.I), "<url>"),
    (re.compile(r"\b(?:gh[pousr]|github_pat)_[A-Za-z0-9_]+"), "<token>"),
    (re.compile(r"(?i)\b(bearer|token|api[_-]?key|access[_-]?token|password|secret|"
                r"x-emby-token|x-plex-token|authorization)([\"']?\s*[:=]\s*[\"']?)(?:(?:Bearer|Basic|MediaBrowser)\s+)?\S+"),
     r"\1\2<redacted>"),
    (re.compile(r"\b(?:\d{1,3}\.){3}\d{1,3}(?::\d+)?\b"), "<ip>"),
    (re.compile(r"\b(?:[a-z0-9-]+\.)+(?:com|net|org|io|dev|tv|me|uk|de|xyz|cloud|lan|local|home)(?::\d+)?\b", re.I),
     "<host>"),
    (re.compile(r"\b[A-Za-z0-9_-]*[0-9][A-Za-z0-9_-]*[A-Za-z][A-Za-z0-9_-]{30,}\b|\b[0-9a-f]{32,}\b"), "<redacted>"),
)


def redact(text):
    for pattern, replacement in REDACTIONS:
        text = pattern.sub(replacement, text)
    return text


# Lines worth showing, most telling first.
KEY_LINES = (
    re.compile(r": infrastructure: |infrastructure failed: "),
    infra.OUTCOME,
    re.compile(r"^FAIL!  : |spool-test-require:|spool-test-crash: "),
    re.compile(r"\b(?:error|fatal error)(?: [A-Z]+\d+)?: ", re.I),
    re.compile(r"^\s*\d+ - \S+ \((?:Failed|Timeout|SEGFAULT|Subprocess aborted|Child aborted|Exception)\)"),
    re.compile(r"Killed|out of memory|exit code 137|lost communication|shutdown signal|exceeded the maximum", re.I),
    re.compile(r"^##\[error\]"),
)
CTEST_FAILED = re.compile(r"^\s*\d+ - (?P<name>\S+) \((?:Failed|Timeout|SEGFAULT|Subprocess aborted|"
                          r"Child aborted|Exception|Not Run)\)")
PHASE = re.compile(r"^(?P<selector>[A-Za-z0-9][A-Za-z0-9._-]*): failure phase (?P<phase>\S+)")
QTEST_FAIL = re.compile(r"^FAIL!  : (?P<name>[A-Za-z0-9_:]+)\(")
RESOURCE = re.compile(r"out of memory|Killed: 9|exit code 137|signal 9\b|lost communication with the server|"
                      r"The runner has received a shutdown signal|No space left on device", re.I)
TIMEOUT = re.compile(r"has exceeded the maximum execution time|The action '.*' has timed out|"
                     r"##\[error\]The operation was canceled", re.I)


def platform(job_name):
    rules = (("macOS DMG", r"^macOS|DMG"), ("iOS", r"\biOS\b"), ("tvOS", r"\btvOS\b"),
             ("Android", r"Android"), ("Windows", r"Windows"), ("webOS", r"webOS"),
             ("Linux", r"Linux"), ("lint/toolchain", r"Lint|Toolchain"), ("gate", r"ci-gate|retry"))
    return next((name for name, rule in rules if re.search(rule, job_name)), "other")


def analyse(job, log, annotations):
    rows = infra.lines(log or "")
    tail = rows[-TAIL_LINES:]
    notes = infra.lines(annotations or "")
    infrastructure, detail = infra.classify("\n".join(tail), "\n".join(notes))
    step = next((s["name"] for s in job.get("steps", []) if s.get("conclusion") == "failure"), None)
    selectors = []
    for row in tail:
        for pattern in (infra.OUTCOME, infra.INFRASTRUCTURE, CTEST_FAILED, QTEST_FAIL):
            if match := pattern.match(row):
                name = match.groupdict().get("selector") or match.groupdict().get("name")
                if name not in selectors:
                    selectors.append(name)
    keys = []
    for index, row in enumerate(tail):
        if match := PHASE.match(row):
            selectors.append(f"{match['selector']}@{match['phase']}")
            keys += [row] + tail[index + 1:index + 2]
    for pattern in KEY_LINES:
        for row in tail + notes:
            if len(keys) == 3:
                break
            if pattern.search(row) and row.strip() and row not in keys and "Process completed with exit code" not in row:
                keys.append(row)
    if not keys:
        keys = [row for row in tail if row.startswith("##[error]")][:3] or notes[:1]

    # tools/apple/runner-health.sh: slowest simctl answer, least free memory, busiest
    # top-5 CPU and its alert (slow_simctl, low_free). max_load1 is descriptive only:
    # on 3-vCPU macOS VMs it counts blocked threads, not CPU demand.
    health = next((dict(pair.split("=", 1) for pair in row.split()[1:] if "=" in pair)
                   for row in reversed(tail) if row.startswith("runner-health: ")), None)
    base = platform(job["name"])
    text = "\n".join(tail + notes)
    if base == "gate":
        family = "ci-gate (follows other jobs)"
    elif infrastructure and detail.startswith(("simctl", "simulator")):
        family = "Apple simulator/control plane"
    elif infrastructure:
        family = f"infra: {detail}"
    elif job.get("conclusion") == "timed_out" or TIMEOUT.search(text):
        family = f"{base}: job timeout"
    elif RESOURCE.search(text):
        family = f"{base}: runner shutdown/OOM/disk"
    elif selectors:
        family = f"{base}: test selector"
    elif base == "Android" and re.search(r"emulator", (step or "") + text[-20000:], re.I):
        family = "Android: emulator"
    else:
        family = f"{base}: step {step or 'unknown'}"
    return {
        "family": family, "infrastructure": infrastructure, "classifier": detail, "step": step,
        "selectors": selectors[:10], "runner_health": health, "key_lines": [redact(row.strip())[:220] for row in keys],
    }


def seconds(start, end):
    if not start or not end:
        return None
    parse = lambda value: datetime.fromisoformat(value.replace("Z", "+00:00"))
    return max(0.0, (parse(end) - parse(start)).total_seconds())


def failed_runs(api, args):
    query = "status=failure&per_page=100"
    if args.event:
        query += f"&event={args.event}"
    if args.since:
        query += f"&created=>={args.since}"
    runs, page = [], 1
    while len(runs) < args.limit:
        data = json.loads(api.raw([f"repos/{args.repo}/actions/runs?{query}&page={page}"]))
        batch = [run for run in data["workflow_runs"] if run.get("conclusion") == "failure"]
        runs += batch
        if len(data["workflow_runs"]) < 100:
            break
        page += 1
    return runs[:args.limit]


def collect(api, args):
    jobs = []
    runs = failed_runs(api, args)
    print(f"{len(runs)} failed runs", file=sys.stderr)

    def run_jobs(run):
        name = f"jobs/{run['id']}-{run['run_attempt']}.json.gz"
        data = api.cached(name, [f"repos/{args.repo}/actions/runs/{run['id']}/attempts/{run['run_attempt']}"
                                 f"/jobs?per_page=100"])
        return run, json.loads(data)["jobs"] if data else []

    def job_record(item):
        run, job = item
        log = api.cached(f"logs/{job['id']}.log.gz", [f"repos/{args.repo}/actions/jobs/{job['id']}/logs"])
        notes = api.cached(f"annotations/{job['id']}.json.gz",
                           [f"repos/{args.repo}/check-runs/{job['id']}/annotations?per_page=50"])
        messages = "\n".join(note.get("message", "") for note in json.loads(notes or "[]"))
        record = analyse(job, log, messages)
        record.update({
            "run_id": run["id"], "attempt": run["run_attempt"], "job_id": job["id"], "job": job["name"],
            "workflow": run["name"], "event": run["event"], "branch": redact(run.get("head_branch") or ""),
            "created": run["created_at"], "conclusion": job["conclusion"], "log_missing": log is None,
            "duration_s": seconds(job.get("started_at"), job.get("completed_at")),
            "queue_s": seconds(job.get("created_at"), job.get("started_at")),
        })
        return record

    with ThreadPoolExecutor(args.workers) as pool:
        failed = [(run, job) for run, run_jobs_ in pool.map(run_jobs, runs) for job in run_jobs_
                  if job.get("conclusion") in ("failure", "timed_out")]
        jobs = list(pool.map(job_record, failed))
    return runs, jobs


def median_minutes(values):
    values = [value for value in values if value is not None]
    return round(statistics.median(values) / 60, 1) if values else None


def summarise(runs, jobs, api):
    counted = [job for job in jobs if not job["family"].startswith("ci-gate")]

    def table(key):
        groups = defaultdict(list)
        for job in counted:
            for value in (key(job) if callable(key) else [job[key]]):
                groups[value].append(job)
        return [{"name": name, "count": len(items), "runs": len({job["run_id"] for job in items}),
                 "median_duration_min": median_minutes(job["duration_s"] for job in items),
                 "median_queue_min": median_minutes(job["queue_s"] for job in items),
                 "example": items[0]["key_lines"][:1], "ids": [f"{job['run_id']}/{job['job_id']}" for job in items][:6]}
                for name, items in sorted(groups.items(), key=lambda kv: -len(kv[1]))]

    normalise = lambda name: re.sub(r"\s+\(.*?\)$", "", name) if not name.startswith(("Android", "macOS")) else name
    return {
        "generated": datetime.now().isoformat(timespec="seconds"), "failed_runs": len(runs),
        "failed_jobs": len(counted), "infrastructure_jobs": sum(job["infrastructure"] for job in counted),
        "runs_by_event": Counter(run["event"] for run in runs), "api_calls": api.calls,
        "families": table("family"), "jobs": table(lambda job: [normalise(job["job"])]),
        "selectors": table(lambda job: job["selectors"]), "steps": table(lambda job: [job["step"] or "?"]),
        "records": jobs,
    }


def markdown(summary, top=15):
    out = [f"# CI failure census ({summary['generated']})", "",
           f"{summary['failed_runs']} failed runs ({dict(summary['runs_by_event'])}), "
           f"{summary['failed_jobs']} failed jobs, {summary['infrastructure_jobs']} classified infrastructure. "
           f"API calls: {summary['api_calls']}.", ""]
    for title, key in (("Families", "families"), ("Jobs", "jobs"), ("Selectors", "selectors"),
                       ("Failing steps", "steps")):
        out += [f"## {title}", "", "| count | runs | med dur min | med queue min | name | example | run/job ids |",
                "|---:|---:|---:|---:|---|---|---|"]
        for row in summary[key][:top]:
            example = (row["example"][0] if row["example"] else "").replace("|", "\\|")[:140]
            out.append(f"| {row['count']} | {row['runs']} | {row['median_duration_min']} | {row['median_queue_min']} "
                       f"| {row['name']} | {example} | {' '.join(row['ids'][:3])} |")
        out.append("")
    return "\n".join(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--repo", default="spool-player/spool")
    parser.add_argument("--limit", type=int, default=50, help="failed runs to read (default 50)")
    parser.add_argument("--event", choices=("push", "pull_request", "merge_group"))
    parser.add_argument("--since", help="only runs created on or after this date (YYYY-MM-DD)")
    parser.add_argument("--reserve", type=int, default=1000, help="API calls never to spend (default 1000)")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--json", type=Path, help="write the full summary and per-job records here")
    parser.add_argument("--markdown", type=Path, help="write the tables here instead of stdout")
    args = parser.parse_args()

    api = Api(args.repo, args.reserve)
    runs, jobs = collect(api, args)
    summary = summarise(runs, jobs, api)
    if args.json:
        args.json.write_text(json.dumps(summary, indent=1, default=dict))
    text = markdown(summary)
    if args.markdown:
        args.markdown.write_text(text + "\n")
    else:
        print(text)


if __name__ == "__main__":
    main()
