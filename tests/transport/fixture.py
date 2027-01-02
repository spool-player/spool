"""Range-capable local origin and independent sources of backpressure."""

import contextlib
import http.server
import json
import re
import socket
import struct
import subprocess
import threading
import time
from dataclasses import dataclass
from pathlib import Path

from netpath import CLIENT, MOVED, PROBE, SERVER, send_packets, wait_for

CAUSES = ("link", "slow", "bursts", "per-connection", "stall", "reset", "ttfb", "reader", "competition")
SERVICE_LIMITS = {"serial": 1, "refuse-second": 1, "refuse-fourth": 3}
SOCKET_LIMITS = {"one-socket-503": 503, "one-socket-429": 429, "one-socket-403": 403}
PLAYBACK_CAUSES = ("no-ranges", "two-connections", "second-player", "limited-cpu",
                   *SERVICE_LIMITS, *SOCKET_LIMITS)
PORT = 8080
TLS_PORT = 8443
STALL = (1, 8)
BURST = 0.15
CAP_MBPS = 2
TTFB = 1.5
DURATION = 120
BYTE_RATE = 192000 * 4
BITRATES = (600, 1800, 4800)


@dataclass
class Movie:
    """A seekable MP4 with identical independent frames. Only one frame lives on disk."""

    header: bytes
    frame: bytes
    frames: int
    tail: bytes

    @property
    def size(self):
        return len(self.header) + len(self.frame) * self.frames + len(self.tail)

    def read(self, offset, length):
        end = min(self.size, offset + length)
        start = len(self.header)
        stop = self.size - len(self.tail)
        result = self.header[offset:end]
        count = min(end, stop) - max(offset, start)
        if count > 0:
            skip = max(0, offset - start) % len(self.frame)
            result += (self.frame * (1 + (skip + count) // len(self.frame)))[skip:skip + count]
        return result + self.tail[max(0, offset - stop):max(0, end - stop)]


def video(root, mbps, tail, seconds=None):
    # Ask the encoder for one sync sample and its codec description. Keep one chunk,
    # with a constant sample size and duration, so even 100 GB needs a tiny index.
    path = root / "frame.mp4"
    subprocess.run([
        "ffmpeg", "-nostdin", "-loglevel", "error", "-filter_threads", "1", "-f", "lavfi",
        "-i", "testsrc2=size=160x90:rate=25", "-frames:v", "1", "-c:v", "libx264",
        "-threads", "1", "-preset", "ultrafast", "-g", "1", "-use_editlist", "0",
        "-video_track_timescale", "1000", "-movie_timescale", "1000", str(path),
    ], check=True, timeout=20)
    template = path.read_bytes()
    body = template.index(b"mdat") + 4
    index = template.index(b"moov") - 4
    frame = template[body:index]
    size = mbps * 5000  # 25 frames per second
    # A length-prefixed H.264 filler NAL carries the requested payload through the decoder.
    padding = size - len(frame) - 4
    if padding < 2:
        raise ValueError("encoded sample too large")
    frame += struct.pack(">I", padding) + b"\x0c" + b"\xff" * (padding - 2) + b"\x80"
    frames = seconds * 25 if seconds else 100_000_000_000 // size
    moov = bytearray(template[index:])

    def replace(box, field, old, value):
        offset = moov.index(box) + field
        if struct.unpack_from(">I", moov, offset)[0] != old:
            raise ValueError("unexpected single-frame MP4 layout")
        struct.pack_into(">I", moov, offset, value)

    for box, offset in [(b"mvhd", 20), (b"tkhd", 24), (b"mdhd", 20)]:
        replace(box, offset, 40, frames * 40)
    replace(b"stts", 12, 1, frames)
    replace(b"stsc", 16, 1, frames)
    replace(b"stsz", 8, index - body, size)
    replace(b"stsz", 12, 1, frames)
    prefix = template[:body - 8]
    mdat = struct.pack(">I4sQ", 1, b"mdat", size * frames + 16)
    replace(b"stco", 12, body, len(prefix) + len(mdat) + (0 if tail else len(moov)))
    header = prefix + (b"" if tail else moov) + mdat
    (root / "header").write_bytes(header)
    (root / "sample").write_bytes(frame)
    (root / "tail").write_bytes(moov if tail else b"")
    return dict(frames=frames, duration=frames / 25, bitrate=mbps * 1_000_000,
                size=len(header) + frames * size + (len(moov) if tail else 0),
                header=len(header), tail_index=tail)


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


def service_limit(cause):
    return threading.BoundedSemaphore(SERVICE_LIMITS[cause]) if cause in SERVICE_LIMITS else None


class Origin(http.server.ThreadingHTTPServer):
    def __init__(self, job):
        super().__init__((SERVER, PORT), Request)
        self.job = job
        self.service = service_limit(job["cause"])
        self.lock = threading.Lock()
        self.event_lock = threading.Lock()
        self.next_send = 0
        self.did_reset = False
        self.connections = 0
        self.journal = None
        self.live = {}
        self.admitted = set()
        self.movie = None
        if job.get("video"):
            root = Path(job["root"])
            self.movie = Movie((root / "header").read_bytes(), (root / "sample").read_bytes(),
                               job["video"]["frames"], (root / "tail").read_bytes())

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

    def admit_connection(self):
        # One client in this namespace. Count its open TCP sockets, including
        # idle ones, independently of nginx's connections to this server.
        origin = self.server
        tls = origin.job["tls"]
        if tls and self.headers.get("X-Fixture-Protocol", "").startswith("HTTP/3"):
            return True
        port = TLS_PORT if tls else PORT
        peer = int(self.headers["X-Fixture-Port"]) if tls else self.client_address[1]
        with origin.lock:
            if peer in origin.admitted:
                return True
            if origin.admitted:
                established = set()
                for line in Path("/proc/net/tcp").read_text().splitlines()[1:]:
                    fields = line.split()
                    if fields[3] == "01" and int(fields[1].split(":")[1], 16) == port:
                        established.add(int(fields[2].split(":")[1], 16))
                origin.admitted.intersection_update(established)
            if origin.admitted:
                return False
            origin.admitted.add(peer)
            return True

    def do_GET(self):
        origin = self.server
        status = SOCKET_LIMITS.get(origin.job["cause"])
        if status and not self.admit_connection():
            origin.event("refused", connection=self.number, status=status)
            self.send_error(status)
            return
        # Limit concurrent GETs, including streams sharing one TLS connection.
        if origin.service is None:
            return self.respond()
        if not origin.service.acquire(blocking=origin.job["cause"] == "serial"):
            origin.event("refused", connection=self.number, status=403)
            self.send_error(403)
            return
        try:
            self.respond()
        finally:
            origin.service.release()

    def respond(self):
        origin = self.server
        cause = origin.job["cause"]
        names = {f"/{k}.mp4" for k in BITRATES} if origin.job["spool"] else {"/media.wav"}
        if origin.movie:
            names = {"/media.mp4"}
        if self.path not in names:
            self.send_error(404)
            return
        path = Path(origin.job["root"]) / self.path[1:]
        size = origin.movie.size if origin.movie else path.stat().st_size
        requested = self.headers.get("Range")
        if cause == "no-ranges":
            requested = None
        if cause == "two-connections":
            with origin.lock:
                refused = self.number not in sorted(origin.live)[:2]
            if refused:
                origin.event("refused", connection=self.number)
                self.send_error(429)
                return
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
        downstream = int(self.headers["X-Fixture-Connection"]) if origin.job.get("tls") else None
        origin.event("request", connection=self.number, offset=first, end=end, downstream=downstream)
        if cause == "ttfb" or cause in SERVICE_LIMITS:
            time.sleep(origin.job["profile"].get("header_delay_ms", TTFB * 1000) / 1000)
        self.send_response(206 if requested else 200)
        self.send_header("Accept-Ranges", "none" if cause == "no-ranges" else "bytes")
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
        with (contextlib.nullcontext() if origin.movie else path.open("rb")) as stream:
            if stream:
                stream.seek(first)
            offset = first
            while offset < end:
                length = min(8192, end - offset)
                data = origin.movie.read(offset, length) if origin.movie else stream.read(length)
                if not data:
                    raise RuntimeError("short fixture")
                offset += len(data)
                self.pace(cause, len(data))
                self.wfile.write(data)
                if cause == "reset" and offset - first >= 131072:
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


def tls_frontend():
    # Same TLS and QUIC listener as the protocol fixture, fronting this namespace's
    # range server. PID 1 reaps nginx with the origin when the client exits.
    root = Path.cwd()
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", "key.pem", "-out", "cert.pem", "-days", "1",
                    "-subj", f"/CN={SERVER}", "-addext", f"subjectAltName=IP:{SERVER}"],
                   check=True, timeout=10, capture_output=True)
    (root / "nginx.conf").write_text(f"""user root root;
pid nginx.pid;
error_log stderr warn;
events {{ worker_connections 256; }}
http {{
  access_log off;
  client_body_temp_path client-body;
  proxy_temp_path proxy;
  fastcgi_temp_path fastcgi;
  uwsgi_temp_path uwsgi;
  scgi_temp_path scgi;
  server {{
    listen {SERVER}:{TLS_PORT} ssl;
    listen {SERVER}:{TLS_PORT} quic reuseport;
    http2 on;
    ssl_certificate cert.pem;
    ssl_certificate_key key.pem;
    ssl_protocols TLSv1.2 TLSv1.3;
    add_header Alt-Svc 'h3=":{TLS_PORT}"';
    location / {{
      proxy_buffering off;
      proxy_set_header X-Fixture-Connection $connection;
      proxy_set_header X-Fixture-Port $remote_port;
      proxy_set_header X-Fixture-Protocol $server_protocol;
      proxy_pass http://{SERVER}:{PORT};
    }}
  }}
}}
""")
    server = subprocess.Popen(["nginx", "-e", "stderr", "-p", str(root), "-c", str(root / "nginx.conf"),
                               "-g", "daemon off; master_process off;"], stderr=subprocess.DEVNULL)
    deadline = time.monotonic() + 5
    while server.poll() is None and time.monotonic() < deadline:
        try:
            with socket.create_connection((SERVER, TLS_PORT), timeout=.25):
                return server
        except OSError:
            time.sleep(.02)
    raise RuntimeError("TLS fixture startup failed")


def serve(job):
    origin = Origin(job)
    frontend = tls_frontend() if job.get("tls") else None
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
        if frontend and frontend.poll() is not None:
            raise RuntimeError("TLS fixture exited")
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
