"""Private router and two endpoints. All times use the same monotonic clock."""

import contextlib
import json
import math
import os
import re
import socket
import statistics
import struct
import subprocess
import threading
import time
from pathlib import Path

CLIENT = "192.0.2.2"
MOVED = "192.0.2.3"
SERVER = "198.51.100.2"
# Calibration sends full-size UDP packets in each direction, without ACKs.
CHECK = {"rtt_ms": 40, "down_mbps": 12, "up_mbps": 4, "queue_ms": 120, "loss_pct": 1, "ack_mbps": 0}
ROUTER_MAC, EDGE_MAC = "02:00:00:00:00:01", "02:00:00:00:00:02"
CLOCK = struct.Struct("!dI")
PROBE = 9020


def run(*args):
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL)


def isolate(tcp_rmem=None):
    os.unshare(os.CLONE_NEWNET)
    if tcp_rmem is not None:
        # tcp_rmem is per network namespace. Change only the isolated client,
        # leaving both the sender and the machine's defaults alone.
        if len(tcp_rmem) != 3 or not all(type(n) is int and n > 0 for n in tcp_rmem):
            raise ValueError("expected three positive TCP receive buffer sizes")
        limit = Path("/proc/sys/net/ipv4/tcp_rmem")
        limit.write_text(" ".join(map(str, tcp_rmem)) + "\n")
        if list(map(int, limit.read_text().split())) != tcp_rmem:
            raise RuntimeError("client TCP receive limit did not apply")
    ipv6 = Path("/proc/sys/net/ipv6/conf/default/disable_ipv6")
    if ipv6.exists():
        ipv6.write_text("1\n")


def configure(device, addr, mac, *peers):
    run("ip", "address", "add", addr + "/24", "dev", device)
    run("ip", "link", "set", "dev", device, "up")
    # Otherwise one 64 KiB superpacket can count as one loss or queue slot.
    run("ethtool", "-K", device, "tso", "off", "gso", "off", "gro", "off")
    # An ARP request lost on the shaped path would hold up the first packets
    # for a second. IPv6 discovery would shift the seeded loss between runs.
    for peer in peers:
        run("ip", "neigh", "add", peer, "lladdr", mac, "dev", device, "nud", "permanent")


def endpoint(name, gateway, address, *later, tcp_rmem=None):
    """Fork before threads, then rendezvous after the router has moved the peer."""

    def receive(sock, expected):
        if sock.recv(1) != expected:
            raise RuntimeError("endpoint setup failed")

    parent, child = socket.socketpair()
    pid = os.fork()
    if not pid:
        parent.close()
        isolate(tcp_rmem)
        child.sendall(b"n")
        receive(child, b"v")
        run("ip", "link", "set", "lo", "up")
        configure("edge", address, ROUTER_MAC, gateway)
        run("ip", "route", "add", "default", "via", gateway)
        child.sendall(b"r")
        child.close()
        return 0
    child.close()
    receive(parent, b"n")
    link = ["ip", "link", "add", "name", name, "address", ROUTER_MAC, "type", "veth"]
    run(*link, "peer", "name", "edge", "address", EDGE_MAC, "netns", str(pid))
    configure(name, gateway, EDGE_MAC, address, *later)
    parent.sendall(b"v")
    receive(parent, b"r")
    parent.close()
    return pid


def shape(device, profile, rate, seed, change=False):
    # Rate serializes packets in netem's time queue. Include the path's BDP
    # in the limit so only excess packets consume the requested queue budget.
    delay = profile["rtt_ms"] / 2
    # The reverse pipe carries short ACKs at the download packet rate.
    # Counting them as full-size uploads silently drops most ACKs on an
    # asymmetric link. Give one slot per data packet, keeping the rate cap.
    packets_at = rate
    if device == "up" and rate:
        packets_at = max(rate, profile.get("ack_mbps", profile["down_mbps"]))
    limit = max(4, math.ceil((delay + profile["queue_ms"]) * packets_at / 12))
    args = [
        "tc",
        "qdisc",
        "change" if change else "add",
        "dev",
        device,
        "root",
        "handle",
        "1:",
        "netem",
        "limit",
        str(limit),
        "delay",
        f"{delay}ms",
    ]
    if not rate:
        args += ["loss", "100%"]
    elif "gemodel_pct" in profile:
        args += ["loss", "gemodel", *(f"{n}%" for n in profile["gemodel_pct"])]
    elif "loss_pct" in profile:
        args += ["loss", f"{profile['loss_pct']}%"]
    if rate:
        args += ["rate", f"{round(rate * 1000)}kbit"]
        # Variable radio grant intervals produce jitter while preserving FIFO.
        # Independent per-packet delay jitter can invert adjacent packets.
        if "slot_ms" in profile:
            args += ["slot", *(f"{v}ms" for v in profile["slot_ms"])]
    run(*args, "seed", str(seed))


