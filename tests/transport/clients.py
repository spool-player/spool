"""Two playback clients with a common timed observation loop."""

import contextlib
import ctypes
import importlib.util
import json
import os
import re
import resource
import signal
import socket
import struct
import subprocess
import threading
import time
from pathlib import Path

from fixture import BYTE_RATE, DURATION, PORT, TLS_PORT
from high_bitrate import MODES
from netpath import PROBE, SERVER, receiver, start_clock, wait_for

METRICS = (
    "received-bytes",
    "consumer-delivered-bytes",
    "capacity-bytes-per-second",
    "selected-requests",
    "active-requests",
    "physical-connections",
    "open-sockets",
    "sockets-opened",
    "retry-attempts",
    "competing-requests",
    "failed-requests",
    "ring-wait-seconds",
    "playback-buffer-seconds",
    "ttfb-ms",
    "head-of-line-seconds",
    "started-requests",
    "retained-bytes",
    "allocated-raw-bytes",
    "committed-joint-extra-grant-bytes",
    "reserved-manual-socket-bytes",
    "curl-thread-cpu-seconds",
    "ordered-available-bytes",
    "reorder-bytes",
    "range-bytes",
)
ORIGIN = f"http://{SERVER}:{PORT}"


def playback_samples(metrics):
    """The next file receives only primary-origin playback facts, never a diagnostic object."""
    if not metrics.get("primary-origin-match"):
        return []
    fields = ("requests", "http-version", "range-bytes", "ordered-bytes-per-second", "ttfb-ms",
              "updated-at-ms", "source", "samples", "demand-bps", "winner")
    return [{key: row[key] for key in fields if type(row.get(key)) in (int, float)}
            for row in metrics.get("transport-samples", []) if row.get("source") == 2]


class Property(ctypes.Structure):
    _fields_ = [("name", ctypes.c_char_p), ("format", ctypes.c_int), ("data", ctypes.c_void_p)]


def video_options(job, constrained):
    # The app's PC and webOS profiles, with a null output for the bench.
    grant = job.get("grant_mib")
    if grant is None:
        grant = 32 if constrained else 64
    if job.get("cache_mib"):
        forward = job["cache_mib"] << 20
        back = forward // 2
    else:
        # Share the default PC or small TV budget as allocateStreamingMemory
        # does with a 32 MiB forward floor and half as much history.
        packets = ((192 if constrained else 1536) - grant) << 20
        back = packets // 3
        forward = packets - back
    return grant, {
        "vid": "auto",
        "vo": "null",
        "vd-lavc-threads": "2",
        "demuxer-max-bytes": str(forward),
        "demuxer-max-back-bytes": str(back),
        "demuxer-lavf-probesize": "1048576",
        "demuxer-lavf-analyzeduration": "1",
        "demuxer-mkv-subtitle-preroll": "yes",
        "demuxer-mkv-subtitle-preroll-secs": "5",
        "cache-pause": "no" if constrained else "yes",
        "network-timeout": "15",
        "curl-explore": "yes",
        "curl-parallel-requests": str(job.get("maximum", 16)),
        "curl-fixed-requests": str(job["requests"]),
        "curl-buffer-size": str((4 if constrained else 8) << 20),
        "curl-read-size": str((128 if constrained else 256) << 10),
    }


