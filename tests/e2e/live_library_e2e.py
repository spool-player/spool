#!/usr/bin/env python3
"""Spool's core against real servers that hold a library worth the name.

    live_library_e2e.py --library DIR --spool-tests spool-tests --report FILE
        [--jellyfin-bin jellyfin] [--emby-bin emby-server] [--plex-engine podman]
        [--steps collection,random,...]

make_live_library.py makes DIR. Each server starts empty and private, as in the
provider compatibility checks, and gets the films, the series and the music, a
collection of 130 films and a playlist. Spool reaches it through a small proxy
in this process, which can cut the connection, slow it down, or stop and start
the server while the live-library selector runs. With --emby-bin everything
runs in Emby's loopback-only namespace, which a container cannot join: Plex
runs with Jellyfin or alone.
"""

import argparse
import contextlib
import http.server
import json
import os
from pathlib import Path
import random
import re
import select
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request

import plex_provider_compatibility as plex
from emby_server import EmbyTestServer, confine_to_loopback
from jellyfin_latency_e2e import JellyfinTestServer, free_port, throwaway_credentials
from compatibility_receipt import redacted

COLLECTION = 'The Shelf'
PLAYLIST = 'Against the Alphabet'
PLAYLIST_SONGS = ['Quartz', 'Nickel', 'Zinc', 'Static Wall', 'Ochre', 'Velvet', 'Piece 007', 'Umber']


class Proxy:
    """One server's address for Spool. It can be cut and slowed."""

    def __init__(self, port):
        self.upstream = port
        self.rate = 0
        self.is_cut = False
        self.drops = False
        self.spared = False
        self.pairs = set()
        self.lock = threading.Lock()
        self.listener = socket.create_server(('127.0.0.1', 0))
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                client, _ = self.listener.accept()
            except OSError:
                return
            if self.is_cut:
                client.close()
                continue
            try:
                server = socket.create_connection(('127.0.0.1', self.upstream), 5)
            except OSError:
                client.close()
                continue
            server.settimeout(None)
            with self.lock:
                self.pairs.add((client, server))
            threading.Thread(target=self.pump, args=(client, server), daemon=True).start()

    def drop(self, request):
        """Another player asks for the same film and is gone before it comes. Not again right after a server fault."""
        if self.spared:
            self.spared = False
            return
        with socket.create_connection(('127.0.0.1', self.upstream), 5) as other:
            other.sendall(re.sub(rb'bytes=0-\d*', b'bytes=0-99', request) * 12)
            time.sleep(random.random() * 0.003)
        time.sleep(0.03)

    def pump(self, client, server):
        try:
            while True:
                for source in select.select([client, server], [], [])[0]:
                    data = source.recv(65536)
                    if not data:
                        return
                    if self.drops and source is client and re.match(rb'GET \S*/stream\?', data) and b'bytes=0-' in data:
                        self.drop(data)
                    if source is server and data.startswith(b'HTTP/1.1 500'):
                        self.spared = True
                    if source is server and self.rate:
                        time.sleep(len(data) / self.rate)
                    (client if source is server else server).sendall(data)
        except (OSError, ValueError):
            pass
        finally:
            with self.lock:
                self.pairs.discard((client, server))
            for end in (client, server):
                end.close()

    def cut(self, value):
        self.is_cut = value
        with self.lock:
            pairs = list(self.pairs) if value else []
        for pair in pairs:
            for end in pair:
                try:
                    end.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass


def request(url, method='GET', headers=None, body=None, timeout=60):
    data = None if body is None else json.dumps(body).encode()
    headers = {'Accept': 'application/json', **({'Content-Type': 'application/json'} if data else {}), **(headers or {})}
    with urllib.request.urlopen(urllib.request.Request(url, data, headers, method=method), timeout=timeout) as response:
        raw = response.read()
        return json.loads(raw) if raw[:1] in (b'{', b'[') else raw


def settled(read, wanted, seconds, what):
    """Waits until read() gives the wanted counts, twice in a row."""
    deadline, last = time.monotonic() + seconds, None
    while time.monotonic() < deadline:
        now = read()
        if now == last and all(now[key] >= count for key, count in wanted.items()):
            return now
        last = now
        time.sleep(2)
    raise RuntimeError(f'{what}: the scan stopped at {last}, not {wanted}')


