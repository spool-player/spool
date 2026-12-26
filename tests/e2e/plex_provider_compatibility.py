#!/usr/bin/env python3
"""Exercise the packaged Plex provider against fake and unclaimed local PMS instances."""

from compatibility_receipt import (compatibility_runner, echo_tail, fixture_failure, receipt_results, selector_result,
                                   set_phase)

import argparse
from contextlib import contextmanager
from http.client import HTTPException
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
from threading import Thread
import time
from urllib.parse import parse_qs, urlsplit
from urllib.request import Request, urlopen

VERSION = '1.43.5.11079-b3b13e506'
DIGEST = 'sha256:32dead43c01e8ff6189504ff0d048b16cf084a1dc37d8906fef8f3537d067e4d'
IMAGE = 'docker.io/plexinc/pms-docker'
LOGS = '/config/Library/Application Support/Plex Media Server/Logs'
INFRASTRUCTURE_SIGNATURE = 'Plex upstream: server never became ready (infrastructure)'
STARTUP_ATTEMPTS = 2
IDENTITY_TIMEOUT_SECONDS = 90
SCAN_TIMEOUT_SECONDS = 120
PLUGIN_STARTUP_TIMEOUT_SECONDS = 300
WARMUP_TIMEOUT_SECONDS = 60
LIBRARIES = (('Spool Fixture Movies', '1', 'tv.plex.agents.movie', '/data'),
             ('Spool Fixture Shows', '2', 'tv.plex.agents.series', '/tv'))
# Named apart from the movie, which the selector finds by searching "Synthetic".
EPISODE_FILES = ('Split Series - S01E01-E02.mkv', 'Split Series - S01E03.mkv')
POLL_INTERVAL_SECONDS = 0.25
PLUGIN_POLL_INTERVAL_SECONDS = 0.5
HEALTH_CHECK_INTERVAL_SECONDS = 2.0


class _PinnedServerMismatch(RuntimeError):
    """Raised when the running image violates the pinned unclaimed PMS contract."""