class Library:
    def __init__(self, job):
        spec = importlib.util.spec_from_file_location("curl_transport", job["helper"])
        helper = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(helper)
        options = {
            "ao-null-untimed": "no",
            "http-proxy": "",
            "demuxer-lavf-probesize": "64KiB",
            "demuxer-lavf-analyzeduration": "0.1",
            "curl-max-request-size": str(job.get("range_cap", 4 << 20)),
            "curl-buffer-size": str(4 << 20),
            "demuxer-max-bytes": str(2 << 20),
            "demuxer-readahead-secs": "1",
            "speed": "0.25" if job["cause"] == "reader" else "1",
        }
        self.video = job.get("video")
        self.helper = helper
        self.position = self.picture_at = self.last_pause = None
        self.paused = self.failed = self.restarted = self.frame = False
        self.sought = True
        self.pending = set()
        self.next_metrics = 0
        self.metrics = {}
        self.origin = ORIGIN
        self.protocols = set()
        mode = job.get("mode", "auto")
        if job.get("tls"):
            self.origin = f"https://{SERVER}:{TLS_PORT}"
            options.update({"tls-ca-file": str(Path("cert.pem").resolve()), "tls-verify": "yes",
                            "curl-http-mode": mode})
        constrained = job["cause"] == "limited-cpu"
        if self.video:
            grant, profile = video_options(job, constrained)
            options.update(profile)
            if job.get("preroll"):
                options["hr-seek-demuxer-offset"] = str(job["preroll"])
            if constrained:
                options["curl-max-request-size"] = str(min(1 << 20, int(options["curl-max-request-size"])))
        else:
            options.update({"cache-pause-initial": "yes", "cache-pause-wait": "0.5"})
        self.player = helper.Player(job["library"], **options)
        player = self.player
        args = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_char_p, ctypes.c_int]
        player.lib.mpv_observe_property.argtypes = player.lib.mpv_get_property_async.argtypes = args
        player.lib.mpv_set_property_async.argtypes = [*args, ctypes.c_void_p]
        for name in (b"time-pos", b"paused-for-cache"):
            player.check(player.lib.mpv_observe_property(player.handle, 0, name, 6), "observe")
        self.version = self.player.get("mpv-version")
        priors = job.get("priors", [])
        if job.get("single_prior") and not job["requests"]:
            # Seed only the decision. Playback can still change the count and range.
            priors = [{"requests": 1, "http-version": 20, "range-bytes": 64 << 10,
                       "winner": 1, "demand-bps": self.video["bitrate"],
                       "ordered-bytes-per-second": 8 << 20, "ttfb-ms": 7.0,
                       "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 1}]
        self.player.configure(
            1,
            max_requests=job.get("maximum", 16 if self.video else 4),
            explore=bool(self.video),
            fixed_requests=job["requests"],
            http_mode=MODES[mode][0] if mode in MODES else 0,
            direct_file=True,
            source_size_bytes=self.video["size"] if self.video else BYTE_RATE * DURATION + 44,
            source_duration_seconds=self.video["duration"] if self.video else DURATION,
            source_bitrate=self.video["bitrate"] if self.video else BYTE_RATE * 8,
            primary_origin=self.origin,
            transport_samples=[p for p in priors if p.get("winner")][:64],
        )
        if self.video:
            result = self.player.transport_control({
                "format": 2, "op": 1, "playback-epoch": 1, "background-network": False,
                "joint-extra-grant-bytes": grant << 20,
            })
            self.player.check(result, "memory grant")

    def load(self):
        self.player.command_async(1, "loadfile", self.origin + ("/media.mp4" if self.video else "/media.wav"))

    def seek(self, target=60):
        self.sought = self.restarted = self.frame = False
        self.position = self.picture_at = None
        self.player.command_async(1, "seek", str(target), "absolute+exact")

    def property_changed(self, name, value):
        if name == b"time-pos":
            self.position = value
        elif name == b"video-frame-info":
            self.frame = value is not None
        elif name == b"paused-for-cache" and self.paused != bool(value):
            self.paused = bool(value)
            if self.paused and self.video:
                # PlayerController gathers more after a second stop within two minutes.
                now = time.monotonic()
                again = self.last_pause is not None and now - self.last_pause < 120
                self.last_pause = now
                wait = ctypes.c_char_p(b"4" if again else b"1")
                p = self.player
                p.check(p.lib.mpv_set_property_async(p.handle, 1, b"cache-pause-wait", 1,
                                                     ctypes.byref(wait)), "cache pause")
        elif name == b"curl-transport-metrics":
            self.metrics = value or {}
            for stream in self.metrics.get("streams", []):
                if protocol := stream.get("effective-http-version"):
                    self.protocols.add(protocol)

    def handle(self, event):
        if event.id == 20:  # MPV_EVENT_SEEK
            self.sought = True
            self.restarted = self.frame = False
            self.position = self.picture_at = None
        elif event.id == 21 and self.sought:  # MPV_EVENT_PLAYBACK_RESTART
            self.restarted = True
            if self.picture_at is None:
                self.picture_at = time.monotonic()
        elif event.id == 7 or (event.id in (4, 5) and event.error < 0):
            self.failed = True
        elif event.id in (3, 22):  # GET_PROPERTY_REPLY or PROPERTY_CHANGE
            self.pending.discard(event.userdata)
            if event.error < 0:
                return
            prop = ctypes.cast(event.data, ctypes.POINTER(Property)).contents
            value = None
            if prop.format == 6:
                node = ctypes.cast(prop.data, ctypes.POINTER(self.helper.Node)).contents
                value = self.helper.decode(node)
            self.property_changed(prop.name, value)

    def ask(self, ident, name):
        if ident not in self.pending:
            p = self.player
            p.check(p.lib.mpv_get_property_async(p.handle, ident, name, 6), "sample")
            self.pending.add(ident)

    def sample(self):
        # Synchronous property reads can each wait a frame. Drain notifications
        # together and never queue a second copy of a pending question.
        now = time.monotonic()
        quick = not self.restarted or (self.video and not self.frame)
        if now >= self.next_metrics:
            self.ask(2, b"curl-transport-metrics")
            self.next_metrics = now + (.005 if quick else .1)
        if self.video and self.restarted and not self.frame:
            self.ask(3, b"video-frame-info")
        wait = .005 if quick else .025
        p = self.player
        while (event := p.lib.mpv_wait_event(p.handle, wait).contents).id:
            self.handle(event)
            wait = 0
        ready = self.restarted and (not self.video or self.frame)
        return self.position if ready else None, self.paused, self.failed, self.metrics

    def close(self):
        self.player.close()


class App:
    """Only the private instance created here may receive automation commands."""

    def __init__(self, job):
        self.url = ORIGIN + f"/{job['bitrate']}.mp4"
        self.response_seen = False
        self.screen = []
        home = Path.cwd() / "home"
        home.mkdir(mode=0o700)
        env = {
            k: v
            for k, v in os.environ.items()
            if k
            in (
                "PATH",
                "LD_LIBRARY_PATH",
                "LANG",
                "FONTCONFIG_FILE",
                "SPOOL_TEST_DRI_DIR",
                "SPOOL_TEST_DRIVER_LIB_DIR",
                "SPOOL_TEST_EGL_VENDOR",
                "SPOOL_TEST_VULKAN_ICD",
            )
        }
        env.update(
            HOME=str(home),
            XDG_DATA_HOME=str(home / "data"),
            SPOOL_CREDENTIAL_STORE_DIR=str(home / "store"),
            TMPDIR=str(home),
            SPOOL_TEST_DISPLAY_BACKEND="xvfb",
            SPOOL_RENDER_API="opengl",
            LP_NUM_THREADS="2",
            NO_PROXY="*",
            DBUS_SESSION_BUS_ADDRESS="disabled:",
            PULSE_SERVER="unix:/nonexistent",
        )
        # The shell inherits the desktop's Qt paths, often of another Qt version.
        prefixes = os.environ.get("CMAKE_PREFIX_PATH", "").split(":")
        env["QML2_IMPORT_PATH"] = ":".join(f"{p}/lib/qt-6/qml" for p in prefixes if p)
        env["QT_PLUGIN_PATH"] = subprocess.check_output(
            ["qtpaths6", "-query", "QT_INSTALL_PLUGINS"], text=True
        ).strip()
        session = Path(__file__).resolve().parents[2] / "tools/test-gpu-session.sh"
        self.process = subprocess.Popen(
            [
                "bash",
                str(session),
                job["spool"],
                "--data-dir",
                str(home),
                "--instance",
                "fixture",
                "--automation-port",
                "0",
            ],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        descriptor = home / "runtime/spool-control/fixture.json"
        deadline = time.monotonic() + 15
        while not descriptor.exists():
            if self.process.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("offscreen startup failed")
            time.sleep(0.04)
        self.control = json.loads(descriptor.read_text())
        if self.control["pid"] <= 1 or self.control["transport"] != "tcp":
            raise RuntimeError("wrong app instance")
        while not self.command("status")["initialized"]:
            if time.monotonic() > deadline:
                raise RuntimeError("offscreen initialization failed")
            time.sleep(0.05)

    def command(self, action, **args):
        message = {"id": "sim", "command": action, "args": args, "token": self.control["token"]}
        with socket.create_connection(("127.0.0.1", self.control["port"]), timeout=3) as sock:
            sock.sendall(json.dumps(message).encode() + b"\n")
            response = json.loads(sock.makefile("rb").readline())
        if not response.get("ok"):
            raise RuntimeError("app rejected " + action)
        return response["result"]

    def load(self):
        self.command("play-url", url=self.url, muted=True)

    def seek(self):
        self.command("seek", seconds=60)

    def sample(self):
        time.sleep(0.08)
        if not self.response_seen:
            # Local URL playback can bypass the app's transport poller. Only
            # the synthetic media sockets live on this port in the client.
            info = subprocess.check_output(["ss", "-tinH", "state", "established", f"( dport = :{PORT} )"])
            self.response_seen = bool(re.search(rb"\bbytes_received:[1-9]", info))
        status = self.command("status")
        status["network"]["response-seen"] = self.response_seen
        state = status["playback"]
        position = state["sampledPosition"] if state["ready"] else None
        self.screen.append(
            {
                "s": time.monotonic(),
                "clock": state["position"],
                "waiting": state["buffering"],
                "sign": state["bufferingShown"],
                "seeking": position is None,
            }
        )
        return position, state["buffering"], state["failed"], status["network"]

    def close(self):
        with contextlib.suppress(ProcessLookupError):
            os.kill(self.control["pid"], signal.SIGTERM)
        try:
            self.process.wait(3)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()


def probes(sock, samples):
    while True:
        try:
            packet = sock.recv(2048)
        except TimeoutError:
            continue
        samples.append((time.monotonic(), struct.unpack("!d", packet)[0]))


def screen_fault(screen):
    """What a viewer would call wrong. The clock never goes back unless they
    seek, and a sign explains a picture that stands still, but not a hiccup."""
    since = last = None
    for look in screen:
        if look["seeking"]:
            since = last = None
            continue
        if last and look["clock"] < last["clock"] - 0.2:
            return "clock-went-back"
        last = look
        if not look["waiting"]:
            since = None
        elif since is None:
            since = look["s"]
        stood = 0 if since is None else look["s"] - since
        # The app's half second, give or take a poll on a busy PC.
        if look["sign"] and stood < 0.3 or not look["sign"] and stood > 1:
            return "wrong-sign"
    return None


def checkpoint(first, jumps, stalls, metrics, memory, sockets):
    """Cumulative viewer cost. A byte still in the ordered queue has not been wasted."""
    discarded = None
    counters = ("received-bytes", "consumer-delivered-bytes", "retained-bytes")
    if all(key in metrics for key in counters):
        fetched, consumed, retained = (metrics[k] for k in counters)
        discarded = max(0, fetched - consumed - retained)
    stopped = sum(length for _, length in stalls)
    cpu = metrics.get("curl-thread-cpu-seconds")
    requests = metrics.get("started-requests")
    # The direct fixture has only one quality. No conversion penalty is observable.
    waits = first + sum(jumps) + 2 * stopped
    penalty = (3 * len(stalls) + .01 * (discarded or 0) / (1 << 20) + .02 * max(0, cpu or 0)
               + .0001 * memory + .001 * sockets + .0002 * (requests or 0))
    return dict(loss_s=waits + penalty, loss_half_s=waits + .5 * penalty,
                loss_double_s=waits + 2 * penalty, first_s=first, jumps_s=list(jumps), stopped_s=stopped,
                stops=len(stalls), discarded_bytes=discarded, worker_cpu_s=cpu,
                reserved_mib_s=memory, extra_socket_s=sockets, requests=requests)


def milestones(played):
    return sorted({t for t in (60, 300, 1200, played) if t <= played})


def observe(client, job, start):
    first = progress_at = first_byte = first_picture = seeking = seek_ms = stall = seek_at = None
    stalls, samples = [], []
    latest = {}
    points, jumps = {}, []
    memory = sockets = previous = 0
    goal = job.get("played")
    sequential = job.get("cause") == "no-ranges"
    pending = milestones(goal) if goal else []
    played = last_pos = 0
    target = job.get("jump_target", 60)
    seeks = []
    samples_for_next = []
    failed = False
    video = isinstance(client, Library) and client.video
    waited = False
    client.load()
    while True:
        pos, blocked, failed, metrics = client.sample()
        elapsed = time.monotonic() - start
        latest.update({k: metrics[k] for k in METRICS if isinstance(metrics.get(k), (float, int))})
        if metrics.get("transport-samples"):
            samples_for_next = playback_samples(metrics)
        dt = elapsed - previous
        previous = elapsed
        raw = latest.get("allocated-raw-bytes", 0) + latest.get("reserved-manual-socket-bytes", 0)
        memory += dt * raw / (1 << 20)
        sockets += dt * max(0, latest.get("open-sockets", 0) - 1)
        if not samples or elapsed - samples[-1]["s"] >= 0.2:
            samples.append(dict(s=elapsed, position=pos, blocked=bool(blocked), **latest))
        if first_byte is None and (latest.get("received-bytes", 0) > 0 or metrics.get("response-seen")):
            first_byte = elapsed
        if failed:
            break
        if video and (first is None or seeking is not None) and blocked and client.picture_at is not None:
            waited = True
        if first is None and pos is not None and pos > 0 and not blocked:
            first = progress_at = elapsed
            if video and client.picture_at is not None:
                first_picture = (client.picture_at - start) * 1000
                if not waited:
                    first = client.picture_at - start
            points["start"] = checkpoint(first, jumps, stalls, latest, memory, sockets)
        if seeking is not None:
            if goal and "ordered-available-bytes" in metrics:
                seeks[-1]["progress"].append((elapsed, metrics["ordered-available-bytes"]))
            # The first picture can stand still at the requested time
            # while mpv pauses for more data. Charge that wait once.
            if pos is not None and (pos > target if video else pos >= target) and not blocked:
                seek_ms = (elapsed - seeking) * 1000
                jumped = elapsed - seeking
                if video and client.picture_at is not None:
                    jumped = client.picture_at - start - seeking
                if goal:
                    seeks[-1]["requests_at_restart"] = metrics.get("selected-requests")
                    if video:
                        seeks[-1]["picture_ms"] = jumped * 1000
                jumps.append(elapsed - seeking if waited else jumped)
                seeking = None
                last_pos = pos
        elif first is not None:
            if pos is not None:
                played += max(0, pos - last_pos)
                last_pos = pos
            if blocked and stall is None:
                stall = elapsed
            elif not blocked and stall is not None:
                stalls.append([stall, elapsed - stall])
                stall = None
            if pending and played >= pending[0] and not blocked:
                points[str(pending.pop(0))] = checkpoint(first, jumps, stalls, latest, memory, sockets)
                if not pending:
                    break
            if goal:
                # Keep every target beyond the previous demux cache. Seek on media time
                # so a slower configuration must play the same span as a faster one.
                if job.get("jump_at") is not None:
                    due = not seeks and played >= job["jump_at"]
                else:
                    jump_at = max(2, pending[0] - 30)
                    due = (not seeks or seeks[-1]["checkpoint"] != pending[0]) and played >= jump_at
            else:
                due = seek_ms is None and elapsed >= job["seconds"] * 0.45
            if due and not sequential:
                if stall is not None:
                    stalls.append([stall, elapsed - stall])
                    stall = None
                seeking = seek_at = elapsed
                waited = False
                if goal:
                    target = pending[0] + (len(seeks) + 1) * 300 if job.get("video") else 60
                    progress = []
                    if "ordered-available-bytes" in metrics:
                        progress.append((elapsed, metrics["ordered-available-bytes"]))
                    seeks.append(dict(at_s=elapsed, target=target, checkpoint=pending[0], progress=progress,
                                      decode_from=target - job.get("preroll", 0)))
                    client.seek(target)
                elif "jump_target" in job:
                    client.seek(target)
                else:
                    client.seek()
        if elapsed >= job["seconds"]:
            break
    if stall is not None:
        stalls.append([stall, elapsed - stall])
    status = (
        "playback-error"
        if failed
        else "no-start"
        if not first
        else "seek-timeout"
        if seeking is not None or (not sequential and not goal and seek_ms is None)
        else "playback-timeout"
        if pending
        else "ok"
    )
    fetched = latest.get("received-bytes")
    consumed = latest.get("consumer-delivered-bytes")
    if status == "ok":
        points["end"] = checkpoint(first, jumps, stalls, latest, memory, sockets)
    if not samples or samples[-1]["s"] < elapsed:
        samples.append(dict(s=elapsed, position=pos, blocked=bool(blocked), **latest))
    return {
        "status": status,
        "checkpoints": points,
        "playback_samples": samples_for_next,
        "seeks": seeks,
        "elapsed_s": elapsed,
        "first_byte_ms": first_byte * 1000 if first_byte else None,
        "first_picture_ms": first_picture,
        "first_progress_ms": progress_at * 1000 if progress_at else None,
        "seek_ms": seek_ms,
        "seek_at_s": seek_at,
        "stalls": stalls,
        "stall_count": len(stalls),
        "stall_s": sum(length for _, length in stalls),
        "fetched_bytes": fetched,
        "wasted_bytes": max(0, fetched - consumed) if None not in (fetched, consumed) else None,
        "samples": samples,
    }


def play(job):
    wait_for("ready")
    wait_for("listening")
    os.environ.update(NO_PROXY="*", no_proxy="*")
    if job["cause"] == "limited-cpu":
        os.sched_setaffinity(0, {min(os.sched_getaffinity(0))})
    measurements = []
    threading.Thread(target=probes, args=(receiver(PROBE), measurements), daemon=True).start()
    # Competing traffic only has to cross the link. Nobody needs to read it.
    sink = receiver(PROBE + 1)
    cpu = time.process_time()
    with contextlib.ExitStack() as scope:
        client = scope.enter_context(contextlib.closing(App(job) if job["spool"] else Library(job)))
        peer = None
        if job["cause"] == "second-player":
            peer = scope.enter_context(contextlib.closing(Library(dict(job, requests=0, mode="auto",
                                                                       range_cap=4 << 20))))
        start = start_clock()
        if peer:
            peer.load()
        result = observe(client, job, start)
        if peer:
            result["peer_progress_s"] = peer.player.get("time-pos")
            if not result["peer_progress_s"]:
                result["status"] = "peer-no-start"
        if not job["spool"]:
            result["protocols"] = sorted(client.protocols)
            result["mpv_version"] = client.version
        if job["spool"]:
            if result["status"] == "ok":
                result["status"] = screen_fault(client.screen) or "ok"
            Path("snapshot").touch()
            wait_for("sampled")
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    result["cpu_s"] = usage.ru_utime + usage.ru_stime if job["spool"] else time.process_time() - cpu
    result["probes"] = [
        [round(sent - start, 4), round((arrival - sent) * 1000, 3)]
        for arrival, sent in measurements
        if 0 <= arrival - start < result["elapsed_s"]
    ]
    delays = sorted(delay for _, delay in result["probes"])
    result["queue_p95_ms"] = (
        max(0, delays[int(len(delays) * 0.95)] - job["profile"]["rtt_ms"] / 2) if delays else None
    )
    sink.close()
    Path("result.json").write_text(json.dumps(result))
