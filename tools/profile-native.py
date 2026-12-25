#!/usr/bin/env python3
"""Measure real route transitions on Linux's private native graphics display.

Run through nix develop .#native. Never attaches to a running app, copies an
account profile, or uses the host compositor. No raw application logs are saved.
"""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import json
import math
import os
from pathlib import Path
import signal
import sqlite3
import statistics
import struct
import subprocess
import sys
import tempfile
from threading import Thread
import time
from urllib.parse import parse_qs, urlsplit
import zlib

ROOT = Path(__file__).resolve().parents[1]
GRAPHICS_ENV = ("SPOOL_TEST_DRI_DIR", "SPOOL_TEST_VULKAN_ICD",
                "SPOOL_TEST_DRIVER_LIB_DIR", "SPOOL_TEST_EGL_VENDOR")
SPEC = importlib.util.spec_from_file_location("render_report", ROOT / "tools/compare-render-benchmark.py")
REPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(REPORT)


class Cancelled(Exception):
    pass


def cancel(signum, _frame):
    raise Cancelled(signum)


def write_json(path: Path, value: dict) -> None:
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    temporary.replace(path)


def make_png(width: int, height: int, seed: int) -> bytes:
    """Deterministic solid-banded RGB PNG using stdlib only."""
    c0 = bytes(((45 + seed * 37) % 210, (70 + seed * 59) % 200, (95 + seed * 83) % 200))
    c1 = bytes(((c0[0] + 55) % 256, (c0[1] + 40) % 256, (c0[2] + 65) % 256))
    rows = b"".join(b"\x00" + (c0 if ((y // 24) + seed) & 1 == 0 else c1) * width for y in range(height))
    chunk = lambda tag, data: struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))


def _bench_item(item_id: str, name: str, item_type: str, idx: int, series: str = "") -> dict:
    watched = idx % 3 == 0
    progress = 0 if watched or idx % 3 == 2 else (25 + (idx * 17) % 60) * 600_000_000
    item = {
        "Id": item_id, "Name": name, "SortName": name, "Type": item_type,
        "MediaType": "Video", "IsFolder": item_type == "Series", "LocationType": "FileSystem",
        "RunTimeTicks": 60_000_000_000, "ProductionYear": 2000 + (idx % 26),
        "ImageTags": {"Primary": f"p-{item_id}", "Thumb": f"t-{item_id}"}, "BackdropImageTags": [f"b-{item_id}"],
        "UserData": {"Played": watched, "PlaybackPositionTicks": progress},
    }
    if series:
        item.update({"SeriesId": f"s-{idx % 12:02d}", "SeriesName": series, "ParentIndexNumber": 1, "IndexNumber": idx + 1})
    return item


@contextmanager
def cards_fixture_servers():
    """Run two loopback Jellyfin fixtures for multi-source badges, posters, ticks, progress and search."""
    posters = [make_png(240, 360, i) for i in range(8)]
    thumbs = [make_png(320, 180, i + 8) for i in range(4)]

    def start(sid: str, name: str, movies: list[dict], shows: list[dict], resume: list[dict], next_up: list[dict], libs: list[dict]):
        by_parent = {libs[0]["Id"]: movies} | ({libs[1]["Id"]: shows} if len(libs) > 1 else {})
        search_pool = movies[:20] + shows[:12] + next_up[:12]
        by_id = {it["Id"]: it for it in movies + shows + resume + next_up}
        static = {
            "/System/Info/Public": {"Id": sid, "ServerName": name, "Version": "10.10.0"},
            "/UserViews": {"Items": libs, "TotalRecordCount": len(libs)},
            "/UserItems/Resume": {"Items": resume, "TotalRecordCount": len(resume)},
            "/Shows/NextUp": {"Items": next_up, "TotalRecordCount": len(next_up)},
            "/Items/Filters": {"Genres": [], "Years": []},
            "/LiveTv/Channels": {"Items": [], "TotalRecordCount": 0, "StartIndex": 0},
            "/System/Endpoint": {"IsLocal": True, "IsInNetwork": True},
        }

        class Handler(BaseHTTPRequestHandler):
            log_message = lambda self, *_a: None

            def reply(self, status: int, payload: bytes, ctype: str = "application/json") -> None:
                try:
                    self.send_response(status)
                    self.send_header("Content-Type", ctype)
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    if self.command != "HEAD":
                        self.wfile.write(payload)
                except (BrokenPipeError, ConnectionResetError):
                    pass

            def do_POST(self):
                if n := int(self.headers.get("Content-Length", "0")):
                    self.rfile.read(n)
                self.reply(200, b"{}")

            def do_GET(self):
                parts = urlsplit(self.path)
                path, qs = parts.path, parse_qs(parts.query)
                if path in static:
                    return self.reply(200, json.dumps(static[path]).encode())
                if path.startswith("/Users/"):
                    return self.reply(200, b'{"Id":"bench-user","Name":"Bench","Policy":{"EnableMediaPlayback":true,"EnableUserPreferenceAccess":true}}')
                if path == "/Items/Latest":
                    return self.reply(200, json.dumps(by_parent.get(qs.get("ParentId", [libs[0]["Id"]])[0], movies)[:16]).encode())
                if path == "/Items":
                    if "SearchTerm" in qs:
                        wanted = set(qs.get("IncludeItemTypes", [""])[0].split(",")) - {""}
                        matched = [it for it in search_pool if not wanted or it["Type"] in wanted]
                        return self.reply(200, json.dumps({"Items": matched, "TotalRecordCount": len(matched), "StartIndex": 0}).encode())
                    pool = ([by_id[i] for i in qs["Ids"][0].split(",") if i in by_id] if "Ids" in qs
                            else by_parent.get(qs.get("ParentId", [""])[0], movies))
                    s = max(0, int(qs.get("StartIndex", ["0"])[0]))
                    lim = max(0, int(qs.get("Limit", [str(len(pool))])[0]))
                    return self.reply(200, json.dumps({"Items": pool[s:s + lim], "TotalRecordCount": len(pool), "StartIndex": s}).encode())
                if "/Images/" in path:
                    segs = path.strip("/").split("/")
                    iid, kind = (segs[1] if len(segs) > 2 else "0"), (segs[3] if len(segs) > 3 else "Primary")
                    idx = sum(ord(ch) for ch in iid)
                    img = thumbs[idx % len(thumbs)] if kind in ("Thumb", "Backdrop") or iid.startswith(("e-", "lib-")) else posters[idx % len(posters)]
                    return self.reply(200, img, "image/png")
                return self.reply(404, b"{}")

            do_HEAD = do_GET

        srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        srv.daemon_threads = True
        th = Thread(target=srv.serve_forever, daemon=True)
        th.start()
        return srv, th, f"http://127.0.0.1:{srv.server_port}"

    a_movies = [_bench_item(f"m-{i:03d}", f"Bench Film {i:03d}", "Movie", i) for i in range(360)]
    a_shows = [_bench_item(f"s-{i:02d}", f"Bench Series {i:02d}", "Series", i) for i in range(24)]
    a_resume = [_bench_item(f"m-{i:03d}", f"Bench Film {i:03d}", "Movie", 1 + i * 3) for i in range(12)]
    a_next = [_bench_item(f"e-{i:02d}", f"Bench Episode {i + 1:02d}", "Episode", i, f"Bench Series {i:02d}") for i in range(12)]
    a_libs = [{"Id": "lib-movies", "Name": "Movies", "CollectionType": "movies", "ImageTags": {"Primary": "lib-movies"}},
              {"Id": "lib-shows", "Name": "Shows", "CollectionType": "tvshows", "ImageTags": {"Primary": "lib-shows"}}]
    b_movies = [_bench_item(f"b-{i:02d}", f"Bench Doc {i:02d}", "Movie", i) for i in range(16)]
    b_libs = [{"Id": "lib-docs", "Name": "Docs", "CollectionType": "movies", "ImageTags": {"Primary": "lib-docs"}}]
    servers = [
        ("11111111-1111-4111-8111-111111111111", "bench-alpha", "Bench Alpha", *start("bench-alpha", "Bench Alpha", a_movies, a_shows, a_resume, a_next, a_libs)),
        ("22222222-2222-4222-8222-222222222222", "bench-beta", "Bench Beta", *start("bench-beta", "Bench Beta", b_movies, [], [], [], b_libs)),
    ]
    try:
        yield [(aid, sid, sname, origin) for aid, sid, sname, _s, _t, origin in servers]
    finally:
        for _aid, _sid, _sname, srv, th, _origin in servers:
            srv.shutdown()
            srv.server_close()
            th.join(timeout=5)


def seed_cards_profile(data_dir: Path, cred_dir: Path, servers: list[tuple[str, str, str, str]]) -> None:
    data_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
    cred_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
    accounts = []
    for i, (aid, sid, sname, origin) in enumerate(servers):
        accounts.append({"id": aid, "module": "spool.jellyfin", "key": f"bench-user@{sid}", "group": sid,
                         "label": "Bench", "detail": sname, "enabled": True, "origins": [origin],
                         "lastUsed": 1700000000000 + i, "activationFamily": "", "activationIdentity": ""})
        cred = cred_dir / hashlib.sha256(aid.encode()).hexdigest()
        cred.write_text(json.dumps({"server": origin, "token": f"bench-token-{sid}", "userId": "bench-user",
                                    "serverId": sid, "serverName": sname, "userName": "Bench"}), encoding="utf-8")
        cred.chmod(0o600)
    env_json = json.dumps({"format": 2, "accounts": accounts, "activationOptions": {}, "startup": {},
                           "networkProfiles": {}, "networkEndpoints": {}, "lanApproved": ["spool.jellyfin"]})
    with sqlite3.connect(data_dir / "state.sqlite") as conn:
        conn.executescript(
            "CREATE TABLE kv (key TEXT PRIMARY KEY, value TEXT NOT NULL);"
            "CREATE TABLE profiles (profile_id TEXT PRIMARY KEY, server_id TEXT NOT NULL, server_name TEXT NOT NULL,"
            " server_url TEXT NOT NULL, user_id TEXT NOT NULL, user_name TEXT NOT NULL, avatar_tag TEXT NOT NULL,"
            " last_used_at INTEGER NOT NULL, created_at INTEGER NOT NULL, needs_authentication INTEGER NOT NULL);"
            "CREATE INDEX profiles_usage ON profiles(last_used_at DESC, created_at ASC);"
            "CREATE TABLE series_track_preferences (account_id TEXT NOT NULL, series_id TEXT NOT NULL,"
            " kind TEXT NOT NULL, track_key TEXT NOT NULL, occurrence INTEGER NOT NULL, forced INTEGER NOT NULL,"
            " PRIMARY KEY(account_id, series_id, kind)); PRAGMA user_version = 3;"
        )
        conn.executemany("INSERT INTO kv VALUES (?, ?)", [("state/accountSaved", "1"), ("providers/accounts/2", env_json)])


def check_load(max_load: float, read_load=None) -> None:
    if max_load <= 0:
        return
    load = (read_load or (lambda: os.getloadavg()[0]))()
    if load >= max_load:
        raise ValueError(f"too busy, load {load:.2f} (limit {max_load:g})")


def summarise_run(name: str, mode: str, report: dict, cards: bool, side: str | None = None) -> dict:
    routes = REPORT.summarise(report)
    entry = {
        "report": name, "mode": mode,
        "overallMs": sum(route["wallMs"] for route in routes.values()),
        "overallCpuMs": sum(route["guiCpuMs"] for route in routes.values()),
        "routes": routes,
        "idleMedianMs": statistics.median(report["idleGapsMs"]),
        "idleMaxMs": max(report["idleGapsMs"]),
        "environment": {key: report.get(key) for key in REPORT.COMPARISON_KEYS},
    }
    if side:
        entry["side"] = side
    if cards:
        for route in routes:
            rs = [s for s in report["samples"] if s["routeTo"] == route]
            routes[route]["fullDrawMs"] = statistics.median(s["fullDrawMs"] for s in rs)
            routes[route]["delegatesTotal"] = statistics.median(s.get("delegatesTotal", 0) for s in rs)
        entry["overallFullDrawMs"] = sum(r["fullDrawMs"] for r in routes.values())
        entry["rowWalk"] = {k: v for k, v in report["rowWalk"].items() if k != "frameSamples"}
    return entry


def summarise_pairs(pairs: list[tuple[dict, dict]], cards: bool) -> dict:
    metrics = [("overallMs", lambda r: r["overallMs"]), ("overallCpuMs", lambda r: r["overallCpuMs"])]
    if cards:
        metrics += [
            ("overallFullDrawMs", lambda r: r["overallFullDrawMs"]),
            ("rowMedMs", lambda r: r["rowWalk"]["medianFrameMs"]),
            ("rowP95Ms", lambda r: r["rowWalk"]["p95FrameMs"]),
            ("rowActMedMs", lambda r: r["rowWalk"]["medianActiveMs"]),
            ("framesOver16_7ms", lambda r: r["rowWalk"]["framesOver16_7ms"]),
            ("rowDelegatesCreated", lambda r: r["rowWalk"]["delegatesCreated"]),
        ]
    out = {"count": len(pairs), "metrics": {}}
    for key, get in metrics:
        a_vals = [float(get(a)) for a, _ in pairs]
        b_vals = [float(get(b)) for _, b in pairs]
        deltas = [b - a for a, b in zip(a_vals, b_vals)]
        pcts = [((b / a) - 1.0) * 100.0 for a, b in zip(a_vals, b_vals) if a > 0]
        entry = {
            "medianA": statistics.median(a_vals), "medianB": statistics.median(b_vals),
            "medianDelta": statistics.median(deltas),
            "minDelta": min(deltas), "maxDelta": max(deltas),
        }
        if pcts:
            entry.update({
                "medianDeltaPct": statistics.median(pcts),
                "minDeltaPct": min(pcts), "maxDeltaPct": max(pcts),
            })
        out["metrics"][key] = entry
    return out


def validate_cards_report(report: dict, cold: bool, scroll_rows: int) -> None:
    if not {"home", "libraryGrid", "search"}.issubset({s["routeTo"] for s in report["samples"]}):
        raise ValueError("cards benchmark did not measure home, libraryGrid and search")
    if any(isinstance(s.get("fullDrawMs"), bool) or not isinstance(s.get("fullDrawMs"), (int, float))
           or not math.isfinite(s["fullDrawMs"]) or s["fullDrawMs"] <= 0 for s in report["samples"]):
        raise ValueError("cards sample missing valid fullDrawMs")
    if cold and any(not any(isinstance(s.get("delegatesTotal"), int) and s["delegatesTotal"] > 0
                            for s in report["samples"] if s["routeTo"] == r)
                    for r in ("home", "libraryGrid", "search")):
        raise ValueError("cards eviction run created no card delegates on a required page")
    walk = report.get("rowWalk")
    if not isinstance(walk, dict) or walk.get("rows") != scroll_rows or walk.get("frames") != scroll_rows:
        raise ValueError(f"cards benchmark did not record {scroll_rows} row-walk frames")
    if any(isinstance(walk.get(k), bool) or not isinstance(walk.get(k), (int, float))
           or not math.isfinite(walk[k]) or walk[k] < 0
           for k in ("medianFrameMs", "p95FrameMs", "medianActiveMs", "p95ActiveMs")):
        raise ValueError("cards rowWalk missing valid frame timings")
    if any(isinstance(walk.get(k), bool) or not isinstance(walk.get(k), int) or walk[k] < 0
           for k in ("framesOver16_7ms", "delegatesCreated")):
        raise ValueError("cards rowWalk missing valid frame/delegate counts")


def stop_group(process: subprocess.Popen) -> None:
    # Kill the entire launcher/compositor/app group, even if the group leader
    # exited first. Only descendants of this invocation can be targeted.
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        try:
            os.killpg(process.pid, 0)
        except ProcessLookupError:
            break
        time.sleep(0.05)
    try:
        os.killpg(process.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    process.wait()


def measure(app: Path, output: Path, cold: bool, args,
            servers: list[tuple[str, str, str, str]] | None = None) -> dict:
    environment = os.environ.copy()
    for key in list(environment):
        if (key.startswith("SPOOL_") and key not in GRAPHICS_ENV) or key in (
            "QT_QPA_PLATFORM", "QT_QUICK_BACKEND", "QT_QPA_PLATFORMTHEME",
            "QV4_FORCE_INTERPRETER", "QSG_RHI_BACKEND",
        ):
            environment.pop(key)
    cards = args.workload == "cards"
    environment.update({
        "SPOOL_BENCH": "cards" if cards else "routes",
        "SPOOL_BENCH_OUT": str(output),
        "SPOOL_BENCH_COLD": "1" if cold else "0",
        "SPOOL_BENCH_ITERATIONS": str(args.iterations),
        "SPOOL_BENCH_WARMUP": str(args.warmup),
        "SPOOL_BENCH_TIMEOUT_MS": str(args.step_timeout_ms),
        "SPOOL_BENCH_SETTLE_MS": str(args.settle_ms),
        "SPOOL_BENCH_PUMP_MS": "8",
        "SPOOL_BENCH_DEVICE_LABEL": "native-private",
        "SPOOL_WINDOW_SIZE": "1920x1080",
        "SPOOL_TEST_DISPLAY_BACKEND": "weston",
        "QSG_RHI_BACKEND": "opengl",
        "QT_LOGGING_RULES": "*.debug=false",
    })
    if cards:
        environment.update({
            "SPOOL_BENCH_LIBRARY": "Movies",
            "SPOOL_BENCH_SCROLL_STEPS": str(args.scroll_rows),
            "NO_PROXY": "127.0.0.1,localhost",
            "no_proxy": "127.0.0.1,localhost",
        })
    # Both app and compositor keep all caches/state/diagnostics under this run's
    # temporary root, including on timeout. Do not retain potentially private
    # logs (even startup failures), environment dumps or account databases.
    with tempfile.TemporaryDirectory(prefix="sp-", dir="/tmp") as directory:
        environment["TMPDIR"] = directory
        if cards and servers:
            data_dir = Path(directory) / "d"
            cred_dir = Path(directory) / "c"
            seed_cards_profile(data_dir, cred_dir, servers)
            environment["SPOOL_DATA_HOME"] = str(data_dir)
            environment["SPOOL_CREDENTIAL_STORE_DIR"] = str(cred_dir)
        process = subprocess.Popen(
            ["bash", str(ROOT / "tools/launch-native-app.sh"), str(app)],
            env=environment, cwd=ROOT, stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True,
        )
        try:
            code = process.wait(timeout=args.timeout)
            if code != 0:
                raise ValueError(f"benchmark/isolated graphics launcher exited {code}; no valid run")
        except subprocess.TimeoutExpired:
            raise ValueError(f"benchmark exceeded {args.timeout:g}s deadline") from None
        finally:
            # A second Ctrl-C must not interrupt teardown and orphan the app.
            signal.signal(signal.SIGINT, signal.SIG_IGN)
            signal.signal(signal.SIGTERM, signal.SIG_IGN)
            try:
                stop_group(process)
            finally:
                signal.signal(signal.SIGINT, cancel)
                signal.signal(signal.SIGTERM, cancel)
    if not output.is_file():
        raise ValueError("app exited without writing its benchmark report")
    report = REPORT.load(output)
    REPORT.validate_report(report)
    if (report.get("schemaVersion") != 2 or report.get("complete") is not True
            or report.get("iterations") != args.iterations
            or report.get("warmupPasses") != args.warmup
            or report.get("cold") != cold or report.get("qpaPlatform") != "wayland"
            or report.get("measurementScope") != "route-transition"):
        raise ValueError("app report does not describe the requested native route measurement")
    script = report.get("script")
    if not isinstance(script, list) or not script or any(not isinstance(route, str) for route in script):
        raise ValueError("app report has no benchmark script")
    # The warmup ends on the final route, so repeated identical routes are
    # deliberately skipped by the real benchmark. Require every other step in
    # every measured pass; a partial walk must never look like a faster walk.
    previous = script[-1]
    steps = []
    for step, route in enumerate(script):
        if route != previous:
            steps.append(step)
        previous = route
    expected = {(run, step) for run in range(args.iterations) for step in steps}
    observed = [(sample.get("pass"), sample.get("step")) for sample in report["samples"]]
    if len(observed) != len(expected) or set(observed) != expected:
        raise ValueError("benchmark did not measure every requested route step/pass exactly once")
    if any(sample["routeTo"] != script[sample["step"]] for sample in report["samples"]):
        raise ValueError("benchmark samples do not match their script steps")
    idle = report.get("idleGapsMs")
    if (not isinstance(idle, list) or len(idle) != len(observed)
            or any(isinstance(value, bool) or not isinstance(value, (int, float))
                   or not math.isfinite(value) or value < 0 for value in idle)):
        raise ValueError("benchmark did not record a valid idle noise floor beside every route sample")
    if cards:
        validate_cards_report(report, cold, args.scroll_rows)
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, default=ROOT / "build/linux-release/install/bin/spool")
    parser.add_argument("--compare-app", type=Path, help="second executable to run in alternating A/B pairs")
    parser.add_argument("--output", type=Path, required=True, help="new artifact directory; must not already exist")
    parser.add_argument("--workload", choices=("empty", "cards"), default="empty",
                        help="empty-profile routes, or populated Home/Library/Search with cards and 30-row walk")
    parser.add_argument("--mode", choices=("warm", "eviction", "both"), default="both")
    parser.add_argument("--repeats", type=int, default=3, help="fresh app/display runs per mode (or A/B pairs)")
    parser.add_argument("--iterations", type=int, default=4, help="measured walks per app process")
    parser.add_argument("--warmup", type=int, default=1, help="unmeasured walks (at least one)")
    parser.add_argument("--scroll-rows", type=int, default=30, help="rows walked in cards mode")
    parser.add_argument("--max-load", type=float, default=12.0,
                        help="abort immediately if 1-min load >= limit (0 disables)")
    parser.add_argument("--timeout", type=float, default=120, help="total seconds per run including display startup")
    parser.add_argument("--step-timeout-ms", type=int, default=8000)
    parser.add_argument("--settle-ms", type=int, default=120)
    args = parser.parse_args()
    if sys.platform != "linux":
        parser.error("this driver requires Linux's private graphics session; it never uses the host desktop")
    if (min(args.repeats, args.iterations, args.warmup, args.scroll_rows, args.step_timeout_ms, args.settle_ms) < 1
            or not math.isfinite(args.timeout) or args.timeout <= 0
            or not math.isfinite(args.max_load) or args.max_load < 0):
        parser.error("counts/timings must be positive and finite")
    app = args.app.resolve()
    if not app.is_file() or not os.access(app, os.X_OK):
        parser.error("--app must name an existing executable; build the native release first")
    compare_app = args.compare_app.resolve() if args.compare_app else None
    if compare_app is not None and (not compare_app.is_file() or not os.access(compare_app, os.X_OK)):
        parser.error("--compare-app must name an existing executable")
    if any(not os.environ.get(key) for key in GRAPHICS_ENV):
        parser.error("missing pinned graphics environment; run through nix develop .#native -c python3")
    output = args.output.resolve()
    os.umask(0o077)
    try:
        output.mkdir(parents=True, exist_ok=False, mode=0o700)
    except OSError:
        parser.error("--output must be a writable new directory (existing artifacts are never overwritten)")
    signal.signal(signal.SIGTERM, cancel)
    signal.signal(signal.SIGINT, cancel)
    cards = args.workload == "cards"
    summary = {
        "schemaVersion": 1, "complete": False,
        "scope": "isolated-cards-profile-routes-and-row-walk" if cards else "isolated-empty-profile-route-transitions",
        "rendering": {
            "display": "private-weston-x11", "apiSelection": "opengl",
            "driverSelection": "Mesa llvmpipe", "softwareRendering": True,
        },
        "appSha256": None,
        "configuration": {key: getattr(args, key) for key in (
            "workload", "mode", "repeats", "iterations", "warmup", "scroll_rows",
            "max_load", "timeout", "step_timeout_ms", "settle_ms")},
        "runs": [], "modes": {},
    }
    if compare_app is not None:
        summary["compareAppSha256"] = None
        summary["pairs"] = {}
    write_json(output / "summary.json", summary)
    try:
        check_load(args.max_load)
        with app.open("rb") as handle:
            summary["appSha256"] = hashlib.file_digest(handle, "sha256").hexdigest()
        if compare_app is not None:
            with compare_app.open("rb") as handle:
                summary["compareAppSha256"] = hashlib.file_digest(handle, "sha256").hexdigest()
        modes = ("warm", "eviction") if args.mode == "both" else (args.mode,)
        with (cards_fixture_servers() if cards else contextmanager(lambda: (yield None))()) as servers:
            for mode in modes:
                reference = None
                mode_pairs: list[tuple[dict, dict]] = []
                for repeat in range(1, args.repeats + 1):
                    check_load(args.max_load)
                    if compare_app is None:
                        name = f"{mode}-{repeat:02d}.json"
                        report = measure(app, output / name, mode == "eviction", args, servers)
                        if reference is not None and not REPORT.comparable(report, reference):
                            raise ValueError("rendering environment changed between repeats; refusing to aggregate")
                        reference = report
                        summary["runs"].append(summarise_run(name, mode, report, cards))
                    else:
                        order = (("a", app), ("b", compare_app)) if repeat % 2 == 1 else (("b", compare_app), ("a", app))
                        pair_reports: dict[str, dict] = {}
                        pair_entries: dict[str, dict] = {}
                        for side, binary in order:
                            name = f"{mode}-{side}-{repeat:02d}.json"
                            rep = measure(binary, output / name, mode == "eviction", args, servers)
                            if reference is not None and not REPORT.comparable(rep, reference):
                                raise ValueError("rendering environment changed between paired runs; refusing to aggregate")
                            reference = rep
                            pair_reports[side] = rep
                            entry = summarise_run(name, mode, rep, cards, side=side)
                            entry["pair"] = repeat
                            pair_entries[side] = entry
                            summary["runs"].append(entry)
                        mode_pairs.append((pair_entries["a"], pair_entries["b"]))
                    write_json(output / "summary.json", summary)
                runs = [run for run in summary["runs"] if run["mode"] == mode and run.get("side", "a") == "a"]
                totals = [run["overallMs"] for run in runs]
                mode_entry = {
                    "medianOverallMs": statistics.median(totals),
                    "medianCpuMs": statistics.median(r["overallCpuMs"] for r in runs),
                    "minOverallMs": min(totals), "maxOverallMs": max(totals),
                }
                if cards:
                    mode_entry.update({
                        "medianFullDrawMs": statistics.median(r["overallFullDrawMs"] for r in runs),
                        "medianRowFrameMs": statistics.median(r["rowWalk"]["medianFrameMs"] for r in runs),
                        "medianRowP95Ms": statistics.median(r["rowWalk"]["p95FrameMs"] for r in runs),
                        "medianFramesOver16_7ms": statistics.median(r["rowWalk"]["framesOver16_7ms"] for r in runs),
                        "medianRowDelegatesCreated": statistics.median(r["rowWalk"]["delegatesCreated"] for r in runs),
                    })
                summary["modes"][mode] = mode_entry
                if compare_app is not None:
                    summary["pairs"][mode] = summarise_pairs(mode_pairs, cards)
        summary["complete"] = True
        lines = [f"# Native {'cards' if cards else 'route'} profile{' (paired A/B)' if compare_app else ''}", "",
                 "Fresh profiles on private Weston/Mesa llvmpipe, not hardware/display pacing.",
                 "Overall = sum of per-route median wall times within each app run.",
                 "Eviction requests app memory-pressure eviction, not a cold OS/disk cache.", ""]
        if compare_app is not None:
            for mode, pair_summary in summary["pairs"].items():
                lines += [f"## Paired {mode} ({pair_summary['count']} alternating pairs)", "",
                          "| metric | median A | median B | median pair delta | range |", "|---|---:|---:|---:|---:|"]
                for key, stat in pair_summary["metrics"].items():
                    delta = f"{stat['medianDeltaPct']:+.1f}%" if "medianDeltaPct" in stat else f"{stat['medianDelta']:+.2f}"
                    span = (f"{stat['minDeltaPct']:+.1f}%..{stat['maxDeltaPct']:+.1f}%" if "minDeltaPct" in stat
                            else f"{stat['minDelta']:+.2f}..{stat['maxDelta']:+.2f}")
                    lines.append(f"| {key} | {stat['medianA']:.2f} | {stat['medianB']:.2f} | {delta} | {span} |")
                lines.append("")
        elif cards:
            lines += ["| mode | runs | median cpu | median full draw | row median | row p95 | >16.7 ms | delegates |",
                      "|---|---:|---:|---:|---:|---:|---:|---:|"]
            for mode, totals in summary["modes"].items():
                lines.append(
                    f"| {mode} | {args.repeats} | {totals['medianCpuMs']:.2f} ms | {totals['medianFullDrawMs']:.2f} ms | "
                    f"{totals['medianRowFrameMs']:.2f} ms | {totals['medianRowP95Ms']:.2f} ms | "
                    f"{totals['medianFramesOver16_7ms']:.1f} | {totals['medianRowDelegatesCreated']:.0f} |"
                )
        else:
            lines += ["| mode | runs | median overall | min | max |", "|---|---:|---:|---:|---:|"]
            for mode, totals in summary["modes"].items():
                lines.append(f"| {mode} | {args.repeats} | {totals['medianOverallMs']:.2f} ms | "
                             f"{totals['minOverallMs']:.2f} ms | {totals['maxOverallMs']:.2f} ms |")
        lines += ["", "Per-route timings, swap callbacks and idle timer noise are in summary.json."]
        (output / "summary.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
        print("\n".join(lines))
        return 0
    except Cancelled as error:
        summary["complete"] = False
        summary["failure"] = "cancelled"
        print("native profile: cancelled; owned child processes stopped", file=sys.stderr)
        return 128 + error.args[0]
    except (OSError, ValueError, TypeError) as error:
        summary["complete"] = False
        summary["failure"] = str(error)
        print(f"native profile: {error}", file=sys.stderr)
        return 1
    finally:
        write_json(output / "summary.json", summary)


if __name__ == "__main__":
    sys.exit(main())
