#!/usr/bin/env python3
"""Run Spool transport scenarios inside disposable Linux network namespaces."""

import argparse
import concurrent.futures
import hashlib
import json
import math
import os
import random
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
from high_bitrate import MODES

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
        "--cause", choices=fixture.CAUSES + fixture.PLAYBACK_CAUSES, action="append",
        help="repeat to cross with selected profiles"
    )
    p.add_argument("--libmpv", type=Path)
    p.add_argument("--compare", type=Path, help="second libmpv, run with matching seeds")
    p.add_argument("--transport-helper", type=Path, default=ROOT / "mpv/test/curl_transport.py")
    p.add_argument("--spool", type=Path, help="installed Spool binary for offscreen play-url")
    p.add_argument("--bitrate", choices=fixture.BITRATES, type=int, default=1800, help="Spool video kbit/s")
    p.add_argument("--requests", type=int, choices=range(5), default=0, help="0 auto or 1–4 fixed lanes")
    p.add_argument("--sweep", action="store_true",
                   help="pair automatic playback with one unchunked response and every fixed count")
    p.add_argument("--maximum", type=int, choices=range(1, 17), default=8, help="request limit for --sweep")
    p.add_argument("--screen", action="store_true",
                   help="short sweep of fixed counts and range caps using negotiated HTTP")
    p.add_argument("--range-kib", type=int, choices=(64, 256, 1024, 4096), action="append",
                   help="fixed range cap for --sweep, repeat to cross with each fixed count")
    p.add_argument("--video-mbps", type=int, choices=(2, 5, 6, 20, 23, 60, 96, 120),
                   help="decode a virtual 100 GB MP4 with libmpv instead of the WAV control")
    p.add_argument("--cache-mib", type=int, help="video forward cache in MiB, with half as much history")
    p.add_argument("--grant-mib", type=int, help="video transport memory above the baseline in MiB")
    p.add_argument("--tail-index", action="store_true", help="put the MP4 index at the end")
    p.add_argument("--preroll", type=float, default=0, help="decode this many extra seconds before each exact jump")
    p.add_argument("--single-prior", action="store_true", help="seed automatic with a healthy single HTTP/2 result")
    p.add_argument("--learn-from", type=Path, help="reuse automatic observations from a previous video run")
    p.add_argument("--tls", action="store_true", help="compare HTTP/1.1, HTTP/2 and HTTP/3 via nginx")
    p.add_argument("--http-mode", choices=("auto", *MODES), default="auto",
                   help="select a single TLS policy outside a sweep")
    p.add_argument("--played", type=int, help="finish after N media seconds, scoring at 60, 300 and 1200")
    p.add_argument("--jump-at", type=int, help="make a single jump after this many media seconds")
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
    if a.screen:
        if a.range_kib or a.sweep:
            p.error("--screen selects its own sweep")
        a.sweep = True
    if a.sweep and (a.spool or a.check or a.requests):
        p.error("--sweep needs libmpv and selects request counts itself")
    if not a.sweep and (a.range_kib or a.maximum != 8):
        p.error("--range-kib and --maximum require --sweep")
    if a.video_mbps and (a.spool or a.check or not shutil.which("ffmpeg")):
        p.error("--video-mbps needs libmpv and ffmpeg")
    if a.cache_mib is not None and (not a.video_mbps or not 16 <= a.cache_mib <= 4096):
        p.error("--cache-mib needs --video-mbps and 16 to 4096 MiB")
    if a.grant_mib is not None and (not a.video_mbps or not 0 <= a.grant_mib <= 64):
        p.error("--grant-mib needs --video-mbps and 0 to 64 MiB")
    if a.tail_index and not a.video_mbps:
        p.error("--tail-index requires --video-mbps")
    if not 0 <= a.preroll <= 10 or (a.preroll and not a.played):
        p.error("--preroll needs --played and a seek offset of 0 to 10 seconds")
    if a.single_prior and (not a.tls or not a.video_mbps or a.requests):
        p.error("--single-prior needs automatic video over TLS")
    if a.learn_from and (not a.video_mbps or a.requests or a.single_prior):
        p.error("--learn-from needs automatic video without a synthetic prior")
    if a.spool and set(a.cause or []).intersection(fixture.PLAYBACK_CAUSES):
        p.error("extra playback causes require libmpv")
    if a.tls and (a.spool or a.check or not all(shutil.which(t) for t in ("openssl", "nginx"))):
        p.error("--tls requires libmpv, nginx with QUIC and openssl")
    if a.tls and set(a.cause or []).intersection(("two-connections", "per-connection")):
        p.error("connection limits apply only to a direct origin")
    if a.http_mode != "auto" and (not a.tls or a.sweep):
        p.error("--http-mode requires --tls without --sweep")
    if a.played is not None and (not a.video_mbps or not 3 <= a.played <= 1200):
        p.error("--played needs --video-mbps and a duration of 3 to 1200 seconds")
    if a.jump_at is not None and (not a.played or not 0 < a.jump_at < a.played):
        p.error("--jump-at must be greater than zero and less than --played")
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
    elif cause in fixture.SOCKET_LIMITS:
        changes.append({"s": 0, "tcp_connections": 1, "refusal": fixture.SOCKET_LIMITS[cause]})
    elif cause == "per-connection":
        changes.append({"s": 0, "per_connection_mbps": fixture.CAP_MBPS})
    elif cause == "reader":
        changes.append({"s": 0, "playback_speed": 0.25, "demand_mbps": fixture.BYTE_RATE * 8 / 4e6})
    elif cause == "ttfb" or cause in fixture.SERVICE_LIMITS:
        delay = job.get("profile", {}).get("header_delay_ms", fixture.TTFB * 1000)
        changes.append({"s": 0, "header_delay_ms": delay})
        if cause in fixture.SERVICE_LIMITS:
            changes.append({"s": 0, "concurrent_gets": fixture.SERVICE_LIMITS[cause],
                            "refusal": None if cause == "serial" else 403})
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