class MediaBrowser:
    """Jellyfin or Emby with the library, through the class the other checks start it with."""

    def __init__(self, name, provider, server, library, extra):
        self.name, self.provider, self.server = name, provider, server
        self.library, self.extra = library, extra
        self.prefix = '/emby' if name == 'emby' else ''

    def call(self, method, path, body=None):
        for attempt in range(5):
            try:
                return self.server._request(method, path, body, use_token=True)[1]
            except TimeoutError:
                if attempt == 4:
                    raise
                time.sleep(2)

    def items(self, kinds, extra=''):
        return self.call('GET', f'/Users/{self.server.user_id}/Items?Recursive=true&IncludeItemTypes={kinds}'
                                f'&Limit=2000&Fields=MediaSources{extra}')['Items']

    def start(self):
        # The library's films come with the server's first start.
        self.server.start()
        options = {'EnableRealtimeMonitor': False, 'EnableChapterImageExtraction': False, 'EnableTrickplayImageExtraction': False,
                   'EnableInternetProviders': False,
                   'TypeOptions': [{'Type': kind, 'MetadataFetchers': [], 'ImageFetchers': []}
                                   for kind in ('Movie', 'Series', 'Season', 'Episode', 'MusicAlbum', 'MusicArtist', 'Audio')]}
        books = 'audiobooks' if self.name == 'emby' else 'books'
        for title, kind, folder in (('More films', 'movies', self.extra), ('Shows', 'tvshows', 'tv'), ('Music', 'music', 'music'),
                                    ('Books', books, 'books')):
            self.call('POST', f'/Library/VirtualFolders?name={urllib.parse.quote(title)}&collectionType={kind}&refreshLibrary=false',
                      {'LibraryOptions': {**options, 'EnableAudioResume': kind in ('music', books), 'PathInfos': [{'Path': str(self.library / folder)}]}})
        self.call('POST', '/Library/Refresh', {})
        counts = lambda: {kind: len(self.items(kind)) for kind in ('Movie', 'Episode', 'Audio')}
        settled(counts, {'Movie': 266, 'Episode': 5, 'Audio': 134}, 280, self.name)
        self.idle()

    def idle(self):
        deadline = time.monotonic() + 240
        while time.monotonic() < deadline:
            tasks = [task for task in self.call('GET', '/ScheduledTasks') if task.get('State') != 'Idle']
            if not tasks:
                return
            time.sleep(1)
        raise RuntimeError(f'{self.name} did not come to rest: ' + ', '.join(task.get('Name', '') for task in tasks))

    def describe(self, index):
        films = {item['Name']: item['Id'] for item in self.items('Movie')}
        songs = {item['Name']: item['Id'] for item in self.items('Audio')}
        made = self.call('POST', f'/Collections?Name={urllib.parse.quote(COLLECTION)}&Ids='
                         + ','.join(films[title] for title, _ in index['shelf']))
        time.sleep(3)
        self.idle()
        ids = ','.join(songs[title] for title in PLAYLIST_SONGS)
        listed = self.call('POST', f'/Playlists?Name={urllib.parse.quote(PLAYLIST)}&Ids={ids}&UserId={self.server.user_id}&MediaType=Audio')
        # The order a client gets that asks for none.
        listing = f"/Users/{self.server.user_id}/Items?ParentId={made['Id']}"
        settled(lambda: {'Shelf': len(self.call('GET', listing)['Items'])}, {'Shelf': len(index['shelf'])}, 60, 'the collection')
        inside = self.call('GET', listing)['Items']
        main = [item for item in self.items('Movie', '') if item['Name'] not in ('Quiet Ledger', 'Second Tide')]
        marks = {'marks': self.mark_openings()} if self.name == 'emby' else {}
        library = next(view['Id'] for view in self.call('GET', f'/Users/{self.server.user_id}/Views')['Items'] if view['Name'] == 'Movies')
        return {**marks, 'filmLibraryId': library, 'collectionId': made['Id'], 'collection': [item['Name'] for item in inside], 'playlistId': listed['Id'],
                'playlist': PLAYLIST_SONGS, 'films': len(main), 'token': self.server.token, 'userId': self.server.user_id,
                'user': self.server.username, 'password': self.server.password, 'api': self.server.base_url + self.prefix}

    def mark_openings(self):
        """Gives each cut of Twin Cuts an opening of its own, as Emby's detection would: it needs Emby Premiere."""
        film = next(item['Id'] for item in self.items('Movie') if item['Name'].startswith('Twin Cuts'))
        film = self.call('GET', f'/Users/{self.server.user_id}/Items/{film}')
        openings = {}
        self.halt()
        database = next(self.server.root.rglob('library.db'))
        with contextlib.closing(sqlite3.connect(database)) as library, library:
            for source in film['MediaSources']:
                cut = '2160p' if '2160' in source['Name'] else '1080p'
                start = 60 if cut == '2160p' else 200
                openings[cut] = [start, start + 40]
                library.execute('delete from Chapters3 where ItemId = ?', (int(source['ItemId']),))
                for row, (at, kind) in enumerate(((0, 0), (start, 1), (start + 40, 2))):
                    library.execute('insert into Chapters3 (ItemId, ChapterIndex, StartPositionTicks, Name, MarkerType) '
                                    'values (?, ?, ?, ?, ?)', (int(source['ItemId']), row, at * 10**7, f'Chapter {row + 1}', kind))
        self.resume()
        return openings

    port = property(lambda self: self.server.port)

    def halt(self):
        self.server.proc.terminate()
        self.server.proc.wait(timeout=60)

    def resume(self):
        arguments = self.server.proc.args
        self.server.proc = subprocess.Popen(arguments, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=self.environment(),
                                            start_new_session=True)
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            try:
                self.server._request('GET', f'/Users/{self.server.user_id}/Views', use_token=True)
                return
            except OSError:
                time.sleep(0.3)
        raise RuntimeError(f'{self.name} did not come back')

    def environment(self):
        nowhere = 'http://127.0.0.1:9'
        return os.environ | {'http_proxy': nowhere, 'https_proxy': nowhere, 'no_proxy': '127.0.0.1,localhost',
                             'XDG_CACHE_HOME': str(self.server.root / 'cache')}

    def stop(self):
        self.server.stop()


