#!/usr/bin/env python3
"""Run Spool transport scenarios inside disposable Linux network namespaces."""

import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

import clients
import fixture
import netpath

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PROFILES = json.loads((HERE / "profiles.json").read_text())
# If this process dies, even by SIGKILL, every case and its namespaces go with it.
ISOLATE = ["setpriv", "--pdeathsig", "KILL", "unshare", "--user", "--map-root-user", "--net"]
ISOLATE += ["--pid", "--fork", "--kill-child", "--mount-proc"]
QUICK = [("lan", "link"), ("lte-good", "link"), ("transpacific", "link"), ("cable", "competition")]
FULL = [(name, "link") for name in PROFILES] + [
    ("cable" if cause == "competition" else "fibre", cause) for cause in fixture.CAUSES[1:]
]


def parse():
    p = argparse.ArgumentParser(
        description=__doc__,
        prog="tools/test-transport-netns.sh",
        epilog="Without any of these options but --libmpv and --output, the wrapper runs the "
        "loopback acceptance tests: --lan-slow-origin, --auto-wan, --rtt-ms N, --loss-percent N, "
        "--counts 1,4,auto, --protocols http1,tcp,prefer-h3.",
    )
    mode = p.add_mutually_exclusive_group()
    mode.add_argument("--list", action="store_true", help="list profiles and sources")
    mode.add_argument(
        "--check", action="store_true", help="calibrate loss, delay, rate and queue in each direction"
    )
    mode.add_argument("--quick", action="store_true", help="short playback smoke set (default)")
    mode.add_argument("--full", action="store_true", help="all links plus isolated non-link causes")
    mode.add_argument("--profile", action="append", help="repeat to select multiple paths")
    p.add_argument("--profiles", type=Path, help="JSON file with extra profiles for --profile and --list")
    p.add_argument(
        "--cause", choices=fixture.CAUSES, action="append", help="repeat to cross with selected profiles"
    )
    p.add_argument("--libmpv", type=Path)
    p.add_argument("--compare", type=Path, help="second libmpv, run with matching seeds")
    p.add_argument("--transport-helper", type=Path, default=ROOT / "mpv/test/curl_transport.py")
    p.add_argument("--spool", type=Path, help="installed Spool binary for offscreen play-url")
    p.add_argument("--bitrate", choices=fixture.BITRATES, type=int, default=1800, help="Spool video kbit/s")
    p.add_argument("--requests", type=int, choices=range(5), default=0, help="0 auto or 1–4 fixed lanes")
    p.add_argument("--repeat", type=int, default=1)
    p.add_argument("--seconds", type=int, help="override wall-clock observation window")
    p.add_argument("--jobs", type=int, choices=range(1, 7), default=4)
    p.add_argument("--seed", type=int, default=314159)
    p.add_argument("--output", type=Path, default=ROOT / "build/transport-packet-performance/scenarios.json")
    a = p.parse_args()
    if a.profiles:
        PROFILES.update(json.loads(a.profiles.read_text()))
    if unknown := set(a.profile or []) - PROFILES.keys():
        p.error(f"unknown profile {', '.join(sorted(unknown))}, see --list")
    if a.repeat < 1 or a.seed < 1 or (a.seconds is not None and a.seconds < 3):
        p.error("repeat and seed must be positive, seconds at least 3")
    if a.cause and not a.profile:
        p.error("select --profile with --cause")
    if a.spool and (a.libmpv or a.compare or a.requests or "reader" in (a.cause or [])):
        p.error("--spool uses its linked library, playback speed and request policy")
    if a.check and (a.libmpv or a.compare or a.spool):
        p.error("--check runs independently of a player")
    if a.list:
        for name, data in PROFILES.items():
            print(
                f"{name:21} {data['rtt_ms']:3} ms   {data['down_mbps']:7g}/{data['up_mbps']:g} Mbit/s   {data['source']}"
            )
        p.exit()
    if not hasattr(os, "unshare") or not all(
        shutil.which(x) for x in ("setpriv", "unshare", "ip", "tc", "ss", "ethtool", "nsenter")
    ):
        p.exit(
            77, "SKIP: need Linux, Python 3.12+, iproute2, ethtool and util-linux (nix develop .#native)\n"
        )
    probe = ISOLATE + [
        "sh",
        "-ec",
        (
            "ip link add name test0 type veth peer name test1; "
            "tc qdisc add dev test0 root netem delay 1ms slot 1ms 2ms seed 42"
        ),
    ]
    if subprocess.run(probe, capture_output=True, check=False).returncode:
        p.exit(77, "SKIP: private user/network namespaces, veth or netem unavailable\n")
    if not a.check:
        if not (a.spool or a.libmpv):
            p.error("choose --libmpv or --spool")
        paths = [a.spool] if a.spool else [a.libmpv, a.transport_helper, a.compare]
        if any(path and not path.is_file() for path in paths):
            p.error("missing player, library or transport helper")
        if a.spool and (
            not all(shutil.which(x) for x in ("ffmpeg", "qtpaths6", "Xvfb", "dbus-run-session"))
            or not os.getenv("SPOOL_TEST_DRI_DIR")
        ):
            p.exit(77, "SKIP: missing native app fixture tools (nix develop .#native)\n")
    return a


