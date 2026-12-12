#!/usr/bin/env python3
"""Live TV through the bundled provider against a disposable Jellyfin server.

The server gets a hermetic tuner and guide: an M3U playlist of three local
MPEG-TS channels served by this script, and an XMLTV guide of half-hour
programmes around now. The tuner has one stream, as a single-tuner host does.
The live-jellyfin-tv selector then reads the lineup, guide and On Now, tunes a
channel, zaps 1 -> 2 -> 1 the way the app does, and checks that each channel
it leaves, or that a newer play supersedes, closes its upstream connection,
which this script's stream server counts.

On failure it prints the failing stage, the selector's step and require
lines, and a redacted tail of the server log, so a setup failure reads
differently from a product one. Nothing else from either process is shown.
"""

import argparse
import datetime
import http.server
import json
import os
from pathlib import Path
import re
import shutil
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from xml.sax.saxutils import escape

from jellyfin_latency_e2e import JellyfinTestServer, free_port, generate_high_bitrate_movie

SAMPLE_SECONDS = 4
CHANNELS = (('1', 'Spool One'), ('2', 'Spool Two'), ('3', 'Spool Three'))
HALF_HOUR = datetime.timedelta(minutes=30)
SELECTOR_LINE = re.compile(r'^(live-tv step: .*|live-tv tune failed: .*|spool-test-require: .*|SKIP: .*|live jellyfin tv ok)$')
SECRET = re.compile(r'(?i)((?:api_?key|token|accesstoken|password|pw)["\']?\s*[=:]\s*["\']?)[^"\'&\s,]+')
URL = re.compile(r'https?://[^\s"\']+')


class Stage(Exception):
    pass


def redact(line):
    line = URL.sub(lambda match: urllib.parse.urlsplit(match.group(0))._replace(query='', fragment='').geturl(), line)
    return SECRET.sub(r'\1<redacted>', line)


class StreamServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    """Endless MPEG-TS per channel, looping a short sample, and a count of
    the connections each channel has open right now. GET /delay/<n>/<ms>
    makes channel n answer that much later, as a slow tuner does."""

    daemon_threads = True

    def __init__(self, sample):
        self.sample = sample
        self.lock = threading.Lock()
        self.open = {number: 0 for number, _ in CHANNELS}
        self.opened = {number: 0 for number, _ in CHANNELS}
        self.requested = {number: 0 for number, _ in CHANNELS}
        self.delay = {number: 0.0 for number, _ in CHANNELS}
        super().__init__(('127.0.0.1', free_port()), StreamHandler)

    @property
    def base_url(self):
        return f'http://127.0.0.1:{self.server_address[1]}'


class StreamHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.0'

    def log_message(self, *args):
        pass

    def do_GET(self):
        server = self.server
        delay = re.fullmatch(r'/delay/([0-9]+)/([0-9]+)', self.path)
        if delay and delay.group(1) in server.delay:
            with server.lock:
                server.delay[delay.group(1)] = int(delay.group(2)) / 1000
            self.path = '/status'
        if self.path == '/status':
            with server.lock:
                body = json.dumps({'open': server.open, 'opened': server.opened,
                                   'requested': server.requested}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        match = re.fullmatch(r'/channel/([0-9]+)\.ts', self.path)
        if not match or match.group(1) not in server.open:
            self.send_error(404)
            return
        number = match.group(1)
        with server.lock:
            server.requested[number] += 1
            delay = server.delay[number]
        time.sleep(delay)
        self.send_response(200)
        self.send_header('Content-Type', 'video/mp2t')
        self.end_headers()
        with server.lock:
            server.open[number] += 1
            server.opened[number] += 1
        try:
            # Paced in real time, as a tuner sends it: the sample is 4 s.
            chunk = 188 * 64
            pause = SAMPLE_SECONDS * chunk / len(server.sample)
            while True:
                for offset in range(0, len(server.sample), chunk):
                    self.wfile.write(server.sample[offset:offset + chunk])
                    time.sleep(pause)
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass
        finally:
            with server.lock:
                server.open[number] -= 1


def write_fixture(root, stream_url):
    playlist = ['#EXTM3U']
    for number, name in CHANNELS:
        playlist.append(f'#EXTINF:-1 tvg-id="spool.{number}" tvg-chno="{number}",{name}')
        playlist.append(f'{stream_url}/channel/{number}.ts')
    (root / 'channels.m3u').write_text('\n'.join(playlist) + '\n', encoding='utf-8')

    now = datetime.datetime.now(datetime.timezone.utc).replace(second=0, microsecond=0)
    start = now.replace(minute=0 if now.minute < 30 else 30) - datetime.timedelta(hours=1)
    stamp = '%Y%m%d%H%M%S +0000'
    # No <icon>: the server fetches icons while importing, and an unanswered
    # one costs its full HTTP timeout per channel.
    guide = ['<?xml version="1.0" encoding="UTF-8"?>', '<tv generator-info-name="spool-e2e">']
    for number, name in CHANNELS:
        guide.append(f'  <channel id="spool.{number}"><display-name>{escape(name)}</display-name></channel>')
    for number, _ in CHANNELS:
        for slot in range(26):
            begin = start + slot * HALF_HOUR
            guide.append(f'  <programme start="{begin.strftime(stamp)}" stop="{(begin + HALF_HOUR).strftime(stamp)}"'
                         f' channel="spool.{number}">')
            guide.append(f'    <title>Channel {number} programme {slot}</title>')
            guide.append(f'    <sub-title>Part {slot + 1}</sub-title>')
            if slot % 3 == 0:
                guide.append('    <category>news</category>')
            guide.append('  </programme>')
    guide.append('</tv>')
    (root / 'guide.xml').write_text('\n'.join(guide) + '\n', encoding='utf-8')


def make_sample(ffmpeg, path):
    # -t follows the inputs so it bounds the output, and a size check catches
    # a runaway encode anyway.
    subprocess.run([ffmpeg, '-hide_banner', '-loglevel', 'error', '-y',
                    '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                    '-t', str(SAMPLE_SECONDS), '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '25', '-b:v', '400k',
                    '-c:a', 'aac', '-b:a', '64k', '-f', 'mpegts', str(path)],
                   check=True, timeout=60, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    size = path.stat().st_size
    if not 10_000 < size < 20_000_000:
        raise Stage('the sample stream has an unexpected size')
    return path.read_bytes()


def configure_live_tv(server, root):
    _, tuner = server._request('POST', '/LiveTv/TunerHosts', {
        'Type': 'm3u', 'Url': str(root / 'channels.m3u'), 'Name': 'Spool M3U', 'AllowHWTranscoding': False,
        'AllowStreamSharing': True, 'IgnoreDts': True, 'EnableStreamLooping': False, 'TunerCount': 1,
        'ImportFavoritesOnly': False}, use_token=True)
    if not isinstance(tuner, dict) or not tuner.get('Id'):
        raise Stage('the tuner was not created')
    _, listings = server._request('POST', '/LiveTv/ListingProviders?validateListings=false&validateLogin=false', {
        'Type': 'xmltv', 'Path': str(root / 'guide.xml'), 'Name': 'Spool XMLTV', 'EnableAllTuners': True,
        'ChannelMappings': [], 'MovieCategories': ['movie'], 'KidsCategories': ['kids'],
        'NewsCategories': ['news'], 'SportsCategories': ['sports']}, use_token=True)
    if not isinstance(listings, dict) or not listings.get('Id'):
        raise Stage('the guide was not added')


def wait_for_guide(server, deadline):
    # Adding the guide starts its import; triggering another cancels it.
    user = urllib.parse.quote(server.user_id)
    while time.monotonic() < deadline:
        _, channels = server._request('GET', f'/LiveTv/Channels?UserId={user}&Limit=10', use_token=True)
        _, programmes = server._request(
            'GET', f'/LiveTv/Programs?UserId={user}&Limit=1&HasAired=false', use_token=True)
        if (isinstance(channels, dict) and channels.get('TotalRecordCount') == len(CHANNELS)
                and isinstance(programmes, dict) and programmes.get('TotalRecordCount', 0) >= len(CHANNELS) * 20):
            return
        time.sleep(0.5)
    raise Stage('the guide was not imported in time')


def log_tail(path, lines=40):
    try:
        text = path.read_text(encoding='utf-8', errors='replace').splitlines()
    except OSError:
        return []
    return [redact(line) for line in text[-lines:]]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--jellyfin-bin', required=True, type=Path)
    parser.add_argument('--spool-tests', required=True, type=Path)
    parser.add_argument('--report', required=True, type=Path)
    parser.add_argument('--time-limit', type=float, default=330.0, help='seconds for the whole run')
    args = parser.parse_args()
    deadline = time.monotonic() + args.time_limit
    report = {'feature': 'live-tv', 'passed': False, 'stage': 'prerequisites'}
    selector_lines = []
    tail = []
    server = None
    stream = None
    started = time.monotonic()
    try:
        ffmpeg = shutil.which('ffmpeg')
        if not ffmpeg or not args.jellyfin_bin.is_file() or not args.spool_tests.is_file():
            raise Stage('a required executable is missing')
        with tempfile.TemporaryDirectory(prefix='spool-jellyfin-live-tv-') as data:
            try:
                root = Path(data)
                report['stage'] = 'sample-stream'
                stream = StreamServer(make_sample(ffmpeg, root / 'sample.ts'))
                threading.Thread(target=stream.serve_forever, daemon=True).start()
                write_fixture(root, stream.base_url)
                media = root / 'movies'
                generate_high_bitrate_movie(ffmpeg, media / 'Live TV Fixture (2026).mkv', duration_s=4, video_mbps=1)

                report['stage'] = 'server-startup'
                server = JellyfinTestServer(root, str(args.jellyfin_bin.resolve()), media,
                                            username='spool-fixture', password='spool-fixture-password')
                server.start()
                report['serverVersion'] = server.server_version
                report['stage'] = 'live-tv-setup'
                configure_live_tv(server, root)
                report['stage'] = 'guide-import'
                wait_for_guide(server, min(deadline, time.monotonic() + 120))
                report['setupSeconds'] = round(time.monotonic() - started, 1)

                report['stage'] = 'app-live-tv-contract'
                env = os.environ | {
                    'SPOOL_LIVE_JELLYFIN': server.base_url,
                    'SPOOL_LIVE_USER': server.username,
                    'SPOOL_LIVE_PASSWORD': server.password,
                    'SPOOL_LIVE_TV_STATUS': stream.base_url + '/status',
                    'QT_QPA_PLATFORM': 'offscreen',
                    'NO_PROXY': '127.0.0.1,localhost',
                    'no_proxy': '127.0.0.1,localhost',
                }
                remaining = max(10.0, deadline - time.monotonic())
                result = subprocess.run([str(args.spool_tests.resolve()), 'live-jellyfin-tv'], env=env,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=min(150.0, remaining),
                                        text=True, errors='replace')
                # Only the selector's own step and require lines; never its logs.
                selector_lines = [line for line in result.stdout.splitlines() if SELECTOR_LINE.match(line)]
                report['selectorExitCode'] = result.returncode
                report['steps'] = [line[len('live-tv step: '):] for line in selector_lines
                                   if line.startswith('live-tv step: ')]
                if result.returncode != 0:
                    raise Stage('the selector failed')
                report['passed'] = True
                report['stage'] = 'done'
            finally:
                # The log and the server go before their directory does.
                if server is not None:
                    if not report['passed']:
                        tail = log_tail(server.log_path)
                    try:
                        server.stop()
                    except Exception:
                        pass
                if stream is not None:
                    stream.shutdown()
                    stream.server_close()
    except (OSError, RuntimeError, ValueError, Stage, subprocess.SubprocessError) as error:
        report['error'] = redact(str(error)) if isinstance(error, Stage) else type(error).__name__
    report['seconds'] = round(time.monotonic() - started, 1)
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    if report['passed']:
        print(f"Jellyfin Live TV: passed in {report['seconds']} s ({', '.join(report['steps'])})")
        return 0
    print(f"Jellyfin Live TV: failed in stage {report['stage']}: {report.get('error', '')}", file=sys.stderr)
    for line in selector_lines:
        print('  ' + line, file=sys.stderr)
    if tail:
        print('Server log tail (redacted):', file=sys.stderr)
        for line in tail:
            print('  ' + line, file=sys.stderr)
    return 1


if __name__ == '__main__':
    raise SystemExit(main())