class Plex:
    name, provider = 'plex', 'spool.plex'

    def __init__(self, engine, library, extra):
        self.engine, self.library, self.extra = engine, library, extra
        self.container, self.volume = f'spool-393-plex-{os.getpid()}', f'spool-393-plex-{os.getpid()}'
        self.port = free_port()

    def run(self, *arguments, timeout=60, **options):
        return subprocess.run([self.engine, *arguments], check=True, timeout=timeout, capture_output=True, text=True, **options).stdout

    def call(self, path, method='GET'):
        return request(f'http://127.0.0.1:{self.port}{path}', method,
                       {'X-Plex-Client-Identifier': 'spool-live-library'}).get('MediaContainer', {})

    def quiet(self, path, method='GET'):
        return request(f'http://127.0.0.1:{self.port}{path}', method, {'X-Plex-Client-Identifier': 'spool-live-library'})

    def start(self):
        self.run('volume', 'create', self.volume)
        self.run('run', '--detach', '--pull=never', '--no-healthcheck', '--name', self.container, '--userns=keep-id', '--user', '0:0',
                 '--publish', f'127.0.0.1:{self.port}:32400', '--volume', f'{self.volume}:/config',
                 '--volume', f'{self.library}:/library:ro', '--env', f'PLEX_UID={os.getuid()}', '--env', f'PLEX_GID={os.getgid()}',
                 '--env', 'CHANGE_CONFIG_DIR_OWNERSHIP=false',
                 '--env', 'ALLOWED_NETWORKS=127.0.0.1/32,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16,169.254.0.0/16',
                 f'{plex.IMAGE}@{plex.DIGEST}')
        self.ready()
        sections = (('Films', '1', 'tv.plex.agents.movie', 'films'), ('More films', '1', 'tv.plex.agents.movie', self.extra),
                    ('Shows', '2', 'tv.plex.agents.series', 'tv'), ('Music', '8', 'tv.plex.agents.music', 'music'),
                    ('Books', '8', 'tv.plex.agents.music', 'books'))
        for title, kind, agent, folder in sections:
            for _ in range(3):
                if title in {entry['title'] for entry in self.call('/library/sections').get('Directory', [])}:
                    break
                self.run('exec', '--user', str(os.getuid()), '-e',
                         'PLEX_MEDIA_SERVER_APPLICATION_SUPPORT_DIR=/config/Library/Application Support',
                         '-e', 'LD_LIBRARY_PATH=/usr/lib/plexmediaserver', self.container,
                         '/usr/lib/plexmediaserver/Plex Media Scanner', '--add-section', title, '--type', kind, '--agent', agent,
                         '--location', f'/library/{folder}', '--lang', 'en-US')
        self.sections = {entry['title']: entry['key'] for entry in self.call('/library/sections')['Directory']}
        for title in ('Music', 'Books'):
            self.quiet(f'/library/sections/{self.sections[title]}/prefs?enableTrackOffsets=1', 'PUT')
        for key in self.sections.values():
            self.quiet(f'/library/sections/{key}/refresh')

        def counts():
            total = lambda kind, number: self.call(f'/library/sections/{self.sections[kind]}/all?type={number}'
                                                   '&X-Plex-Container-Start=0&X-Plex-Container-Size=0').get('totalSize', 0)
            busy = sum(job.get('type', '').startswith('library.') for job in self.call('/activities').get('Activity', []))
            return {'Movie': total('Films', 1), 'More': total('More films', 1), 'Episode': total('Shows', 4),
                    'Audio': total('Music', 10), 'Books': total('Books', 10), 'rest': -busy}
        settled(counts, {'Movie': 265, 'More': 1, 'Episode': 6, 'Audio': 134, 'Books': 2, 'rest': 0}, 600, 'plex')

    def ready(self):
        deadline = time.monotonic() + 240
        while time.monotonic() < deadline:
            try:
                identity = request(f'http://127.0.0.1:{self.port}/identity', timeout=5)['MediaContainer']
                # Until its plug-ins have started PMS holds every request for an item.
                if identity.get('version') == plex.VERSION and identity.get('startState') is None:
                    self.identity = identity['machineIdentifier']
                    return
            except (OSError, ValueError):
                pass
            time.sleep(1)
        raise RuntimeError('Plex did not become ready')

    def everything(self, kind, number):
        return self.call(f'/library/sections/{self.sections[kind]}/all?type={number}')['Metadata']

    def describe(self, index):
        # By file: a year before 1900 becomes part of the title.
        films = {re.sub(r' \(\d{4}\)$', '', Path(item['Media'][0]['Part'][0]['file']).parent.name): item
                 for item in self.everything('Films', 1)}
        # Files of different lengths are two films until somebody says otherwise.
        cuts = [item['ratingKey'] for item in self.everything('Films', 1) if 'Twin Cuts' in item['title']]
        self.quiet(f'/library/metadata/{cuts[0]}/merge?ids={cuts[1]}', 'PUT')
        songs = {item['title']: item['ratingKey'] for item in self.everything('Music', 10)}
        where = lambda keys: urllib.parse.quote(f"server://{self.identity}/com.plexapp.plugins.library/library/metadata/{','.join(keys)}", safe='')
        made = self.call(f"/library/collections?type=1&smart=0&sectionId={self.sections['Films']}&title={urllib.parse.quote(COLLECTION)}"
                         f"&uri={where([films[title]['ratingKey'] for title, _ in index['shelf']])}", 'POST')['Metadata'][0]
        listed = self.call(f"/playlists?type=audio&smart=0&title={urllib.parse.quote(PLAYLIST)}"
                           f"&uri={where([songs[title] for title in PLAYLIST_SONGS])}", 'POST')['Metadata'][0]
        inside = self.call(f"/library/collections/{made['ratingKey']}/children")['Metadata']
        # Downloads need a server that is signed in at plex.tv.
        return {'downloads': False, 'filmLibraryId': f"section:{self.sections['Films']}", 'collectionId': made['ratingKey'], 'collection': [item['title'] for item in inside], 'playlistId': listed['ratingKey'],
                'playlist': PLAYLIST_SONGS, 'films': len(self.everything('Films', 1)), 'token': '', 'userId': '', 'api': f'http://127.0.0.1:{self.port}'}

    def halt(self):
        self.run('stop', '--time', '20', self.container)

    def resume(self):
        self.run('start', self.container)
        self.ready()

    def stop(self):
        for command in (('rm', '--force', self.container), ('volume', 'rm', self.volume)):
            subprocess.run([self.engine, *command], check=False, timeout=60, capture_output=True)