def inside(job):
    if job["check"]:
        return netpath.router(
            job, lambda j: netpath.calibration(j, False), lambda j: netpath.calibration(j, True)
        )
    return netpath.router(job, fixture.serve, clients.play)


def truth(job, link, events, elapsed):
    """Piecewise injection labels and physical link budget on the client clock."""
    cause = job["cause"]
    link = [point for point in link if point["s"] < elapsed]
    changes = [dict(**point, cause=cause) for point in link]
    if cause == "stall":
        changes += [{"s": fixture.STALL[0], "origin_mbps": 0}, {"s": fixture.STALL[1], "origin_mbps": None}]
    elif cause == "bursts":
        for t in range(int(elapsed) + 1):
            changes += [{"s": t, "origin_mbps": None}, {"s": t + fixture.BURST, "origin_mbps": 0}]
    elif cause == "slow":
        changes.append({"s": 0, "origin_mbps": fixture.CAP_MBPS})
    elif cause == "per-connection":
        changes.append({"s": 0, "per_connection_mbps": fixture.CAP_MBPS})
    elif cause == "reader":
        changes.append({"s": 0, "playback_speed": 0.25, "demand_mbps": fixture.BYTE_RATE * 8 / 4e6})
    elif cause == "ttfb":
        changes.append({"s": 0, "header_delay_ms": fixture.TTFB * 1000})
    # Log the moving ceiling, including intervals where a lane is waiting
    # for headers. Demand, link rate and offered traffic remain distinct.
    if cause in ("ttfb", "per-connection"):
        sending = set()
        waiting = set()
        for e in events:
            if e["action"] not in ("request", "body", "complete", "closed"):
                continue
            conn = e["connection"]
            waiting.discard(conn)
            sending.discard(conn)
            if e["action"] == "request":
                waiting.add(conn)
            elif e["action"] == "body":
                sending.add(conn)
            changes.append(
                {
                    "s": e["s"],
                    "waiting": len(waiting),
                    "sending": len(sending),
                    "origin_mbps": fixture.CAP_MBPS * len(sending)
                    if cause == "per-connection"
                    else None
                    if sending
                    else 0,
                }
            )
    changes += [e for e in events if e["action"] in ("competition", "reset")]
    changes = sorted((e for e in changes if e["s"] < elapsed), key=lambda e: e["s"])
    budget = sum(p["down_mbps"] * (q["s"] - p["s"]) for p, q in zip(link, link[1:] + [{"s": elapsed}]))
    state = {}
    timeline = []
    for point in changes:
        if point.get("action") == "reset":
            timeline.append(point)
            continue
        if point.get("action") == "competition":
            point = {"s": point["s"], "cross_mbps": point["mbps"]}
        state.pop("handover", None)
        state.update(point)
        available = max(0, state["down_mbps"] - state.get("cross_mbps", 0))
        ceilings = {"link": available}
        if state.get("origin_mbps") is not None:
            ceilings["origin"] = state["origin_mbps"]
        if "demand_mbps" in state:
            ceilings["reader"] = state["demand_mbps"]
        timeline.append(
            dict(state, limit=min(ceilings, key=ceilings.get), ceiling_mbps=min(ceilings.values()))
        )
    return timeline, budget * 125000


