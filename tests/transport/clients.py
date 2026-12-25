"""Two playback clients with a common timed observation loop."""

import contextlib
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

from fixture import BYTE_RATE, DURATION, PORT
from netpath import PROBE, SERVER, receiver, start_clock, wait_for

METRICS = (
    "received-bytes",
    "consumer-delivered-bytes",
    "capacity-bytes-per-second",
    "selected-requests",
    "active-requests",
    "physical-connections",
    "retry-attempts",
    "ring-wait-seconds",
    "playback-buffer-seconds",
    "ttfb-ms",
    "head-of-line-seconds",
)
ORIGIN = f"http://{SERVER}:{PORT}"


class Library:
    def __init__(self, job):
        spec = importlib.util.spec_from_file_location("curl_transport", job["helper"])
        helper = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(helper)
        options = {
            "ao-null-untimed": "no",
            "http-proxy": "",
            "cache-pause-initial": "yes",
            "demuxer-lavf-probesize": "64KiB",
            "demuxer-lavf-analyzeduration": "0.1",
            "cache-pause-wait": "0.5",
            "curl-max-request-size": str(4 << 20),
            "curl-buffer-size": str(4 << 20),
            "demuxer-max-bytes": str(2 << 20),
            "demuxer-readahead-secs": "1",
            "speed": "0.25" if job["cause"] == "reader" else "1",
        }
        self.player = helper.Player(job["library"], **options)
        self.player.configure(
            1,
            max_requests=4,
            fixed_requests=job["requests"],
            direct_file=True,
            source_size_bytes=BYTE_RATE * DURATION + 44,
            source_duration_seconds=DURATION,
            source_bitrate=BYTE_RATE * 8,
            primary_origin=ORIGIN,
        )

    def load(self):
        self.player.command("loadfile", ORIGIN + "/media.wav")

    def seek(self):
        self.player.command("seek", 60, "absolute+exact")

    def sample(self):
        player = self.player
        event = player.lib.mpv_wait_event(player.handle, 0.025).contents
        position = player.get("time-pos")
        return (
            position,
            player.get("paused-for-cache") or player.get("seeking"),
            event.id == 7,
            player.get("curl-transport-metrics") or {},
        )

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


def observe(client, job, start):
    first = first_byte = seeking = seek_ms = stall = seek_at = None
    stalls, samples = [], []
    latest = {}
    failed = False
    client.load()
    while True:
        pos, blocked, failed, metrics = client.sample()
        elapsed = time.monotonic() - start
        latest.update({k: metrics[k] for k in METRICS if isinstance(metrics.get(k), (float, int))})
        if not samples or elapsed - samples[-1]["s"] >= 0.2:
            samples.append(dict(s=elapsed, position=pos, blocked=bool(blocked), **latest))
        if first_byte is None and (latest.get("received-bytes", 0) > 0 or metrics.get("response-seen")):
            first_byte = elapsed
        if first is None and pos is not None and pos > 0 and not blocked:
            first = elapsed
        if seeking is not None:
            if pos is not None and pos >= 60 and not blocked:
                seek_ms = (elapsed - seeking) * 1000
                seeking = None
        elif first is not None:
            if blocked and stall is None:
                stall = elapsed
            elif not blocked and stall is not None:
                stalls.append([stall, elapsed - stall])
                stall = None
            if seek_ms is None and elapsed >= job["seconds"] * 0.45:
                if stall is not None:
                    stalls.append([stall, elapsed - stall])
                    stall = None
                seeking = seek_at = elapsed
                client.seek()
        if failed or elapsed >= job["seconds"]:
            break
    if stall is not None:
        stalls.append([stall, elapsed - stall])
    status = (
        "playback-error"
        if failed
        else "no-start"
        if not first
        else "seek-timeout"
        if seek_ms is None
        else "ok"
    )
    fetched = latest.get("received-bytes")
    consumed = latest.get("consumer-delivered-bytes")
    if not samples or samples[-1]["s"] < elapsed:
        samples.append(dict(s=elapsed, position=pos, blocked=bool(blocked), **latest))
    return {
        "status": status,
        "elapsed_s": elapsed,
        "first_byte_ms": first_byte * 1000 if first_byte else None,
        "first_progress_ms": first * 1000 if first else None,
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
    measurements = []
    threading.Thread(target=probes, args=(receiver(PROBE), measurements), daemon=True).start()
    # Competing traffic only has to cross the link. Nobody needs to read it.
    sink = receiver(PROBE + 1)
    cpu = time.process_time()
    with contextlib.closing(App(job) if job["spool"] else Library(job)) as client:
        start = start_clock()
        result = observe(client, job, start)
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