def control(servers, proxies):
    """GET /<server>/<cut|restore|rate/BYTES|stop|start> for the selector."""
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            _, name, what, *rest = self.path.split('/')
            status = 200
            try:
                if name in proxies:
                    if what in ('cut', 'restore'):
                        proxies[name].cut(what == 'cut')
                    elif what == 'rate':
                        proxies[name].rate = int(rest[0])
                    elif what == 'drop':
                        proxies[name].drops = rest[0] == '1'
                    elif what == 'stop':
                        proxies[name].cut(True)
                        servers[name].halt()
                    elif what == 'start':
                        servers[name].resume()
                        proxies[name].cut(False)
            except (OSError, RuntimeError, subprocess.SubprocessError) as error:
                print(f'control {name} {what}: {type(error).__name__}', flush=True)
                status = 500
            self.send_response(status)
            self.send_header('Content-Length', '0')
            self.end_headers()
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return f'http://127.0.0.1:{server.server_port}'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--library', type=Path, required=True)
    parser.add_argument('--spool-tests', type=Path, required=True)
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--jellyfin-bin', type=Path)
    parser.add_argument('--emby-bin', type=Path)
    parser.add_argument('--plex-engine')
    parser.add_argument('--steps', default='')
    parser.add_argument('--log', type=Path, help="keep the selector's own output here, unredacted")
    parser.add_argument('--time-limit', type=float, default=1500)
    args = parser.parse_args()
    if args.emby_bin and args.plex_engine:
        parser.error('Emby runs in a namespace that a container cannot join')
    index = json.loads((args.library / 'index.json').read_text())
    if args.emby_bin:
        confine_to_loopback()
    report = {'passed': False, 'checks': []}
    servers, proxies = {}, {}
    with tempfile.TemporaryDirectory(prefix='spool-live-library-') as data:
        root = Path(data)
        try:
            if args.jellyfin_bin:
                user, password = throwaway_credentials()
                (root / 'jellyfin').mkdir()
                servers['jellyfin'] = MediaBrowser('jellyfin', 'spool.jellyfin', JellyfinTestServer(
                    root / 'jellyfin', str(args.jellyfin_bin.resolve()), args.library / 'films', username=user, password=password),
                    args.library, 'films-a')
            if args.emby_bin:
                (root / 'emby').mkdir()
                servers['emby'] = MediaBrowser('emby', 'spool.emby', EmbyTestServer(
                    root / 'emby', str(args.emby_bin.resolve()), args.library / 'films'), args.library, 'films-b')
            if args.plex_engine:
                servers['plex'] = Plex(args.plex_engine, args.library, 'films-b')
            described = []
            for name, server in servers.items():
                started = time.monotonic()
                server.start()
                about = server.describe(index)
                proxies[name] = Proxy(server.port)
                described.append({'name': name, 'provider': server.provider, 'origin': f'http://127.0.0.1:{proxies[name].port}', **about})
                print(f"{name}: ready after {time.monotonic() - started:.0f} s, {about['films']} films, "
                      f"collection of {len(about['collection'])}", flush=True)
            description = root / 'servers.json'
            description.write_text(json.dumps({'servers': described, 'control': control(servers, proxies)}))
            # No sound server and no display within reach, whatever mpv is told.
            nowhere = root / 'runtime'
            nowhere.mkdir(mode=0o700)
            env = {key: value for key, value in os.environ.items() if key not in ('DISPLAY', 'WAYLAND_DISPLAY', 'DBUS_SESSION_BUS_ADDRESS')}
            env |= {'XDG_RUNTIME_DIR': str(nowhere), 'PULSE_SERVER': f'unix:{nowhere}/none', 'PIPEWIRE_REMOTE': 'none', 'QT_QPA_PLATFORM': 'offscreen', 'SPOOL_LIVE_LIBRARY': str(description), 'SPOOL_LIVE_STEPS': args.steps, 'LC_ALL': 'C.UTF-8',
                                'NO_PROXY': '127.0.0.1,localhost', 'no_proxy': '127.0.0.1,localhost'}
            # Its own lines, as they come: a selector that hangs has said where.
            log = args.log.open('w') if args.log else None
            process = subprocess.Popen([str(args.spool_tests.resolve()), '--child', 'live-library'], env=env, stdout=subprocess.PIPE,
                                       stderr=subprocess.STDOUT, text=True, errors='replace')
            threading.Timer(args.time_limit, process.kill).start()
            for line in process.stdout:
                output = re.search(r'current-ao (\S+)', line)
                if output and output[1] not in ('null', 'unavailable'):
                    process.kill()
                    report['checks'].append(f'stopped: mpv opened the audio output {output[1]}')
                    print(report['checks'][-1], flush=True)
                if log:
                    log.write(line)
                    log.flush()
                if re.match(r'live-library |spool-test-', line):
                    report['checks'].append(redacted(line.rstrip(), 600))
                    print(report['checks'][-1], flush=True)
            report['passed'] = process.wait() == 0
        except (OSError, RuntimeError, KeyError, ValueError, subprocess.SubprocessError) as error:
            report['error'] = f'{type(error).__name__}: {redacted(str(error))}'
            print(report['error'], file=sys.stderr)
        finally:
            for server in servers.values():
                try:
                    server.stop()
                except (OSError, subprocess.SubprocessError):
                    pass
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    os._exit(0 if report['passed'] else 1)


if __name__ == '__main__':
    main()