def queue_stats():
    result = {}
    for device in ("up", "down"):
        all_queues = json.loads(subprocess.check_output(["tc", "-j", "-s", "qdisc", "show", "dev", device]))
        queue = next(q for q in all_queues if q["kind"] == "netem")
        result[device] = {key: queue[key] for key in ("packets", "drops")}
    return result


class Host:
    """How far a busy PC, rather than the simulated path, shaped one case."""

    def __init__(self, client):
        self.client = client
        self.sockets = ["nsenter", "-t", str(client), "-n", "ss", "-tinH", "state", "established"]
        self.before = self.waits()
        self.latest = dict(self.before)
        self.clamped = 0
        self.established = []
        self.start = time.monotonic()

    @staticmethod
    def waits():
        """Nanoseconds each thread in this private PID namespace was ready but had no CPU."""
        found = {}
        for task in Path("/proc").glob("[0-9]*/task/*/schedstat"):
            with contextlib.suppress(OSError):
                found[task.parts[4]] = int(task.read_text().split()[1])
        return found

    def sample(self):
        self.latest.update(self.waits())
        try:
            info = subprocess.run(self.sockets, capture_output=True, text=True, check=True, timeout=3).stdout
        except subprocess.CalledProcessError:
            # The last probe can lose the client's namespace between waitpid
            # and nsenter. Leave the exit status for the router to collect.
            status = os.waitid(os.P_PID, self.client, os.WEXITED | os.WNOHANG | os.WNOWAIT)
            if status is not None and status.si_status == 0:
                return
            raise
        # ss -i indents the detail line. Only the private client's TCP sockets
        # are in this namespace. Keep counts, never endpoint information.
        count = sum(bool(re.match(r"\s*\d+\s+\d+\s+", line)) for line in info.splitlines())
        self.established.append([round(time.monotonic() - self.start, 3), count])
        # Short of memory, the kernel cuts every receive window to four segments.
        self.clamped += any(
            int(window) == 4 * int(segment)
            for segment, window in re.findall(r"advmss:(\d+).*?rcv_ssthresh:(\d+)", info)
        )

    def report(self):
        wait = sum(ns - self.before.get(task, 0) for task, ns in self.latest.items()) / 1e9
        share = wait / (time.monotonic() - self.start)
        return {
            "cpu_wait_pct": 100 * share,
            "clamped_samples": self.clamped,
            "established_tcp": self.established,
            # Parallel compiles reach 53 percent and leave the results alone. The
            # path check starts to fail at 70.
            "busy": share > 0.6 or self.clamped > 1,
        }


def router(job, serve, play):
    # Even an accidental direct invocation of the internal runner cannot
    # configure the caller's network. PID 1 exiting reaps every descendant.
    if os.getpid() != 1:
        raise RuntimeError("private PID namespace required")
    isolate()
    Path("/proc/sys/net/ipv4/ip_forward").write_text("1\n")
    server = endpoint("up", "198.51.100.1", SERVER)
    if not server:
        serve(job)
        return 0
    client = endpoint("down", "192.0.2.1", CLIENT, MOVED, tcp_rmem=job["profile"].get("tcp_rmem"))
    if not client:
        play(job)
        return 0
    # The client's exit destroys its veth pair, including the router's
    # downstream qdisc. Hold the namespace until its counters are sampled.
    with open(f"/proc/{client}/ns/net", "rb"):
        return route(job, server, client)