def movie_offset(movie, position):
    # The fixture has 25 constant-size sync samples per second.
    frame = math.floor(round(position * 25, 6))
    return movie["header"] + frame * (movie["bitrate"] // 200)


def jump_progress(seek, body):
    # A synchronous seek command can leave the old GET reading for a frame.
    # Use the last client observation before the new body left the origin.
    progress = seek.pop("progress", [])
    if body is None or not progress or "requests_at_restart" not in seek:
        return
    baseline = None
    times = {}
    for at, ordered in progress:
        if at < body:
            baseline = ordered
        elif baseline is not None:
            for kib in (256, 1024, 2048, 4096, 8192):
                if ordered - baseline >= kib << 10:
                    times.setdefault(str(kib), (at - seek["at_s"]) * 1000)
    if baseline is not None and progress[-1][0] >= body:
        seek.update(ordered_ms=times, ordered_bytes=progress[-1][1] - baseline)


def connection_count(events, tls):
    if tls:
        # nginx opens a separate upstream connection for each proxied GET.
        return len({e["downstream"] for e in events if e.get("downstream") is not None})
    return sum(e["action"] == "connected" for e in events)


def cold_packets(events, at, target, size):
    """Which of the first sixteen video packets overlap a GET on a new socket?"""
    used = set()
    packets = set()
    for event in events:
        if event["action"] != "request":
            continue
        connection = event.get("downstream")
        if connection is None:
            connection = event["connection"]
        if event["s"] < at:
            used.add(connection)
        elif connection not in used:
            first = max(0, (event["offset"] - target) // size)
            last = min(15, (event["end"] - 1 - target) // size)
            packets.update(range(first + 1, last + 2))
    return sorted(packets)


def jump_request(events, at, target):
    """Identify the GET that covered demand, skipping unrelated read-ahead in flight."""
    opened = {}
    downstream = set()
    for event in events:
        if event["action"] == "connected":
            opened[event["connection"]] = event["s"]
        if event["action"] == "request" and event["s"] < at and event.get("downstream") is not None:
            downstream.add(event["downstream"])
        if (event["action"] == "request" and event["s"] >= at
                and event["offset"] <= target < event["end"]):
            connection = event["connection"]
            body = next((e["s"] for e in events if e["action"] == "body"
                         and e["connection"] == connection and e["s"] >= event["s"]), None)
            connected = opened.get(connection)
            reused = connected < at if connected is not None else None
            if event.get("downstream") is not None:
                connection = event["downstream"]
                reused = connection in downstream
            return dict(arrival_ms=1000 * (event["s"] - at), connection=connection, reused=reused,
                        body_s=body, range_bytes=event["end"] - event["offset"])
    return None


def check_protocol(result, mode):
    if mode in MODES and result["status"] == "ok" and MODES[mode][1] not in result["protocols"]:
        result["status"] = "protocol-fallback"


def first_film(rows, job):
    # Replay an independent film. Never optimize on the loss pattern being
    # evaluated or transfer evidence from a different build or path.
    for row in reversed(rows):
        if (row["status"] == "ok" and row["requests"] == 0 and row["seed"] != job["seed"]
                and all(row[k] == job[k] for k in ("name", "cause", "build", "tls"))):
            return clients.playback_samples({"primary-origin-match": True,
                                            "transport-samples": row.get("playback_samples", [])})
    return []


def scenario(job):
    base = {k: job[k] for k in ("name", "cause", "seed", "build", "seconds", "requests", "tls")}
    if "policy" in job:
        base["policy"] = job["policy"]
    if "priors" in job:
        base["prior_count"] = len(job["priors"])
    with tempfile.TemporaryDirectory(dir=job["root"]) as tmp:
        folder = Path(tmp)
        profile = {"XDG_DATA_HOME": str(folder / "data"), "SPOOL_CREDENTIAL_STORE_DIR": str(folder / "store")}
        for directory in profile.values():
            Path(directory).mkdir(mode=0o700)

        def read(name):
            return json.loads((folder / name).read_text())

        try:
            proc = subprocess.run(
                ISOLATE + [sys.executable, __file__, "--inside"],
                cwd=tmp,
                env={**os.environ, **profile},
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
        check_protocol(result, job.get("mode"))
        events = [json.loads(line) for line in (folder / "events.jsonl").read_text().splitlines()]
        if result["seek_at_s"] is not None and not job["spool"]:
            movie = job.get("video")
            for seek in result["seeks"] or [dict(at_s=result["seek_at_s"], target=60)]:
                offset = (movie_offset(movie, seek.get("decode_from", seek["target"]))
                          if movie else 44 + fixture.BYTE_RATE * seek["target"])
                seek["request"] = jump_request(events, seek["at_s"], offset)
                if movie and seek["request"]:
                    seek["cold_packets"] = cold_packets(events, seek["at_s"], offset,
                                                       movie["bitrate"] // 200)
                jump_progress(seek, (seek["request"] or {}).get("body_s"))
                result["jump_request"] = seek["request"]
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
            connections=connection_count(events, job["tls"]),
        )


FIELDS = (
    "first_byte_ms",
    "first_picture_ms",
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


def sweep(job, maximum, caps):
    policies = [dict(job, policy="auto", requests=0, maximum=maximum)]
    screen = job.get("screen")
    for mode in MODES if job.get("tls") and not screen else ["auto"]:
        prefix = mode + "-" if mode != "auto" else ""
        fixed = dict(job, maximum=maximum, mode=mode)
        policies.append(dict(fixed, policy=prefix + "single", requests=1, range_cap=0))
        for size in sorted(set([64, 4096] if screen else caps or [4096])):
            for n in range(1, maximum + 1):
                if screen and n not in ((1, 4) if size == 64 else (1, 2, 4, 8, 12, 16)):
                    continue
                policies.append(dict(fixed, policy=f"{prefix}{n}x{size}", requests=n, range_cap=size << 10))
                if size == 4096 and n < maximum:
                    # Spool's fixed setting also lowers the ceiling. Keep a matched
                    # ceiling above so any effect on range sizing is visible.
                    policies.append(dict(fixed, policy=f"{prefix}fixed-{n}", requests=n,
                                         maximum=n, range_cap=size << 10))
    random.Random(job["seed"]).shuffle(policies)
    return policies


def uncertainty(pairs):
    """Resample paired seeds together, conditional on the selected fixed setting."""
    if len(pairs) < 5:
        return {}
    spread = statistics.stdev(math.log(max(.1, a) / max(.1, b)) for a, b in pairs)
    needed = max(10, math.ceil((2.8 * spread / math.log(1.1)) ** 2))
    rng = random.Random(314159)
    deltas = []
    for _ in range(2000):
        a, b = zip(*rng.choices(pairs, k=len(pairs)))
        deltas.append(statistics.median(a) - statistics.median(b))
    deltas.sort()
    return dict(regret_ci_s=[deltas[49], deltas[1949]], validation_blocks=needed)


def regret(rows, checkpoints):
    """Choose one fixed setting across seeds, never the lucky winner in each block."""
    groups = {}
    spoiled = {(r["name"], r["cause"], r["seed"]) for r in rows if void(r)}
    for row in rows:
        key = (row["name"], row["cause"], row["build"])
        block = groups.setdefault(key, {}).setdefault(row["seed"], {})
        if row["policy"] in block:
            raise ValueError("duplicate policy in paired block")
        block[row["policy"]] = row
    for (name, cause, build), blocks in groups.items():
        policies = sorted(set().union(*blocks.values()))
        valid = [b for seed, b in blocks.items()
                 if len(b) == len(policies) and (name, cause, seed) not in spoiled]
        previous = None
        for label in checkpoints:
            scores = {}
            for policy in policies:
                runs = [b[policy]["checkpoints"] for b in valid
                        if label in b[policy]["checkpoints"]
                        and b[policy]["status"] not in ("protocol-fallback", "peer-no-start")]
                points = [run[label] for run in runs]
                score = dict(failures=len(valid) - len(points))
                intervals = [run[label]["loss_s"] - (run[previous]["loss_s"] if previous else 0)
                             for run in runs]
                score["median_interval_s"] = statistics.median(intervals) if intervals else None
                for suffix in ("", "_half", "_double"):
                    losses = [p.get(f"loss{suffix}_s", p["loss_s"]) for p in points]
                    score[f"median{suffix}_s"] = statistics.median(losses) if losses else None
                scores[policy] = score

            def winner(suffix):
                return min((p for p in policies if p != "auto"),
                           key=lambda p: (scores[p]["failures"], scores[p][f"median{suffix}_s"]))

            fixed = winner("")
            interval = winner("_interval")
            best = scores[fixed]
            auto = scores["auto"]
            delta = None
            interval_delta = None
            stats = {}
            if valid and not auto["failures"] and not best["failures"]:
                delta = auto["median_s"] - best["median_s"]
                interval_delta = auto["median_interval_s"] - scores[interval]["median_interval_s"]
                stats = uncertainty([(b["auto"]["checkpoints"][label]["loss_s"],
                                      b[fixed]["checkpoints"][label]["loss_s"]) for b in valid])
            yield dict(name=name, cause=cause, build=build, checkpoint=label, blocks=len(valid),
                       excluded=len(blocks) - len(valid), fixed=fixed if best["median_s"] is not None else None,
                       fixed_half=winner("_half") if best["median_s"] is not None else None,
                       fixed_double=winner("_double") if best["median_s"] is not None else None, **stats,
                       interval_fixed=interval if best["median_s"] is not None else None,
                       interval_regret_s=interval_delta,
                       auto_failures=auto["failures"], scores=scores, regret_s=delta,
                       regret_pct=100 * delta / max(.1, best["median_s"]) if delta is not None else None)
            previous = label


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
    training = json.loads(args.learn_from.read_text()) if args.learn_from else None
    if training:
        for build, path in players.items():
            with path.open("rb") as stream:
                if training["builds"].get(build) != hashlib.file_digest(stream, "sha256").hexdigest():
                    raise ValueError("training build mismatch")
    with tempfile.TemporaryDirectory(prefix="spool-net-") as tmp:
        video = None
        if args.video_mbps:
            video = fixture.video(Path(tmp), args.video_mbps, args.tail_index)
        elif not args.check:
            fixture.media(Path(tmp), args.spool)
        jobs = []
        for repetition in range(args.repeat):
            for name, cause in cases:
                for build, path in players.items():
                    seconds = args.seconds or (2 * args.played + 45 if args.played else
                        26 if name == "train" else 18 if args.full or args.profile else 9
                    )
                    jobs.append(
                        {
                            "name": name,
                            "cause": cause,
                            "build": build,
                            "root": tmp,
                            "seconds": seconds,
                            "played": args.played,
                            "jump_at": args.jump_at,
                            "cache_mib": args.cache_mib,
                            "grant_mib": args.grant_mib,
                            "preroll": args.preroll,
                            "single_prior": args.single_prior,
                            "video": video,
                            "tls": args.tls,
                            "mode": args.http_mode,
                            "screen": args.screen,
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
        if args.sweep:
            jobs = [case for job in jobs for case in sweep(job, args.maximum, args.range_kib)]
        if training:
            for job in jobs:
                if not job["requests"]:
                    if training["profiles"].get(job["name"]) != job["profile"]:
                        raise ValueError("training path mismatch")
                    job["priors"] = first_film(training["runs"], job)
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            rows = list(pool.map(scenario, jobs))
    if args.sweep:
        labels = list(map(str, clients.milestones(args.played))) if args.played else ["end"]
        summaries = list(regret(rows, ["start", *labels]))
        for row in summaries:
            print(row["name"], row["cause"], row["build"], row["checkpoint"],
                  "blocks", row["blocks"], "best", row["fixed"], "regret_s", row["regret_s"])
    else:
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
        "requests": "sweep" if args.sweep else args.requests,
        "video": video,
        "cache_mib": args.cache_mib,
        "grant_mib": args.grant_mib,
        "preroll": args.preroll,
        "single_prior": args.single_prior,
        "learned": bool(training),
        "bitrate_kbps": (args.video_mbps * 1000 if video else
                         args.bitrate if args.spool else fixture.BYTE_RATE * 8 / 1000),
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
