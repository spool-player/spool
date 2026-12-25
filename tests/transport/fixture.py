"""Range-capable local origin and independent sources of backpressure."""

import http.server
import json
import re
import socket
import struct
import subprocess
import threading
import time
from pathlib import Path

from netpath import CLIENT, MOVED, PROBE, SERVER, send_packets, wait_for

CAUSES = ("link", "slow", "bursts", "per-connection", "stall", "reset", "ttfb", "reader", "competition")
PORT = 8080
STALL = (1, 8)
BURST = 0.15
CAP_MBPS = 2
TTFB = 1.5
DURATION = 120
BYTE_RATE = 192000 * 4
BITRATES = (600, 1800, 4800)


def media(root, spool):
    if not spool:
        # Sparse, deterministic 6.144 Mbit/s PCM. Seeking crosses the ring
        # even when a fast client fills its entire read-ahead allowance.
        size = BYTE_RATE * DURATION
        with (root / "media.wav").open("wb") as out:
            out.write(
                struct.pack(
                    "<4sI8sIHHIIHH4sI",
                    b"RIFF",
                    size + 36,
                    b"WAVEfmt ",
                    16,
                    1,
                    2,
                    192000,
                    BYTE_RATE,
                    4,
                    16,
                    b"data",
                    size,
                )
            )
            out.truncate(size + 44)
        return
    # Prepare variants once, outside the timed section. No encoder CPU in
    # the measurements. A client may request any of the three representations.
    original = root / "source.mkv"
    command = ["ffmpeg", "-nostdin", "-loglevel", "error", "-threads", "1", "-filter_threads", "1"]
    subprocess.run(
        command
        + [
            "-f",
            "lavfi",
            "-i",
            "testsrc2=size=640x360:rate=24",
            "-t",
            "90",
            "-c:v",
            "libx264",
            "-preset",
            "ultrafast",
            "-threads",
            "2",
            "-crf",
            "14",
            str(original),
        ],
        check=True,
    )
    for rate in BITRATES:
        subprocess.run(
            command
            + [
                "-i",
                str(original),
                "-an",
                "-c:v",
                "libx264",
                "-preset",
                "ultrafast",
                "-threads",
                "2",
                "-g",
                "48",
                "-b:v",
                f"{rate}k",
                "-maxrate",
                f"{rate}k",
                "-bufsize",
                f"{rate * 2}k",
                "-movflags",
                "+faststart",
                str(root / f"{rate}.mp4"),
            ],
            check=True,
        )


class Origin(http.server.ThreadingHTTPServer):
    def __init__(self, job):
        super().__init__((SERVER, PORT), Request)
        self.job = job
        self.lock = threading.Lock()
        self.event_lock = threading.Lock()
        self.next_send = 0
        self.did_reset = False
        self.connections = 0
        self.journal = None
        self.live = {}

    def event(self, action, **fields):
        with self.event_lock:
            self.journal.write(
                json.dumps(dict(s=time.monotonic() - self.start, action=action, **fields)) + "\n"
            )

    def snapshot(self):
        wait_for("snapshot")
        with self.lock:
            for handler in self.live.values():
                handler.record_ack()
        Path("sampled").touch()

    def handle_error(self, request, client_address):
        # Never write request details. Surface unexpected fixture failures.
        self.event("origin-error")