def route(job, server, client):
    profile = job["profile"]
    seed = job["seed"]
    shape("up", profile, profile["up_mbps"], seed + 1)
    shape("down", profile, profile["down_mbps"], seed)
    Path("ready").touch()
    events = list(profile.get("trace", []))
    start = host = None
    timeline = []
    while True:
        pid, status = os.waitpid(-1, os.WNOHANG)
        if pid == client:
            if status:
                return 1
            Path("link.json").write_text(json.dumps(timeline))
            Path("host.json").write_text(json.dumps(dict(host.report(), queues=queue_stats())))
            return 0
        if pid == server:
            return 1
        if start is None and Path("start").exists():
            start = float(Path("start").read_text())
            host = Host(client)
            sample_at = start + 0.5
            timeline.append({"s": 0, "down_mbps": profile["down_mbps"], "up_mbps": profile["up_mbps"]})
        if start and events and time.monotonic() >= start + events[0][0]:
            at, rate = events.pop(0)
            handover = at == profile.get("handover_s")
            if handover:
                # Removing the old source also strands existing TCP sessions.
                def ip(*args):
                    run("nsenter", "-t", str(client), "-n", "ip", *args)

                ip("address", "del", CLIENT + "/24", "dev", "edge")
                ip("address", "add", MOVED + "/24", "dev", "edge")
                ip("route", "replace", "default", "via", "192.0.2.1", "src", MOVED)
                # Removing the last address also dropped the gateway's entry.
                ip("neigh", "add", "192.0.2.1", "lladdr", ROUTER_MAC, "dev", "edge", "nud", "permanent")
            shape("down", profile, rate, seed + at, True)
            up = profile["up_mbps"] if rate else 0
            shape("up", profile, up, seed + at + 1, True)
            timeline.append(
                {"s": time.monotonic() - start, "down_mbps": rate, "up_mbps": up, "handover": handover}
            )
        if start and time.monotonic() >= sample_at:
            host.sample()
            sample_at += 1
        time.sleep(0.01)


def wait_for(name):
    while not Path(name).exists():
        time.sleep(0.01)


def start_clock():
    start = time.monotonic()
    Path("epoch").write_text(str(start))
    os.replace("epoch", "start")
    return start


def send_packets(host, port, start, seconds, mbps, size):
    """Pace by on-wire bytes including Ethernet, IPv4 and UDP headers."""
    interval = (size + 42) * 8 / (mbps * 1e6)
    payload = bytes(size - CLOCK.size)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        for seq in range(int(seconds / interval)):
            remaining = start + seq * interval - time.monotonic()
            # Waking for every packet would itself look like a busy PC.
            if remaining > 0.002:
                time.sleep(remaining)
            sock.sendto(CLOCK.pack(time.monotonic(), seq) + payload, (host, port))


def receiver(port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("", port))
    sock.settimeout(0.1)
    return sock


def calibration(job, down):
    """Measure each leg independently, with sparse then oversaturating probes."""
    direction = "down" if down else "up"
    peer = SERVER if down else CLIENT
    send_rate = CHECK["up_mbps" if down else "down_mbps"]
    rate = CHECK[direction + "_mbps"]
    sock = receiver(PROBE)
    Path(direction).touch()
    wait_for("ready")
    wait_for("up")
    wait_for("down")
    if down:
        start = start_clock() + 0.1
    else:
        wait_for("start")
        start = float(Path("start").read_text()) + 0.1

    def transmit():
        send_packets(peer, PROBE, start, 1.5, 0.8, 108)
        send_packets(peer, PROBE, start + 1.8, 2, send_rate * 1.25, 1458)

    threading.Thread(target=transmit, daemon=True).start()
    idle, loaded, ids = [], [], []
    while time.monotonic() < start + 4.1:
        try:
            data = sock.recv(2048)
        except TimeoutError:
            continue
        now = time.monotonic()
        sent, seq = CLOCK.unpack_from(data)
        delay = (now - sent) * 1000
        if len(data) == 108:
            idle.append(delay)
            ids.append(seq)
        elif start + 2.6 <= now < start + 3.7:
            loaded.append(delay)
    if not idle or not loaded:
        raise RuntimeError("no calibration traffic")
    delay = statistics.median(idle)
    loss = 100 * (1 - len(idle) / 1000)
    observed = len(loaded) * 12000 / 1.1e6
    growth = statistics.median(loaded) - delay
    passed = (
        abs(delay - CHECK["rtt_ms"] / 2) < 4
        and abs(observed / rate - 1) < 0.12
        and 0.1 < loss
        and abs(loss - CHECK["loss_pct"]) < 1.5
        and 0.7 < growth / CHECK["queue_ms"] < 1.3
        and ids == sorted(ids)
    )
    Path(direction + ".tmp").write_text(
        json.dumps(
            {"delay_ms": delay, "loss_pct": loss, "mbps": observed, "queue_ms": growth, "passed": passed}
        )
    )
    os.replace(direction + ".tmp", direction + ".json")
    if down:
        wait_for("up.json")
    else:
        threading.Event().wait()