def scenario(job):
    base = {k: job[k] for k in ("name", "cause", "seed", "build", "seconds")}
    with tempfile.TemporaryDirectory(dir=job["root"]) as tmp:
        folder = Path(tmp)

        def read(name):
            return json.loads((folder / name).read_text())

        try:
            proc = subprocess.run(
                ISOLATE + [sys.executable, __file__, "--inside"],
                cwd=tmp,
                input=json.dumps(job),
                text=True,
                capture_output=True,
                check=False,
                timeout=job["seconds"] + 25,
            )
        except subprocess.TimeoutExpired:
            return dict(base, status="harness-timeout")
        if proc.returncode:
            # Never a player log, URL or request.
            kind = (folder / "error").read_text() if (folder / "error").exists() else "worker"
            return dict(base, status="harness-error", error=kind)
        base["host"] = read("host.json")
        busy = base["host"]["busy"]
        if job["check"]:
            legs = {key: read(key + ".json") for key in ("up", "down")}
            passed = all(x["passed"] for x in legs.values())
            return dict(base, **legs, status="host-busy" if busy else "ok" if passed else "mismatch")
        result = read("result.json")
        events = [json.loads(line) for line in (folder / "events.jsonl").read_text().splitlines()]
        changes, budget = truth(job, read("link.json"), events, result["elapsed_s"])
        if any(e["action"] == "origin-error" for e in events):
            result["status"] = "harness-error"
        elif busy:
            result["status"] = "host-busy"
        if job["spool"]:
            result["fetched_bytes"], result["wasted_bytes"] = fixture.acknowledged_body(events)
        fetched = result["fetched_bytes"]
        return dict(
            base,
            **result,
            truth=changes,
            origin_events=events,
            capacity_bytes=budget,
            capacity_pct=100 * fetched / budget if fetched is not None and budget else None,
            connections=sum(e["action"] == "connected" for e in events),
        )


FIELDS = (
    "first_byte_ms",
    "first_progress_ms",
    "stall_s",
    "stall_count",
    "seek_ms",
    "capacity_pct",
    "fetched_bytes",
    "wasted_bytes",
    "connections",
    "cpu_s",
    "queue_p95_ms",
)


def void(row):
    """The simulator or a busy PC spoiled this run, so it says nothing about the player."""
    return row["status"].startswith(("harness", "host"))


def aggregate(rows):
    valid = [r for r in rows if not void(r)]
    summary = {
        "runs": len(rows),
        "failures": sum(r["status"] != "ok" for r in valid),
        "void": len(rows) - len(valid),
    }
    for key in FIELDS:
        values = [r[key] for r in valid if r.get(key) is not None]
        if values:
            summary[key] = {"median": statistics.median(values), "min": min(values), "max": max(values)}
    return summary


def verdict(a, b):
    if a["void"] or b["void"]:
        return "invalid"
    if a["failures"] != b["failures"]:
        return "better" if b["failures"] < a["failures"] else "worse"
    if a["failures"] == a["runs"]:
        return "same"

    def latency(row):
        return sum(
            row.get(k, {}).get("median", 0) * factor
            for k, factor in (("first_progress_ms", 1), ("stall_s", 1000), ("seek_ms", 1))
        )

    delta = latency(b) - latency(a)
    if abs(delta) <= max(100, latency(a) * 0.1):
        return "same"
    return "better" if delta < 0 else "worse"


