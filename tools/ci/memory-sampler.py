#!/usr/bin/env python3
"""Sample macOS runner memory while an Apple job builds next to a booted simulator.

  memory-sampler.py record SAMPLES.tsv [SECONDS]   append a sample every SECONDS (default 15)
  memory-sampler.py summary SAMPLES.tsv [BOOT.json] print the job's extremes, also to the step summary

Each sample: time, free %, available (free + inactive + speculative) MiB,
compressed MiB, swap used MiB and cumulative swapouts. Summed process RSS
counts shared simulator pages many times over, so the simulator's cost is
read instead as the drop in available memory across its early boot.
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

FIELDS = ("time", "free_percent", "available_mib", "compressed_mib", "swap_mib", "swapouts")


def output(arguments):
    return subprocess.run(arguments, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
                          timeout=20, check=False).stdout


def sample():
    vm = output(["vm_stat"])
    page = int(re.search(r"page size of (\d+) bytes", vm).group(1))
    pages = {key.strip().lower(): int(value) for key, value in re.findall(r"^([^:\n]+):\s+(\d+)\.?$", vm, re.M)}
    mib = lambda count: round(count * page / 2**20)
    available = sum(pages.get(key, 0) for key in ("pages free", "pages inactive", "pages speculative"))
    free = re.search(r"free percentage: (\d+)%", output(["memory_pressure", "-Q"]))
    swap = re.search(r"used = ([0-9.]+)M", output(["sysctl", "-n", "vm.swapusage"]))
    return (int(time.time()), int(free.group(1)) if free else -1, mib(available),
            mib(pages.get("pages occupied by compressor", 0)), round(float(swap.group(1))) if swap else -1,
            pages.get("swapouts", 0))


def record(path, interval):
    with path.open("a", encoding="utf-8") as stream:
        if stream.tell() == 0:
            stream.write("\t".join(FIELDS) + "\n")
        while True:
            try:
                stream.write("\t".join(map(str, sample())) + "\n")
                stream.flush()
            except (OSError, AttributeError, ValueError, subprocess.SubprocessError):
                pass
            time.sleep(interval)


def boot_cost(rows, record):
    """Available memory just before the early boot and once it was ready."""
    try:
        state = json.loads(record.read_text(encoding="utf-8"))
        started, finished = state["started"], state["finished"]
    except (OSError, ValueError, KeyError, TypeError):
        return None
    before = [row for row in rows if row["time"] <= started]
    after = [row for row in rows if row["time"] >= finished]
    if not before or not after:
        return None
    first, ready = before[-1]["available_mib"], after[0]["available_mib"]
    return (f"- available memory across the simulator boot ({state.get('status')}): {first} -> {ready} MiB "
            f"(down {first - ready} MiB; the build's first steps overlap it)")


def summary(path, record=None):
    text = path.read_text(encoding="utf-8") if path.is_file() else ""
    rows = [dict(zip(FIELDS, map(int, line.split("\t"))))
            for line in text.splitlines()[1:] if line.count("\t") == len(FIELDS) - 1]
    if not rows:
        print("memory sampler: no samples")
        return 0
    least = lambda key: min(row[key] for row in rows)
    most = lambda key: max(row[key] for row in rows)
    text = "\n".join([
        "### Runner memory", "",
        f"- samples: {len(rows)} over {(rows[-1]['time'] - rows[0]['time']) / 60:.0f} min",
        f"- lowest free: {least('free_percent')}%, lowest available: {least('available_mib')} MiB",
        f"- most compressed: {most('compressed_mib')} MiB, most swap used: {most('swap_mib')} MiB, "
        f"swapouts during the job: {rows[-1]['swapouts'] - rows[0]['swapouts']}",
    ] + ([cost] if record and (cost := boot_cost(rows, record)) else [])) + "\n"
    print(text)
    if summary_path := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(summary_path, "a", encoding="utf-8") as stream:
            stream.write(text + "\n")
    return 0


if __name__ == "__main__":
    mode, path = sys.argv[1], Path(sys.argv[2])
    if mode == "record":
        record(path, int(sys.argv[3]) if len(sys.argv) > 3 else 15)
    else:
        raise SystemExit(summary(path, Path(sys.argv[3]) if len(sys.argv) > 3 else None))
