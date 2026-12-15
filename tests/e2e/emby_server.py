"""A disposable real Emby Server for the Emby suites, shaped like
jellyfin_latency_e2e.JellyfinTestServer so the shared harnesses take either.

The server is the pinned package from tests/e2e/emby-server.nix. No setting
tells Emby where to listen: it serves HTTP on every interface, answers server
discovery on UDP 7359 and, on any interface that takes multicast, listens for
SSDP on UDP 1900 even with DLNA off. So it runs only inside
confine_to_loopback()'s network namespace, whose one interface is loopback.
Loopback takes no multicast, so there Emby binds only its HTTP port and UDP
7359. start() refuses any other interface, and checks Emby's sockets once it
is up. Emby gets a private program-data directory, an administrator with
credentials made for this run, and one movies library with every metadata and
image fetcher off. Auto-update, UPnP port mapping and DLNA are off, and
outbound HTTP goes to a closed local port. No Premiere key is set.
"""

from __future__ import annotations

import ipaddress
import json
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import time
import urllib.error
import urllib.parse
import urllib.request

from jellyfin_latency_e2e import free_port, throwaway_credentials

SIOCGIFFLAGS, SIOCSIFFLAGS, IFF_UP = 0x8913, 0x8914, 0x1
IFREQ = struct.Struct('16sH22x')


def _interface_flags(control: socket.socket, name: str) -> int:
    import fcntl  # Linux only, like the server; the socket checks are portable.
    return IFREQ.unpack(fcntl.ioctl(control, SIOCGIFFLAGS, IFREQ.pack(name.encode(), 0)))[1]


def confine_to_loopback() -> None:
    """Move this process into new user and network namespaces whose one
    interface is loopback. What it starts afterwards (Emby, the proxies,
    spool-tests) inherits them and can reach nothing but each other. Call it
    before the process starts a thread. The process keeps its own uid; the
    processes it starts hold no privileges in the namespace."""
    import fcntl
    uid, gid = os.getuid(), os.getgid()
    try:
        os.unshare(os.CLONE_NEWUSER | os.CLONE_NEWNET)
        Path('/proc/self/setgroups').write_text('deny')
        Path('/proc/self/uid_map').write_text(f'{uid} {uid} 1')
        Path('/proc/self/gid_map').write_text(f'{gid} {gid} 1')
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as control:
            flags = _interface_flags(control, 'lo')
            fcntl.ioctl(control, SIOCSIFFLAGS, IFREQ.pack(b'lo', flags | IFF_UP))
    except OSError as error:
        raise RuntimeError('Emby runs only in a private network namespace, and this host refuses unprivileged '
                           f'user and network namespaces ({error.strerror})') from None


def outside_interfaces() -> list[str]:
    """Interfaces other than loopback that are up in this process's network
    namespace. A new namespace may hold tunnel devices; they stay down."""
    names = [line.split(':', 1)[0].strip() for line in Path('/proc/self/net/dev').read_text().splitlines()[2:]]
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as control:
        return [name for name in names if name != 'lo' and _interface_flags(control, name) & IFF_UP]


def _endpoint(field: str) -> tuple[ipaddress.IPv4Address | ipaddress.IPv6Address, int]:
    host, port = field.split(':')
    raw = bytes.fromhex(host)
    if len(raw) == 4:
        return ipaddress.IPv4Address(raw[::-1]), int(port, 16)
    address = ipaddress.IPv6Address(b''.join(raw[i:i + 4][::-1] for i in range(0, 16, 4)))
    return address.ipv4_mapped or address, int(port, 16)


def exposed_sockets(tables: dict[str, str], inodes: set[int], *, outside: bool) -> list[str]:
    """The sockets among inodes, from /proc/<pid>/net/<protocol> tables, that
    reach past loopback: bound beyond it while an outside interface is up, or
    connected to a peer that is not on it."""
    exposed = []
    for protocol, table in tables.items():
        for row in table.splitlines()[1:]:
            fields = row.split()
            if int(fields[9]) not in inodes:
                continue
            (local, local_port), (remote, remote_port) = _endpoint(fields[1]), _endpoint(fields[2])
            if (outside and not local.is_loopback) or not (remote.is_unspecified or remote.is_loopback):
                exposed.append(f'{protocol} {local}:{local_port} -> {remote}:{remote_port}')
    return exposed


def process_exposed_sockets(pid: int) -> list[str]:
    """exposed_sockets for one process of this network namespace."""
    if os.stat(f'/proc/{pid}/ns/net').st_ino != os.stat('/proc/self/ns/net').st_ino:
        return [f'process {pid} is in another network namespace']
    inodes = set()
    for descriptor in Path(f'/proc/{pid}/fd').iterdir():
        try:
            target = os.readlink(descriptor)
        except OSError:
            continue
        if target.startswith('socket:['):
            inodes.add(int(target[len('socket:['):-1]))
    tables = {protocol: Path(f'/proc/{pid}/net/{protocol}').read_text() for protocol in ('tcp', 'tcp6', 'udp', 'udp6')}
    return exposed_sockets(tables, inodes, outside=bool(outside_interfaces()))


class EmbyTestServer:
    kind = 'emby'

    def __init__(self, root: Path, emby_bin: str, media_dir: Path, *, username: str | None = None,
                 password: str | None = None) -> None:
        self.root = root
        self.emby_bin = emby_bin
        self.media_dir = media_dir
        generated = throwaway_credentials()
        self.username = username or generated[0]
        self.password = password or generated[1]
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
        if outside_interfaces():
            raise RuntimeError('Emby listens on every interface: start it inside confine_to_loopback()')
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
</ServerConfiguration>
""", encoding='utf-8')
        # The server checks for updates, plugins and its registration on start;
        # those requests go to a closed local port instead of failing slowly.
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
        # Emby keeps these in its database, so a seeded dlna.xml does nothing.
        # This stops its SSDP search for DLNA renderers. Its SSDP listener
        # still opens on any interface that takes multicast, which loopback
        # does not; discovery on UDP 7359 stays up inside the namespace.
        self._request('POST', '/System/Configuration/dlna',
                      {'EnablePlayTo': False, 'EnableServer': False, 'EnableDebugLog': False}, use_token=True)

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
        exposed = process_exposed_sockets(self.proc.pid)
        if exposed:
            raise RuntimeError('Emby reaches past loopback: ' + ', '.join(exposed))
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
        # Emby leads its own process group; its transcoders go with it.
        if self.proc is not None and self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
                try:
                    self.proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                    self.proc.wait(timeout=5)
            except ProcessLookupError:
                pass
        self.proc = None
        if self._log_file is not None:
            try:
                self._log_file.close()
            except OSError:
                pass
            self._log_file = None