@contextmanager
def fake_server(media, version):
    video = media.read_bytes()
    state = {'rating': 0, 'starts': 0, 'stops': 0, 'mediaReads': 0, 'scrobbled': set()}
    machine = {'machineIdentifier': 'spool-fixture-server', 'version': version, 'claimed': False}

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def reply(self, status, value=None):
            data = b'' if value is None else json.dumps({'MediaContainer': value}).encode()
            self.send_response(status)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            if data:
                self.wfile.write(data)

        def do_GET(self):
            request = urlsplit(self.path)
            path, query = request.path, parse_qs(request.query)
            if path == '/identity':
                return self.reply(200, machine)
            if self.headers.get('X-Plex-Token') != 'fixture-token':
                return self.reply(401)
            part = {'id': 1, 'key': '/library/parts/1/Synthetic.mkv', 'file': '/media/movies/Synthetic.mkv',
                    'size': len(video), 'container': 'mkv'}
            edition = {'id': 1, 'container': 'mkv', 'videoCodec': 'h264', 'bitrate': 500,
                       'width': 160, 'height': 90, 'duration': 15000, 'Part': [part]}
            item = {'ratingKey': '1', 'type': 'movie', 'title': 'Synthetic Film', 'duration': 15000,
                    'Media': [edition], 'userRating': state['rating']}
            show = {'ratingKey': '10', 'type': 'show', 'title': 'Synthetic Series', 'leafCount': 3}
            season = {'ratingKey': '11', 'type': 'season', 'title': 'Season 1', 'index': 1,
                      'parentRatingKey': '10', 'parentTitle': 'Synthetic Series', 'leafCount': 3}
            ep1 = {'ratingKey': '101', 'type': 'episode', 'title': 'Part One', 'index': 1, 'parentIndex': 1,
                   'parentRatingKey': '11', 'grandparentRatingKey': '10', 'grandparentTitle': 'Synthetic Series',
                   'duration': 30000, 'viewCount': 1 if '101' in state['scrobbled'] else 0,
                   'Media': [{'id': 101, 'container': 'mkv', 'videoCodec': 'h264', 'bitrate': 500,
                              'width': 160, 'height': 90, 'duration': 30000,
                              'Part': [{'id': 101, 'key': '/library/parts/101/Show.S01E01-E02.mkv',
                                        'file': '/tv/Synthetic Series/Show - S01E01-E02.mkv',
                                        'size': len(video), 'container': 'mkv'}]}]}
            ep2 = {'ratingKey': '102', 'type': 'episode', 'title': 'Part Two', 'index': 2, 'parentIndex': 1,
                   'parentRatingKey': '11', 'grandparentRatingKey': '10', 'grandparentTitle': 'Synthetic Series',
                   'duration': 30000, 'viewCount': 1 if '102' in state['scrobbled'] else 0,
                   'Media': [{'id': 102, 'container': 'mkv', 'videoCodec': 'h264', 'bitrate': 500,
                              'width': 160, 'height': 90, 'duration': 30000,
                              'Part': [{'id': 102, 'key': '/library/parts/102/Show.S01E01-E02.mkv',
                                        'file': '/tv/Synthetic Series/Show - S01E01-E02.mkv',
                                        'size': len(video), 'container': 'mkv'}]}]}
            ep3 = {'ratingKey': '103', 'type': 'episode', 'title': 'Aftermath', 'index': 3, 'parentIndex': 1,
                   'parentRatingKey': '11', 'grandparentRatingKey': '10', 'grandparentTitle': 'Synthetic Series',
                   'duration': 15000, 'viewCount': 1 if '103' in state['scrobbled'] else 0,
                   'Media': [{'id': 103, 'container': 'mkv', 'videoCodec': 'h264', 'bitrate': 500,
                              'width': 160, 'height': 90, 'duration': 15000,
                              'Part': [{'id': 103, 'key': '/library/parts/103/Show.S01E03.mkv',
                                        'file': '/tv/Synthetic Series/Show - S01E03.mkv',
                                        'size': len(video), 'container': 'mkv'}]}]}
            episodes_by_key = {'101': ep1, '102': ep2, '103': ep3}
            if path == '/':
                return self.reply(200, machine)
            if path == '/library/sections':
                return self.reply(200, {'Directory': [{'key': '1', 'type': 'movie', 'title': 'Movies'},
                                                      {'key': '2', 'type': 'show', 'title': 'TV Shows'}]})
            if path in ('/library/sections/1/all', '/library/metadata/1'):
                return self.reply(200, {'size': 1, 'totalSize': 1, 'Metadata': [item]})
            if path in ('/library/sections/2/all', '/library/metadata/10'):
                return self.reply(200, {'size': 1, 'totalSize': 1, 'Metadata': [show]})
            if path == '/library/metadata/10/children':
                return self.reply(200, {'size': 1, 'totalSize': 1, 'Metadata': [season]})
            if path in ('/library/metadata/11/children', '/library/metadata/10/allLeaves'):
                return self.reply(200, {'size': 3, 'totalSize': 3, 'Metadata': [ep1, ep2, ep3]})
            if path.startswith('/library/metadata/') and path.rsplit('/', 1)[-1] in episodes_by_key:
                episode = episodes_by_key[path.rsplit('/', 1)[-1]]
                return self.reply(200, {'size': 1, 'totalSize': 1, 'Metadata': [episode]})
            if path == '/hubs/search':
                time.sleep(0.35)
                return self.reply(200, {'Hub': [{'type': 'movie', 'Metadata': [item]}]})
            if path == '/:/rate' and query.get('key') == ['1']:
                state['rating'] = int(query['rating'][0])
                return self.reply(200, {})
            if path == '/:/scrobble' and query.get('key') and query['key'][0] in episodes_by_key:
                state['scrobbled'].add(query['key'][0])
                return self.reply(200, {})
            if path == '/:/unscrobble' and query.get('key') and query['key'][0] in episodes_by_key:
                state['scrobbled'].discard(query['key'][0])
                return self.reply(200, {})
            if path == '/:/timeline' and query.get('ratingKey') == ['1']:
                key = {'playing': 'starts', 'stopped': 'stops'}.get(query.get('state', [''])[0])
                if key:
                    state[key] += 1
                return self.reply(200, {})
            if path == part['key'] and query.get('download') == ['1']:
                match = re.fullmatch(r'bytes=(\d+)-(\d*)', self.headers.get('Range', ''))
                start = int(match[1]) if match else 0
                end = min(int(match[2]), len(video) - 1) if match and match[2] else len(video) - 1
                if start > end:
                    return self.reply(416)
                self.send_response(206 if match else 200)
                if match:
                    self.send_header('Content-Range', f'bytes {start}-{end}/{len(video)}')
                self.send_header('Content-Type', 'video/x-matroska')
                self.send_header('Accept-Ranges', 'bytes')
                self.send_header('Content-Length', str(end - start + 1))
                self.end_headers()
                if self.command != 'HEAD':
                    state['mediaReads'] += 1
                    self.wfile.write(video[start:end + 1])
                return
            return self.reply(404)

        do_PUT = do_HEAD = do_GET

    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        thread = Thread(target=server.serve_forever, kwargs={'poll_interval': 0.02}, daemon=True)
        thread.start()
        try:
            yield f'http://127.0.0.1:{server.server_port}', state
        finally:
            server.shutdown()
            thread.join()


