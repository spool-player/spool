#!/usr/bin/env python3
"""Say whether a merge-queue run that failed only on infrastructure left a
pull request that is safe to re-queue, and at which head.

A failed merge_group run has already removed its pull request, and re-running
the run cannot put it back. `.github/workflows/retry-infrastructure.yml` calls
this once tools/ci/infra-failure.py has classified the run as infrastructure:

  merge-queue-verdict.py --run RUN.json   print the verdict; exits nonzero only when a GitHub call fails

A pull request is safe to re-queue when this run's failed checks removed it
and its head has not moved since it was queued. The workflow cannot re-queue
it itself: an entry enqueued with GITHUB_TOKEN gets no merge_group run (GitHub
starts no workflow for events that token causes) and would stall the queue.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

QUEUE_BRANCH = re.compile(r"^gh-readonly-queue/[^/]+/pr-(?P<number>[1-9][0-9]*)-[0-9a-f]{40}$")
QUERY = """query($owner: String!, $name: String!, $number: Int!) {
  repository(owner: $owner, name: $name) {
    pullRequest(number: $number) {
      state isInMergeQueue headRefOid
      timelineItems(last: 10, itemTypes: [ADDED_TO_MERGE_QUEUE_EVENT, REMOVED_FROM_MERGE_QUEUE_EVENT,
                                          PULL_REQUEST_COMMIT, HEAD_REF_FORCE_PUSHED_EVENT]) {
        nodes { __typename ... on RemovedFromMergeQueueEvent { reason beforeCommit { oid } } }
      }
    }
  }
}"""


def pull_request_number(run):
    """The queued pull request's number from a merge_group run, else None."""
    match = QUEUE_BRANCH.fullmatch(str(run.get("head_branch", "")))
    return int(match["number"]) if run.get("event") == "merge_group" and match else None


def decide(run, pull_request):
    """Return (True, head oid) when safe to re-queue, else (False, reason)."""
    if pull_request.get("state") != "OPEN":
        return False, "it is no longer open"
    if pull_request.get("isInMergeQueue"):
        return False, "it is still in the merge queue"
    items = pull_request.get("timelineItems", {}).get("nodes", [])
    removed = items[-1] if items else {}
    if not (removed.get("__typename") == "RemovedFromMergeQueueEvent" and removed.get("reason") == "failed_checks"
            and (removed.get("beforeCommit") or {}).get("oid") == run.get("head_sha")):
        return False, "this run's failed checks were not the last thing to change it"
    # Commits and force pushes are timeline items too: nothing between the
    # enqueue and this removal means the queue tested today's head.
    if len(items) < 2 or items[-2].get("__typename") != "AddedToMergeQueueEvent":
        return False, "its head changed while it was queued"
    head = pull_request.get("headRefOid")
    if not (isinstance(head, str) and re.fullmatch(r"[0-9a-f]{40}", head)):
        return False, "its head is unknown"
    return True, head


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--run", type=Path, required=True, help="the failed run from the Actions API")
    args = parser.parse_args()
    run = json.loads(args.run.read_text())
    number = pull_request_number(run)
    if number is None:
        print("Not a merge-queue run.")
        return 0
    owner, name = run["repository"]["full_name"].split("/")
    response = subprocess.run(["gh", "api", "graphql", "-f", f"query={QUERY}", "-f", f"owner={owner}",
                               "-f", f"name={name}", "-F", f"number={number}"],
                              check=True, stdout=subprocess.PIPE, text=True).stdout
    safe, detail = decide(run, json.loads(response)["data"]["repository"]["pullRequest"])
    if safe:
        print(f"Pull request #{number} left the merge queue on infrastructure only; re-queue it at {detail}.")
    else:
        print(f"Pull request #{number} failed in the merge queue on infrastructure only, but do not re-queue it "
              f"blindly: {detail}.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
