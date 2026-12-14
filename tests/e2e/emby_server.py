"""A disposable real Emby Server for the Emby suites, shaped like
jellyfin_latency_e2e.JellyfinTestServer so the shared harnesses take either.

The server is the pinned package from tests/e2e/emby-server.nix. It runs in a
private program-data directory on a loopback port, finishes its startup wizard
with one administrator, and scans one movies library with every metadata and
image fetcher off, so nothing reaches the network. No Premiere key is set.
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import time
import urllib.error
import urllib.parse
import urllib.request

from jellyfin_latency_e2e import free_port

USER = 'spool-fixture'
PASSWORD = 'spool-fixture-password'


class EmbyTestServer:
    kind = 'emby'

    def __init__(self, root: Path, emby_bin: str, media_dir: Path, *, username: str = USER,
                 password: str = PASSWORD) -> None:
        self.root = root
        self.emby_bin = emby_bin
        self.media_dir = media_dir
        self.username = username
        self.password = password
        self.port = free_port()
        self.proc: subprocess.Popen | None = None
        self.token = ''
        self.user_id = ''
        self.item_id = ''
        self.media_source_id = ''
        self.media_size_bytes = 0
        self.media_bitrate_bps = 0
        self.server_version = ''
        self.log_path = root / 'emby-stdout.log'
        self._log_file = None

    @property
    def base_url(self) -> str:
        return f'http://127.0.0.1:{self.port}'

    def _authorization(self, *, use_token: bool) -> str:
        value = 'MediaBrowser Client="spool-e2e", Device="harness", DeviceId="spool-e2e-harness", Version="1.0"'
        if use_token and self.token:
            value += f', Token="{self.token}"'
        return value

    def _request(self, method: str, path: str, body: dict | list | None = None, *, use_token: bool = False,
                 timeout: float = 15):
        headers = {'X-Emby-Authorization': self._authorization(use_token=use_token)}
        if use_token and self.token:
            headers['X-Emby-Token'] = self.token
        data = None
        if body is not None:
            data = json.dumps(body).encode()
            headers['Content-Type'] = 'application/json'
        request = urllib.request.Request(f'{self.base_url}/emby{path}', data=data, headers=headers, method=method)
        with urllib.request.urlopen(request, timeout=timeout) as response:
            raw = response.read()
            payload = json.loads(raw) if raw and 'json' in response.headers.get('Content-Type', '') else raw
            return response.status, payload

    def start(self) -> dict:
        started = time.monotonic()
        data = self.root / 'emby-data'
        (data / 'config').mkdir(parents=True, exist_ok=True)
        # Read on first start; the server fills in the rest of its defaults.
        (data / 'config' / 'system.xml').write_text(f"""<?xml version="1.0"?>
<ServerConfiguration xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance" xmlns:xsd="http://www.w3.org/2001/XMLSchema">
  <EnableAutoUpdate>false</EnableAutoUpdate>
  <EnableUPnP>false</EnableUPnP>
  <PublicPort>{self.port}</PublicPort>
  <HttpServerPortNumber>{self.port}</HttpServerPortNumber>
  <PublicHttpsPort>{free_port()}</PublicHttpsPort>
  <HttpsPortNumber>{free_port()}</HttpsPortNumber>
  <EnableHttps>false</EnableHttps>
  <EnableRemoteAccess>false</EnableRemoteAccess>
  <LocalNetworkAddresses><string>127.0.0.1</string></LocalNetworkAddresses>