def _check_container_healthy(engine, container):
    state = subprocess.run([engine, 'inspect', '--format', '{{.State.Running}}', container],
                           capture_output=True, text=True, timeout=10)
    if state.returncode != 0 or state.stdout.strip().lower() != 'true':
        raise RuntimeError('PMS container exited during startup')
    logs = subprocess.run([engine, 'logs', '--tail', '100', container],
                          capture_output=True, text=True, timeout=10)
    output = f'{logs.stdout or ""}{logs.stderr or ""}'
    if output.count('Starting Plex Media Server.') > 1:
        raise RuntimeError('PMS crashed and restarted inside the container during startup')


def provision(origin, version, engine, container):
    def call(path, timeout=8):
        headers = {'Accept': 'application/json', 'X-Plex-Client-Identifier': 'spool-pms-scanner-fixture'}
        with urlopen(Request(origin + path, headers=headers), timeout=timeout) as response:
            return json.load(response)['MediaContainer']

    started = time.monotonic()
    deadline = started + IDENTITY_TIMEOUT_SECONDS
    last_health_check = started - HEALTH_CHECK_INTERVAL_SECONDS
    while time.monotonic() < deadline:
        try:
            identity = call('/identity')
            if identity.get('version'):
                break
        except (OSError, HTTPException, ValueError) as error:
            if hasattr(error, 'close'):
                error.close()
            now = time.monotonic()
            if now - last_health_check >= HEALTH_CHECK_INTERVAL_SECONDS:
                _check_container_healthy(engine, container)
                last_health_check = now
        time.sleep(POLL_INTERVAL_SECONDS)
    else:
        _check_container_healthy(engine, container)
        raise RuntimeError('PMS startup timeout')
    if identity['version'] != version or identity.get('claimed') not in (False, 0, '0'):
        raise _PinnedServerMismatch('PMS must be unclaimed and report the pinned version')

    # The vendor's local scanner provisions the same library database that PMS
    # serves. No claim code, account login or Plex cloud request is needed.
    # On a starved host its changestamp request to a still-starting PMS can
    # time out; it then exits 0 without a section, and adding it again is safe.
    for _attempt in range(3):
        present = {entry.get('title') for entry in call('/library/sections').get('Directory', [])}
        for title, kind, agent, location in LIBRARIES:
            if title in present:
                continue
            subprocess.run([engine, 'exec', '--user', str(os.getuid()),
                            '-e', 'PLEX_MEDIA_SERVER_APPLICATION_SUPPORT_DIR=/config/Library/Application Support',
                            '-e', 'LD_LIBRARY_PATH=/usr/lib/plexmediaserver', container,
                            '/usr/lib/plexmediaserver/Plex Media Scanner', '--add-section', title,
                            '--type', kind, '--agent', agent, '--location', location, '--lang', 'en-US'],
                           check=True, timeout=30, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        sections = call('/library/sections').get('Directory', [])
        if len(sections) == len(LIBRARIES):
            break
    if len(sections) != len(LIBRARIES):
        raise RuntimeError('PMS scanner must create the movie and show sections')
    keys = {entry['type']: entry['key'] for entry in sections}
    section, shows = keys['movie'], keys['show']
    for key in (section, shows):
        with urlopen(f'{origin}/library/sections/{key}/refresh', timeout=8):
            pass
    # The scanner's first row is a stub. Its media analysis runs after it and,
    # in a fresh container, first fetches the H.264 decoder from plex.tv (15 s
    # per attempt). PMS holds item requests until that analysis ends, so the
    # selector starts only once no scan or metadata job is left running.
    started = time.monotonic()
    deadline = started + SCAN_TIMEOUT_SECONDS
    last_health_check = started
    while time.monotonic() < deadline:
        items = call(f'/library/sections/{section}/all').get('Metadata', [])
        episodes = call(f'/library/sections/{shows}/all?type=4').get('Metadata', [])
        analysed = all(any(media.get('videoCodec') for media in item.get('Media', []))
                       for item in items + episodes) and len(items) == 1 and len(episodes) == len(EPISODE_FILES) + 1
        jobs = call('/activities').get('Activity', [])
        if analysed and not any(job.get('type', '').startswith('library.') for job in jobs):
            break
        now = time.monotonic()
        if now - last_health_check >= HEALTH_CHECK_INTERVAL_SECONDS:
            _check_container_healthy(engine, container)
            last_health_check = now
        time.sleep(POLL_INTERVAL_SECONDS)
    else:
        raise RuntimeError('PMS synthetic media scan timeout')
    # PMS starts its 16 legacy agent plug-ins after it is already serving, six
    # processes at a time, so start-up runs in 20 s timeout waves: 25-50 s in a
    # fresh container, longer on a loaded runner. Until it ends, PMS holds every
    # item request (/library/metadata/<id>) from any client and on any
    # connection, past the provider's 10 s deadline. Only its log says when.
    started = time.monotonic()
    deadline = started + PLUGIN_STARTUP_TIMEOUT_SECONDS
    last_health_check = started
    while time.monotonic() < deadline:
        states = subprocess.run([engine, 'exec', container, 'grep', '-h', 'PluginRepository::setStartState',
                                 f'{LOGS}/Plex Media Server.log'], capture_output=True, text=True, timeout=15).stdout
        if states.rstrip().endswith('3, complete'):
            break
        now = time.monotonic()
        if now - last_health_check >= HEALTH_CHECK_INTERVAL_SECONDS:
            _check_container_healthy(engine, container)
            last_health_check = now
        time.sleep(PLUGIN_POLL_INTERVAL_SECONDS)
    else:
        raise RuntimeError('PMS plug-in start-up timeout')
    print(f'upstream: plug-in start-up waited {time.monotonic() - started:.1f} s')
    # With the server settled, the provider's first item request must answer at once.
    started = time.monotonic()
    call(f"/library/metadata/{items[0]['ratingKey']}?includeMarkers=1&includeGuids=1",
         timeout=WARMUP_TIMEOUT_SECONDS)
    print(f'upstream: first item request answered in {time.monotonic() - started:.1f} s')


def echo_server_logs(engine, container):
    # Bounded and redacted; best effort, since the server may already be gone.
    # The events show which request PMS held and the job, download or plug-in
    # start-up it waited on. Server and scanner lines share one timestamp
    # format, so sorting interleaves them.
    events = ('Request: |Completed|Activity: (registered|Ended)|Job running|Killing job|exit code|refresh queue'
              '|need to refresh|already in progress|Media Analyzer|CodecManager|HTTP requesting|HttpClient'
              '|PluginRepository|plug-ins to finish starting|waiting for all plug-ins')
    for label, limit, command in (
            ('container', 30, [engine, 'logs', '--tail', '30', container]),
            ('server', 60, [engine, 'exec', container, 'sh', '-c',
                            f'cd "{LOGS}" && for log in *.log; do grep -H -E " (WARN|ERROR) - " "$log" | tail -n 12; done']),
            ('server events', 80, [engine, 'exec', container, 'sh', '-c',
                                   f'cd "{LOGS}" && grep -h -E "{events}" "Plex Media Server.log"'
                                   ' "Plex Media Scanner Analysis.log" "Plex Media Scanner Matcher.log"'
                                   ' | grep -v -E " /activities |Loopback|127\\.0\\.0\\.1:" | sort | tail -n 80'])):
        try:
            output = subprocess.run(command, capture_output=True, text=True, timeout=15)
        except (OSError, subprocess.SubprocessError):
            continue
        echo_tail(f'upstream {label}', f'{output.stdout or ""}{output.stderr or ""}'.splitlines(), limit=limit)


@contextmanager
def upstream_server(root, version, image_digest, engine):
    image = f'{IMAGE}@{image_digest}'
    container = root.name
    volume = f'{container}-config'
    podman = ['--userns=keep-id', '--user', '0:0'] if Path(engine).name == 'podman' else []
    quiet = {'stdout': subprocess.DEVNULL, 'stderr': subprocess.DEVNULL}
    try:
        subprocess.run([engine, 'pull', image], check=True, timeout=180, **quiet)
    except (subprocess.SubprocessError, OSError) as error:
        if isinstance(error, FileNotFoundError):
            raise
        print(INFRASTRUCTURE_SIGNATURE)
        raise

    origin = None
    for attempt in range(1, STARTUP_ATTEMPTS + 1):
        volume_created = False
        try:
            subprocess.run([engine, 'volume', 'create', volume], check=True, timeout=15, **quiet)
            volume_created = True
            subprocess.run([engine, 'run', '--detach', '--pull=never', '--no-healthcheck', '--name', container,
                            *podman, '--publish', '127.0.0.1::32400', '--volume', f'{volume}:/config',
                            '--volume', f'{root / "movies"}:/data:ro', '--volume', f'{root / "tv"}:/tv:ro',
                            '--env', f'PLEX_UID={os.getuid()}',
                            '--env', f'PLEX_GID={os.getgid()}', '--env', 'CHANGE_CONFIG_DIR_OWNERSHIP=false',
                            '--env', 'ALLOWED_NETWORKS=127.0.0.1/32,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16', image],
                           check=True, timeout=60, **quiet)
            port = subprocess.check_output([engine, 'port', container, '32400/tcp'], text=True, timeout=15).strip()
            if not re.fullmatch(r'127\.0\.0\.1:[0-9]+', port):
                raise RuntimeError('PMS container did not assign a loopback port')
            origin = f'http://{port}'
            provision(origin, version, engine, container)
            break
        except _PinnedServerMismatch:
            echo_server_logs(engine, container)
            subprocess.run([engine, 'rm', '--force', container], check=False, timeout=15, **quiet)
            if volume_created:
                subprocess.run([engine, 'volume', 'rm', volume], check=False, timeout=15, **quiet)
            raise
        except (OSError, HTTPException, RuntimeError, KeyError, ValueError, subprocess.SubprocessError) as error:
            if isinstance(error, FileNotFoundError):
                raise
            echo_server_logs(engine, container)
            subprocess.run([engine, 'rm', '--force', container], check=False, timeout=15, **quiet)
            if volume_created:
                subprocess.run([engine, 'volume', 'rm', volume], check=False, timeout=15, **quiet)
            if attempt < STARTUP_ATTEMPTS:
                print(f'upstream: server did not become ready ({type(error).__name__}); restarting container once')
                continue
            print(INFRASTRUCTURE_SIGNATURE)
            raise
    try:
        yield origin, None
    finally:
        subprocess.run([engine, 'rm', '--force', container], check=False, timeout=15, **quiet)
        subprocess.run([engine, 'volume', 'rm', volume], check=True, timeout=15, **quiet)


@compatibility_runner('plex')
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--spool-tests', type=Path, required=True)
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--version', default=VERSION)
    parser.add_argument('--image-digest', default=DIGEST)
    parser.add_argument('--container-engine', default='docker')
    args = parser.parse_args()
    if not re.fullmatch(r'[0-9]+(?:\.[0-9]+){3}-[0-9a-f]{9}', args.version) or not re.fullmatch(r'sha256:[0-9a-f]{64}', args.image_digest):
        parser.error('configure a stable PMS build version and an immutable sha256 digest')
    results = receipt_results()
    set_phase("synthetic-media")
    with tempfile.TemporaryDirectory(prefix='spool-plex-compat-') as data:
        root = Path(data)
        media = root / 'movies' / 'Synthetic Film (2026).mkv'
        # One show whose first file holds two episodes: PMS lists them as two
        # items sharing one part, which the provider must join.
        season = root / 'tv' / 'Split Series' / 'Season 01'
        for path in (media, *(season / name for name in EPISODE_FILES)):
            path.parent.mkdir(parents=True, exist_ok=True)
            subprocess.run(['ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'error', '-f', 'lavfi',
                            '-i', 'testsrc2=size=160x90:rate=12:duration=15', '-c:v', 'libx264', str(path)],
                           check=True, timeout=30)
        fixtures = {'fake': fake_server(media, args.version),
                    'upstream': upstream_server(root, args.version, args.image_digest, args.container_engine)}
        for name, fixture in fixtures.items():
            try:
                set_phase("server-startup")
                with fixture as (origin, counts):
                    set_phase("selector")
                    process = subprocess.run([str(args.spool_tests.resolve()), '--child', 'plex-provider-compatibility'], timeout=100,
                                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
                                             env=os.environ | {'SPOOL_TEST_PLEX_ORIGIN': origin,
                                                               'NO_PROXY': '127.0.0.1,localhost', 'no_proxy': '127.0.0.1,localhost'})
                    results[name] = selector_result(name, process)
                    passed = results[name]['passed']
                    if not passed and name == 'upstream':
                        echo_server_logs(args.container_engine, root.name)
                    if counts is not None:
                        results[name]['wireCounts'] = {key: counts[key] for key in ('starts', 'stops', 'mediaReads')}
                        wire_ok = all(counts[key] > 0 for key in ('starts', 'stops', 'mediaReads'))
                        if 'scrobbled' in counts:
                            results[name]['scrobbled'] = sorted(counts['scrobbled'])
                            wire_ok = wire_ok and counts['scrobbled'] == {'101', '102'}
                        results[name]['passed'] = passed and wire_ok
            except (OSError, HTTPException, RuntimeError, KeyError, ValueError, subprocess.SubprocessError) as error:
                fixture_failure(results, name, error)
            print(f"Plex {name}: {'passed' if results[name]['passed'] else 'failed'}")
            set_phase("cleanup")
    set_phase("cleanup")
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps({'version': args.version, 'imageDigest': args.image_digest,
                                      'fixtures': results}, indent=2) + '\n', encoding='utf-8')
    return 0 if all(result['passed'] for result in results.values()) else 1


if __name__ == '__main__':
    raise SystemExit(main())