def report(rows, check):
    summaries = {}
    if check:
        for row in rows:
            for key in ("down", "up"):
                leg = row.get(key)
                if leg:
                    print(
                        f"{key:4} {leg['delay_ms']:5.1f} ms {leg['mbps']:5.2f} Mbit/s "
                        f"{leg['loss_pct']:4.1f}% loss {leg['queue_ms']:5.1f} ms queue  {row['status']}"
                    )
                else:
                    print(row["status"])
        return summaries
    print("Median times in ms except stalls and CPU in seconds. Transfer sizes in decimal MB.")
    print(
        "path / cause                build  byte  play #  stall  seek   use    MB waste conn   CPU queue failures  change"
    )
    for row in rows:
        name = row["name"] + "/" + row["cause"]
        if void(row):
            print(name, row["build"], row["status"], row.get("error", ""), file=sys.stderr)
        build = row["build"]
        group = summaries.setdefault(name, {})
        if build in group:
            continue
        summary = aggregate(
            [
                r
                for r in rows
                if r["build"] == build and r["name"] == row["name"] and r["cause"] == row["cause"]
            ]
        )
        group[build] = summary
        if build == "B":
            group["verdict"] = verdict(group["A"], summary)

        def show(key, scale=1, digits=0, summary=summary):
            return "-" if key not in summary else f"{summary[key]['median'] / scale:.{digits}f}"

        print(
            f"{name:27} {build:>5} {show('first_byte_ms'):>5} {show('first_progress_ms'):>5} "
            f"{show('stall_count'):>1} {show('stall_s', 1, 2):>6} {show('seek_ms'):>5} {show('capacity_pct', 1, 1):>5}% "
            f"{show('fetched_bytes', 1e6, 1):>5} {show('wasted_bytes', 1e6, 1):>5} "
            f"{show('connections'):>4} {show('cpu_s', 1, 2):>5} {show('queue_p95_ms'):>5} "
            f"{summary['failures']:>5}/{summary['runs']:<3} {group.get('verdict', '')}"
        )
    return summaries


def main():
    # Clean up after a plain kill the way Ctrl-C does.
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    args = parse()
    cases = (
        [(name, cause) for name in args.profile for cause in (args.cause or ["link"])]
        if args.profile
        else FULL
        if args.full
        else QUICK
    )
    if args.check:
        cases = [("check", "link")]
    if args.spool:
        cases = [case for case in cases if case[1] != "reader"]
    players = {"A": args.spool or args.libmpv}
    if args.compare:
        players["B"] = args.compare
    with tempfile.TemporaryDirectory(prefix="spool-net-") as tmp:
        if not args.check:
            fixture.media(Path(tmp), args.spool)
        jobs = []
        for repetition in range(args.repeat):
            for name, cause in cases:
                for build, path in players.items():
                    seconds = args.seconds or (
                        26 if name == "train" else 18 if args.full or args.profile else 9
                    )
                    jobs.append(
                        {
                            "name": name,
                            "cause": cause,
                            "build": build,
                            "root": tmp,
                            "seconds": seconds,
                            "profile": netpath.CHECK if args.check else PROFILES[name],
                            "check": args.check,
                            "library": str(path.resolve()) if path else None,
                            "requests": args.requests,
                            "helper": str(args.transport_helper.resolve()),
                            "seed": args.seed + repetition,
                            "spool": str(args.spool.resolve()) if args.spool else None,
                            "bitrate": args.bitrate,
                        }
                    )
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            rows = list(pool.map(scenario, jobs))
    summaries = report(rows, args.check)
    hashes = {}
    for build, path in players.items():
        if path and not args.check:
            with path.open("rb") as stream:
                hashes[build] = hashlib.file_digest(stream, "sha256").hexdigest()
    document = {
        "schema": 1,
        "profiles": {j["name"]: j["profile"] for j in jobs},
        "builds": hashes,
        "client": "calibration" if args.check else "spool" if args.spool else "libmpv",
        "requests": args.requests,
        "bitrate_kbps": args.bitrate if args.spool else fixture.BYTE_RATE * 8 / 1000,
        "summary": summaries,
        "runs": rows,
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(document, indent=2, allow_nan=False) + "\n")
    statuses = [r["status"] for r in rows]
    if any(s.startswith("harness") or s == "mismatch" for s in statuses) or (
        args.quick and any(not void(r) and r["status"] != "ok" for r in rows)
    ):
        return 1
    busy = statuses.count("host-busy")
    if busy:
        print(f"SKIP: PC too busy to measure {busy} of {len(rows)} runs, repeat them", file=sys.stderr)
        return 77
    return 0


if __name__ == "__main__":
    # The helper is loaded from the mpv checkout, which must stay clean.
    sys.dont_write_bytecode = True
    if sys.argv[1:] == ["--inside"]:
        try:
            sys.exit(inside(json.load(sys.stdin)))
        except Exception as error:
            # RuntimeErrors here are our own fixed texts. Others may hold a path or URL.
            Path("error").write_text(str(error) if type(error) is RuntimeError else type(error).__name__)
            raise
    sys.exit(main())
