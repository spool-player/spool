#!/usr/bin/env python3
"""Real libmpv + nginx TLS/HTTP2/QUIC correctness; no display or external server.

Protocol correctness never skips: missing tooling or a missing H3 build fails.
The separate packet harness may skip when user network namespaces are disabled.
"""
import argparse
import array
import importlib.util
import http.client
import hashlib
import ssl
import json
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import tempfile
import time


def free_port(host):
    # nginx/QUIC and silent-UDP fixtures need the same number free for both
    # transports; a free TCP port says nothing about an existing UDP listener.
    for _ in range(64):
        with socket.socket() as listener, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
            listener.bind((host, 0))
            port = listener.getsockname()[1]
            try:
                udp.bind((host, port))
            except OSError:
                continue
            return port
    raise RuntimeError("could not reserve a TCP/UDP fixture port pair")


def check_auto_path(transport, library, root, port, expected, wan, *, capped_proxy_upstream=None):
    access_log = root / 'access.log'
    log_start = access_log.stat().st_size if capped_proxy_upstream is not None else 0
    output = root / "auto.pcm"
    player = transport.Player(library, **{
        "tls-ca-file": root / "cert.pem", "ao": "pcm",
        "ao-pcm-file": output, "ao-pcm-waveheader": "no", "audio-format": "s16",
        "curl-max-request-size": str(2 << 20),
        "curl-receive-mode": "fixed", "curl-receive-bytes": str(4 << 20),
    })
    try:
        player.configure(1, max_requests=4, http_mode=0,
                         receive_mode=2, receive_bytes=4 << 20, direct_file=True,
                         source_size_bytes=44 + len(expected), source_duration_seconds=8,
                         source_bitrate=16000000)
        player.check(player.transport_control({"format": 2, "op": 1, "playback-epoch": 1,
            "joint-extra-grant-bytes": 64 << 20, "background-network": False}), "grant")
        result = player.play(f"https://127.0.0.1:{port}/fixture.wav", timeout=60)
    finally:
        player.close()
    if output.read_bytes() != expected:
        raise AssertionError("automatic HTTPS routing altered decoded PCM")
    snapshots = [sample for _, sample in result["samples"]] + [result["metrics"]]
    protocols = {row["effective-http-version"] for sample in snapshots
                 for row in sample["streams"] if row["effective-http-version"] > 0}
    protocols.update(row["http-version"] for sample in snapshots
                     for row in sample["connections"] if row["http-version"] > 0)
    peak_physical = max(sample["physical-connections"] for sample in snapshots)
    tcp_rtt = max(sample["tcp-rtt-min-ms"] for sample in snapshots)
    expect_escape = wan or capped_proxy_upstream is not None
    if expect_escape and ((wan and tcp_rtt < 50) or 11 not in protocols or 30 in protocols or peak_physical < 2):
        raise AssertionError(f"auto HTTPS failed to escape a limited socket: "
                             f"RTT={tcp_rtt:.1f} ms, protocols={sorted(protocols)}, sockets={peak_physical}")
    if not expect_escape and (protocols != {20} or peak_physical != 1):
        raise AssertionError(f"auto HTTPS left HTTP/2 on a near path with slow responses: "
                             f"protocols={sorted(protocols)}, sockets={peak_physical}")
    scenario = "auto-https-multisocket-h1-escape" if wan else "auto-https-slow-response"
    if capped_proxy_upstream is not None:
        scenario = "auto-https-escape-after-slow-prefix"
        prefix = f'{capped_proxy_upstream} HTTP/2.0 206 bytes='
        h2_ranges = [line.removeprefix(prefix) for line in access_log.read_bytes()[log_start:].decode().splitlines()
                     if line.startswith(prefix)]
        if not h2_ranges or any(not part.startswith('0-') for part in h2_ranges):
            raise AssertionError(f"auto HTTPS must switch pools before further ranges: HTTP/2 ranges={h2_ranges}")
    return {"scenario": scenario,
            "protocols": sorted(protocols), "peak-physical-connections": peak_physical,
            "tcp-rtt-ms": round(tcp_rtt, 3), "seconds": round(result["seconds"], 3),
            "pcm-bytes": len(expected)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--libmpv', required=True)
    parser.add_argument('--transport-helper', type=Path, required=True)
    parser.add_argument('--performance', action='store_true')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--app-revision')
    parser.add_argument('--mpv-revision')
    parser.add_argument('--harness-revision')
    parser.add_argument('--auto-wan', action='store_true')
    args = parser.parse_args()
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
    for tool in ['nginx', 'openssl']:
        if not shutil.which(tool):
            parser.error(f'{tool} required: run in nix develop .#native')
    spec = importlib.util.spec_from_file_location('curl_transport', args.transport_helper)
    transport = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(transport)
    rows = []
    with open(args.libmpv, 'rb') as library:
        library_sha256 = hashlib.file_digest(library, 'sha256').hexdigest()

    def record(row):
        rows.append(row)
        print(json.dumps(row), flush=True)

    def write_report():
        if args.output:
            args.output.write_text(json.dumps({'format': 1, 'identity': {'libmpv_sha256': library_sha256,
                'app_revision': args.app_revision, 'mpv_revision': args.mpv_revision,
                'harness_revision': args.harness_revision}, 'performance': args.performance,
                'scenarios': rows}, indent=2) + '\n')
    with (tempfile.TemporaryDirectory(prefix='spool-protocols-') as directory,
          socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as blocked_udp):
        root = Path(directory)
        # Nonperiodic frame counters catch duplicated or misplaced aligned ranges.
        pcm = array.array('I', range((256 if args.performance else 16) * 1024 * 1024 // 4))
        import sys
        if sys.byteorder != 'little':
            pcm.byteswap()
        expected = pcm.tobytes()
        del pcm
        payload = (b'RIFF' + struct.pack('<I', len(expected) + 36) + b'WAVEfmt ' +
                   struct.pack('<IHHIIHH', 16, 1, 2, 48000, 192000, 4, 16) +
                   b'data' + struct.pack('<I', len(expected)) + expected)
        (root / 'fixture.wav').write_bytes(payload)
        del payload
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
                        '-keyout', str(root / 'key.pem'), '-out', str(root / 'cert.pem'),
                        '-days', '1', '-subj', '/CN=127.0.0.1', '-addext',
                        'subjectAltName=IP:127.0.0.1'], check=True, capture_output=True)
        tls, tcp = free_port('127.0.0.1'), free_port('127.0.0.1')
        broken_quic = free_port('127.0.0.1')
        while tls == tcp:
            tcp = free_port('127.0.0.1')
        while broken_quic in (tls, tcp):
            broken_quic = free_port('127.0.0.1')
        # Keep the advertised QUIC port bound without replying. An unbound
        # port can fail immediately with ICMP, unlike a path that drops UDP.
        if not args.performance:
            blocked_udp.bind(('127.0.0.1', tcp))
            blocked_udp.setblocking(False)
        (root / 'nginx.conf').write_text(f'''user root root;
worker_processes 1;
pid {root}/nginx.pid;
error_log {root}/error.log info;
events {{ worker_connections 128; }}
http {{
  client_body_temp_path {root}/client_body;
  proxy_temp_path {root}/proxy;
  fastcgi_temp_path {root}/fastcgi;
  uwsgi_temp_path {root}/uwsgi;
  scgi_temp_path {root}/scgi;
  log_format protocols '$server_port $server_protocol $status $http_range';
  access_log {root}/access.log protocols;
  ssl_certificate {root}/cert.pem;
  ssl_certificate_key {root}/key.pem;
  ssl_protocols TLSv1.2 TLSv1.3;
  ssl_session_cache shared:SSL:1m;
  sendfile on;
  limit_rate 4m;
  server {{
    listen 127.0.0.1:{tls} ssl;
    location = /redirect {{
      if ($http_referer = "") {{ return 403; }}
      if ($http_x_fixture_token != "fixture") {{ return 403; }}
      return 307 https://127.0.0.1:{tcp}/media.wav;
    }}
    listen 127.0.0.1:{tls} quic reuseport;
    http2 on;
    add_header Alt-Svc 'h3=":{tls}"';
    root {root};
  }}
  server {{
    listen 127.0.0.1:{broken_quic} ssl;
    http2 on;
    add_header Alt-Svc 'h3=":{broken_quic}"';
    root {root};
  }}
  server {{
    listen 127.0.0.1:{tcp} ssl;
    location = /media.wav {{
      if ($http_referer != "") {{ return 403; }}
      if ($http_x_fixture_token != "") {{ return 403; }}
      alias {root}/fixture.wav;
    }}
    http2 on;
    add_header Alt-Svc 'h3=":{tcp}"';
    root {root};
  }}
}}
''')
        nginx = subprocess.Popen(['nginx', '-e', 'stderr', '-p', str(root), '-c', str(root / 'nginx.conf'),
                                  '-g', 'daemon off;'], stdout=subprocess.DEVNULL,
                                 stderr=subprocess.PIPE)
        try:
            # A shaped path needs at least one round trip to connect.
            shaped = args.performance or args.auto_wan
            deadline = time.monotonic() + (20 if shaped else 5)
            while True:
                if nginx.poll() is not None:
                    raise AssertionError('nginx fixture failed: ' + nginx.stderr.read().decode())
                try:
                    with socket.create_connection(('127.0.0.1', tls), timeout=1 if shaped else .1):
                        break
                except OSError:
                    if time.monotonic() > deadline:
                        raise AssertionError('nginx fixture not ready')
                    time.sleep(.025)
            if args.auto_wan:
                record(check_auto_path(transport, args.libmpv, root, tcp, expected, wan=True))
                write_report()
                return
            counts = [1, 4, 0] if args.performance else [4]
            for mode, version, port in [('http1', 11, tls), ('tcp', 20, tls),
                                         ('prefer-h3', 30, tls), ('prefer-h3', 20, tcp)]:
                for count in counts:
                    log_start = (root / 'access.log').stat().st_size if (root / 'access.log').exists() else 0
                    output = root / 'actual.pcm'
                    options = {'tls-ca-file': root / 'cert.pem', 'ao': 'pcm',
                               'ao-pcm-file': output, 'ao-pcm-waveheader': 'no',
                               'audio-format': 's16', 'curl-http-mode': mode,
                               'curl-fixed-requests': str(count),
                               'curl-receive-mode': 'fixed', 'curl-receive-bytes': str(4 << 20)}
                    if args.performance:
                        # Correctness uses short ranges to exercise many joins.
                        # Performance must permit BDP-sized adaptive ranges.
                        options['curl-max-request-size'] = str(16 << 20)
                    player = transport.Player(args.libmpv, **options)
                    try:
                        capabilities = player.get('curl-transport-capabilities')
                        if not capabilities or not capabilities.get('http2') or not capabilities.get('http3'):
                            raise AssertionError('production libmpv must advertise HTTP2 and HTTP3')
                        player.configure(1, max_requests=4, fixed_requests=count,
                                         http_mode={'http1': 2, 'tcp': 1, 'prefer-h3': 3}[mode],
                                         receive_mode=2, receive_bytes=4 << 20)
                        player.check(player.transport_control({'format': 2, 'op': 1, 'playback-epoch': 1,
                            'joint-extra-grant-bytes': 64 << 20, 'background-network': False}), 'grant')
                        result = player.play(f'https://127.0.0.1:{port}/fixture.wav', timeout=180)
                    finally:
                        player.close()
                    if output.read_bytes() != expected:
                        raise AssertionError(f'{mode}: decoded PCM differs from independently generated frames')
                    snapshots = [sample for _, sample in result['samples']]
                    if result['metrics']:
                        snapshots.append(result['metrics'])
                    protocols = {row['http-version'] for sample in snapshots for row in sample.get('connections', [])}
                    protocols.update(row.get('effective-http-version', 0) for sample in snapshots
                                     for row in sample.get('streams', []))
                    if version not in protocols:
                        raise AssertionError(f'{mode}: expected negotiated {version}, observed {sorted(protocols)}')
                    # The independent server log confirms ALPN/QUIC rather than
                    # trusting a request preference reported as effective.
                    server_protocol = {11: 'HTTP/1.1', 20: 'HTTP/2.0', 30: 'HTTP/3.0'}[version]
                    time.sleep(.05)
                    log = (root / 'access.log').read_bytes()[log_start:].decode()
                    if f'{port} {server_protocol} 206 bytes=' not in log:
                        raise AssertionError(f'{mode}: nginx did not serve ranges over {server_protocol}')
                    row = {'mode': mode, 'fixed-requests': count, 'effective-http-version': version,
                                 'seconds': result['seconds'], 'first-progress-seconds': result['first-progress-seconds'],
                                 'pcm-bytes': len(expected), 'bytes-per-second': len(expected) / result['seconds']}
                    if port == tcp and not args.performance:
                        packets = 0
                        while True:
                            try:
                                blocked_udp.recv(65535)
                            except BlockingIOError:
                                break
                            packets += 1
                        if not packets:
                            raise AssertionError('stale HTTP3 advertisement did not exercise the blocked UDP path')
                        row.update({'scenario': 'stale-alt-svc-blocked-udp', 'observed-udp-packets': packets})
                    record(row)
            if not args.performance:
                # Require both fields on the entry request and neither on
                # any HTTP/2 range at the other TLS origin.
                output = root / 'redirect.pcm'
                player = transport.Player(args.libmpv, **{
                    'tls-ca-file': root / 'cert.pem', 'ao': 'pcm', 'ao-pcm-file': output,
                    'ao-pcm-waveheader': 'no', 'audio-format': 's16', 'curl-http-mode': 'tcp',
                    'referrer': f'https://127.0.0.1:{tls}/source?key=fixture',
                    'http-header-fields': 'X-Fixture-Token: fixture'})
                try:
                    player.play(f'https://127.0.0.1:{tls}/redirect', timeout=60)
                finally:
                    player.close()
                if output.read_bytes() != expected:
                    raise AssertionError('cross-origin redirect changed decoded PCM')

                from reset_origin import ResetOrigin
                header = (b'RIFF' + struct.pack('<I', len(expected) + 36) + b'WAVEfmt ' +
                          struct.pack('<IHHIIHH', 16, 1, 2, 48000, 192000, 4, 16) +
                          b'data' + struct.pack('<I', len(expected)))
                with ResetOrigin(root, header + expected) as reset:
                    output = root / 'reset.pcm'
                    player = transport.Player(args.libmpv, **{
                        'tls-ca-file': root / 'cert.pem', 'ao': 'pcm', 'ao-pcm-file': output,
                        'ao-pcm-waveheader': 'no', 'audio-format': 's16',
                        'curl-http-mode': 'tcp', 'curl-fixed-requests': '1', 'curl-max-retries': '0'})
                    try:
                        player.configure(1, max_requests=4, fixed_requests=1, http_mode=1)
                        player.check(player.transport_control({'format': 2, 'op': 1, 'playback-epoch': 1,
                            'joint-extra-grant-bytes': 64 << 20, 'background-network': False}), 'grant')
                        result = player.play(f'https://127.0.0.1:{reset.port}/fixture.wav', timeout=30)
                    finally:
                        player.close()
                    if output.read_bytes() != expected:
                        raise AssertionError('HTTP2 reset downgrade changed decoded PCM')
                    if not {'h2', 'http/1.1'}.issubset(reset.protocols):
                        raise AssertionError('HTTP2 reset did not cause a fresh HTTP1 connection')
                    if not any(start > 0 for start, _ in reset.ranges):
                        raise AssertionError('HTTP2 reset did not retry an unfinished suffix')
                    fallback_count = max((row.get('http-fallbacks', 0) for _, sample in result['samples']
                                          for row in sample.get('streams', [])), default=0)
                    if fallback_count < 1:
                        raise AssertionError('HTTP2 reset downgrade was not reported')
                    h2_connections = reset.protocols.count('h2')
                    second = transport.Player(args.libmpv, **{'tls-ca-file': root / 'cert.pem',
                        'curl-http-mode': 'tcp', 'curl-fixed-requests': '1'})
                    try:
                        second.play(f'https://127.0.0.1:{reset.port}/fixture.wav', timeout=30)
                    finally:
                        second.close()
                    if reset.protocols.count('h2') != h2_connections:
                        raise AssertionError('new playback core retried cooled-down failed HTTP2 origin')
                    record({'scenario': 'h2-reset-with-zero-retry-budget',
                                      'http-fallbacks': fallback_count, 'cooldown-reused': True,
                                      'pcm-bytes': len(expected)})
                from quic_origin import QuicFailureOrigin
                # Both protocol paths identify the same representation. Obtain the
                # fixture's real validator before serving it over a second stack.
                metadata = http.client.HTTPSConnection('127.0.0.1', broken_quic,
                    context=ssl.create_default_context(cafile=root / 'cert.pem'))
                try:
                    metadata.request('HEAD', '/fixture.wav')
                    response = metadata.getresponse()
                    etag = response.getheader('ETag')
                    if response.status != 200 or not etag:
                        raise AssertionError('TCP fixture did not supply a strong representation validator')
                    response.read()
                finally:
                    metadata.close()
                with QuicFailureOrigin(root, broken_quic, header + expected, etag) as broken:
                    output = root / 'quic-reset.pcm'
                    player = transport.Player(args.libmpv, **{
                        'tls-ca-file': root / 'cert.pem', 'ao': 'pcm', 'ao-pcm-file': output,
                        'ao-pcm-waveheader': 'no', 'audio-format': 's16',
                        'curl-http-mode': 'prefer-h3', 'curl-fixed-requests': '1', 'curl-max-retries': '0'})
                    try:
                        player.configure(1, max_requests=4, fixed_requests=1, http_mode=3)
                        player.check(player.transport_control({'format': 2, 'op': 1, 'playback-epoch': 1,
                            'joint-extra-grant-bytes': 64 << 20, 'background-network': False}), 'grant')
                        result = player.play(f'https://127.0.0.1:{broken_quic}/fixture.wav', timeout=30)
                        # Reuse the process-wide origin cooldown in a new core.
                        # This first core must finish before creating its successor.
                    finally:
                        player.close()
                    actual = output.read_bytes()
                    if actual != expected or not broken.requests:
                        first_difference = next((index for index, (left, right) in enumerate(zip(actual, expected))
                                                 if left != right), min(len(actual), len(expected)))
                        metric_keys = ['effective-http-version', 'http-fallbacks', 'last-reason',
                                       'state', 'retained-bytes', 'readable-bytes']
                        record({'scenario': 'h3-failure-diagnostic', 'actual-bytes': len(actual),
                            'expected-bytes': len(expected), 'first-difference': first_difference,
                            'actual-sha256': hashlib.sha256(actual).hexdigest(),
                            'expected-sha256': hashlib.sha256(expected).hexdigest(),
                            'quic-ranges': broken.requests,
                            'stream-samples': [{key: row.get(key) for key in metric_keys}
                                for _, sample in result['samples'] for row in sample.get('streams', [])][-64:],
                            'fixture-requests': [line for line in (root / 'access.log').read_text().splitlines()
                                                 if line.startswith(f'{broken_quic} ')][-64:]})
                        artifact = args.output.parent / 'quic-reset-failure.pcm' if args.output else None
                        if artifact:
                            artifact.write_bytes(actual)
                        if not broken.requests:
                            raise AssertionError('HTTP3 failure fixture was never requested over QUIC')
                        raise AssertionError('HTTP3 connection failure did not preserve exact PCM')
                    fallback_count = max((row.get('http-fallbacks', 0) for _, sample in result['samples']
                                          for row in sample.get('streams', [])), default=0)
                    if fallback_count < 1:
                        raise AssertionError('HTTP3 connection failure was not reported as a downgrade')
                    if f'{broken_quic} HTTP/2.0 206 bytes=' not in (root / 'access.log').read_text():
                        raise AssertionError('HTTP3 connection failure did not retry over HTTP2')
                    before = len(broken.requests)
                    second = transport.Player(args.libmpv, **{'tls-ca-file': root / 'cert.pem',
                        'curl-http-mode': 'prefer-h3', 'curl-fixed-requests': '1'})
                    try:
                        second.play(f'https://127.0.0.1:{broken_quic}/fixture.wav', timeout=30)
                    finally:
                        second.close()
                    if len(broken.requests) != before:
                        raise AssertionError('new playback core retried cooled-down failed HTTP3 origin')
                    record({'scenario': 'h3-connection-failure-with-zero-retry-budget',
                                      'http-fallbacks': fallback_count, 'cooldown-reused': True,
                                      'pcm-bytes': len(expected)})
                # The proxy hides WAN latency from the client's TCP probes.
                # An uncapped body should keep HTTP/2 despite delayed headers.
                # With a capped body only the probe should use HTTP/2.
                shaper_port = free_port('127.0.0.1')
                while shaper_port in (tls, tcp, broken_quic):
                    shaper_port = free_port('127.0.0.1')
                shaper_script = Path(__file__).resolve().parents[2] / 'tools' / 'network-shaper.py'
                for window_args in ([], ['--max-window-bytes', str(256 * 1024),
                                         '--initial-window-bytes', str(10 * 1460)]):
                    shaper = subprocess.Popen(
                        ['python3', str(shaper_script),
                         '--listen', f'127.0.0.1:{shaper_port}',
                         '--upstream', f'127.0.0.1:{tcp}',
                         '--rtt-ms', '140', *window_args],
                        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                    try:
                        shaper_deadline = time.monotonic() + 5
                        while True:
                            if shaper.poll() is not None:
                                raise AssertionError('network-shaper failed: ' + shaper.stderr.read().decode())
                            try:
                                with socket.create_connection(('127.0.0.1', shaper_port), timeout=.1):
                                    break
                            except OSError:
                                if time.monotonic() > shaper_deadline:
                                    raise AssertionError('network-shaper not ready')
                                time.sleep(.025)
                        record(check_auto_path(transport, args.libmpv, root, shaper_port, expected, wan=False,
                                               capped_proxy_upstream=tcp if window_args else None))
                    finally:
                        shaper.terminate()
                        try:
                            shaper.wait(timeout=3)
                        except subprocess.TimeoutExpired:
                            shaper.kill()
                            shaper.wait()
        finally:
            nginx.terminate()
            try:
                nginx.wait(timeout=5)
            except subprocess.TimeoutExpired:
                nginx.kill()
                nginx.wait()
    write_report()


if __name__ == '__main__':
    main()