</ServerConfiguration>
""", encoding='utf-8')
        # Every outbound request goes to a closed loopback port: the server
        # checks for updates, plugins and its registration on start.
        nowhere = 'http://127.0.0.1:9'
        env = os.environ | {'XDG_CACHE_HOME': str(data / 'cache'), 'http_proxy': nowhere, 'https_proxy': nowhere,
                            'HTTP_PROXY': nowhere, 'HTTPS_PROXY': nowhere, 'all_proxy': nowhere,
                            'no_proxy': '127.0.0.1,localhost', 'NO_PROXY': '127.0.0.1,localhost'}
        self._log_file = self.log_path.open('w+b')
        self.proc = subprocess.Popen([self.emby_bin, '-programdata', str(data), '-restartexitcode', '3'],
                                     stdout=self._log_file, stderr=subprocess.STDOUT, env=env,
                                     start_new_session=True)
        deadline = time.monotonic() + 90.0
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f'Emby exited prematurely (code {self.proc.returncode})')
            try:
                status, info = self._request('GET', '/System/Info/Public', timeout=3)
                if status == 200 and isinstance(info, dict) and info.get('Version'):
                    self.server_version = str(info['Version'])
                    break
            except (OSError, ValueError):
                pass
            time.sleep(0.2)
        else:
            raise RuntimeError('Emby failed to become ready within 90s')

        self._request('POST', '/Startup/Configuration',
                      {'UICulture': 'en-US', 'MetadataCountryCode': 'US', 'PreferredMetadataLanguage': 'en'})
        self._request('GET', '/Startup/User')
        self._request('POST', '/Startup/User', {'Name': self.username, 'Password': self.password})
        self._request('POST', '/Startup/RemoteAccess', {'EnableRemoteAccess': False, 'EnableAutomaticPortMapping': False})
        self._request('POST', '/Startup/Complete', {})
        _, auth = self._request('POST', '/Users/AuthenticateByName', {'Username': self.username, 'Pw': self.password})
        self.token = str(auth['AccessToken'])
        self.user_id = str(auth['User']['Id'])

        self._request('POST', '/Library/VirtualFolders?name=Movies&collectionType=movies&refreshLibrary=true', {
            'LibraryOptions': {
                'PathInfos': [{'Path': str(self.media_dir)}],
                'EnableRealtimeMonitor': False,
                'EnableChapterImageExtraction': False,
                'ExtractChapterImagesDuringLibraryScan': False,
                'DownloadImagesInAdvance': False,
                'TypeOptions': [{'Type': 'Movie', 'MetadataFetchers': [], 'ImageFetchers': []}],
            }}, use_token=True)

        scan_deadline = time.monotonic() + 60.0
        next_refresh = time.monotonic() + 10.0
        while time.monotonic() < scan_deadline:
            if time.monotonic() >= next_refresh:
                try:
                    self._request('POST', '/Library/Refresh', {}, use_token=True)
                except OSError:
                    pass
                next_refresh = time.monotonic() + 10.0
            _, items = self._request(
                'GET', f'/Users/{self.user_id}/Items?Recursive=true&IncludeItemTypes=Movie&Fields=MediaSources',
                use_token=True)
            found = items.get('Items') or []
            sources = (found[0].get('MediaSources') or []) if found else []
            if sources and sources[0].get('Size') and (sources[0].get('Bitrate') or
                                                        time.monotonic() + 30.0 >= scan_deadline):
                self.item_id = str(found[0]['Id'])
                self.media_source_id = str(sources[0]['Id'])
                self.media_size_bytes = int(sources[0]['Size'])
                self.media_bitrate_bps = int(sources[0].get('Bitrate') or 0)
                break
            time.sleep(0.25)
        else:
            raise RuntimeError('Emby failed to scan the fixture movie')
        return {
            'version': self.server_version,
            'boot_and_scan_seconds': round(time.monotonic() - started, 3),
            'media_size_bytes': self.media_size_bytes,
            'media_bitrate_bps': self.media_bitrate_bps,
        }

    def make_first_playlist(self) -> None:
        """Emby 4.10.2.0 fails the first playlist made on a fresh server about one
        time in ten (AddToPlaylist: "FOREIGN KEY constraint failed", HTTP 500);
        later ones succeed. Make that one, so a check that adds to a playlist
        meets a server that has made one before, as every server in use has.
        It adds a Playlists view, so only checks that make playlists call it."""
        playlist = urllib.parse.urlencode({'Name': 'Fixture playlist', 'Ids': self.item_id, 'UserId': self.user_id})
        for attempt in range(5):
            try:
                self._request('POST', f'/Playlists?{playlist}', use_token=True)
                return
            except urllib.error.HTTPError as error:
                if error.code != 500 or attempt == 4:
                    raise
                time.sleep(0.5)

    def direct_stream_path(self) -> str:
        return f'/emby/Videos/{self.item_id}/stream?static=true&mediaSourceId={self.media_source_id}'

    def auth_header_field(self) -> str:
        return f'X-Emby-Token: {self.token}'

    def stop(self) -> None:
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        self.proc = None
        if self._log_file is not None:
            try:
                self._log_file.close()
            except OSError:
                pass
            self._log_file = None