class Request(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def setup(self):
        super().setup()
        self.next_send = 0
        with self.server.lock:
            self.server.connections += 1
            self.number = self.server.connections
            self.server.live[self.number] = self
        self.wire_offset = 0
        self.server.event("connected", connection=self.number)

    def record_ack(self):
        # The app's play-url route can bypass transport metric polling.
        # Linux tcp_info.tcpi_bytes_acked is a u64 at byte 120. This is
        # the server's view, excluding unacknowledged bytes in its queue.
        info = self.connection.getsockopt(socket.IPPROTO_TCP, socket.TCP_INFO, 128)
        self.server.event("ack", connection=self.number, acknowledged=struct.unpack_from("=Q", info, 120)[0])

    def handle(self):
        try:
            super().handle()
        except (BrokenPipeError, ConnectionResetError, TimeoutError):
            pass
        finally:
            with self.server.lock:
                if self.server.job["spool"]:
                    self.record_ack()
                del self.server.live[self.number]
            self.server.event("closed", connection=self.number)

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        origin = self.server
        cause = origin.job["cause"]
        names = {f"/{k}.mp4" for k in BITRATES} if origin.job["spool"] else {"/media.wav"}
        if self.path not in names:
            self.send_error(404)
            return
        path = Path(origin.job["root"]) / self.path[1:]
        size = path.stat().st_size
        requested = self.headers.get("Range")
        first, end = 0, size
        if requested:
            match = re.fullmatch(r"bytes=(\d+)-(\d*)", requested)
            if match:
                first = int(match[1])
                if match[2]:
                    end = min(size, int(match[2]) + 1)
            if not match or first >= end:
                self.send_error(416)
                return
        origin.event("request", connection=self.number, offset=first, end=end)
        if cause == "ttfb":
            time.sleep(TTFB)
        self.send_response(206 if requested else 200)
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Type", "audio/wav" if self.path.endswith(".wav") else "video/mp4")
        self.send_header("ETag", f'"fixture-{size}"')
        if requested:
            self.send_header("Content-Range", f"bytes {first}-{end - 1}/{size}")
        self.send_header("Content-Length", str(end - first))
        self.wire_offset += sum(map(len, self._headers_buffer)) + 2
        self.end_headers()
        if self.command == "HEAD":
            return
        origin.event("body", connection=self.number, wire_offset=self.wire_offset)
        self.wire_offset += end - first
        with path.open("rb") as stream:
            stream.seek(first)
            while stream.tell() < end:
                data = stream.read(min(8192, end - stream.tell()))
                if not data:
                    raise RuntimeError("short fixture")
                self.pace(cause, len(data))
                self.wfile.write(data)
                if cause == "reset" and stream.tell() - first >= 131072:
                    with origin.lock:
                        if origin.did_reset:
                            continue
                        origin.did_reset = True
                    origin.event("reset", connection=self.number)
                    self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                    self.close_connection = True
                    return
        origin.event("complete", connection=self.number)

    def pace(self, cause, size):
        origin = self.server
        now = time.monotonic()
        if cause in ("slow", "per-connection"):
            owner = origin if cause == "slow" else self
            with origin.lock:
                owner.next_send = max(now, owner.next_send) + size / (CAP_MBPS * 125000)
                until = owner.next_send
            time.sleep(max(0, until - now))
        elif cause == "stall" and STALL[0] <= now - origin.start < STALL[1]:
            time.sleep(STALL[1] - (now - origin.start))
        elif cause == "bursts":
            phase = (now - origin.start) % 1
            if phase >= BURST:
                time.sleep(1 - phase)


def serve(job):
    origin = Origin(job)
    Path("listening").touch()
    wait_for("start")
    origin.start = float(Path("start").read_text())

    # Sparse timestamp probes continuously measure extra one-way latency.
    def probe():
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            while True:
                now = time.monotonic()
                moved = now - origin.start >= job["profile"].get("handover_s", float("inf"))
                sock.sendto(struct.pack("!d", now), (MOVED if moved else CLIENT, PROBE))
                time.sleep(0.05)

    threading.Thread(target=probe, daemon=True).start()
    if job["cause"] == "competition":

        def compete():
            rate = 0.65 * job["profile"]["down_mbps"]
            time.sleep(max(0, origin.start + 1 - time.monotonic()))
            origin.event("competition", mbps=rate)
            now = time.monotonic()
            duration = job["seconds"] * 0.6
            handover = origin.start + job["profile"].get("handover_s", float("inf"))
            before = min(duration, max(0, handover - now))
            send_packets(CLIENT, PROBE + 1, now, before, rate, 1458)
            if before < duration:
                send_packets(MOVED, PROBE + 1, handover, duration - before, rate, 1458)
            origin.event("competition", mbps=0)

        threading.Thread(target=compete, daemon=True).start()
    with open("events.jsonl", "w", buffering=1) as origin.journal:
        if job["spool"]:
            threading.Thread(target=origin.snapshot, daemon=True).start()
        origin.serve_forever()


def acknowledged_body(events):
    """Count acknowledged HTTP body bytes and the subset fetched more than once."""
    acks = {e["connection"]: e["acknowledged"] for e in events if e["action"] == "ack"}
    spans, requests = [], {}
    for e in events:
        if e["action"] == "request":
            requests[e["connection"]] = e
        if e["action"] == "body":
            request = requests[e["connection"]]
            size = acks.get(e["connection"], 0) - e["wire_offset"]
            if size > 0:
                first = request["offset"]
                spans.append((first, min(first + size, request["end"])))
    fetched = duplicate = previous = 0
    for first, end in sorted(spans):
        fetched += end - first
        duplicate += max(0, min(previous, end) - first)
        previous = max(previous, end)
    return fetched, duplicate
