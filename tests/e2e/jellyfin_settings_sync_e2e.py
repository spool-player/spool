#!/usr/bin/env python3
"""Settings Sync between two installs through the bundled provider and a
disposable Jellyfin server, or an Emby one with --emby-bin.

The live-jellyfin-settings-sync (live-emby-settings-sync) selector signs two installs in as the same user
with different device ids. A portable setting, the audio chain library and a
chain deletion must reach the other install, output stacks must stay with
their device, and no stored document may carry a credential.

On failure it prints the failing stage, the selector's step and require lines,
and a redacted tail of the server log. Nothing else from either process is shown.
"""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

from jellyfin_latency_e2e import JellyfinTestServer, generate_high_bitrate_movie, throwaway_credentials
from jellyfin_live_tv_e2e import Stage, log_tail, redact

SELECTOR_LINE = re.compile(
    r'^(settings-sync step: .*|settings-sync documents: .*|spool-test-require: .*|SKIP: .*|live settings sync ok)$')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    servers = parser.add_mutually_exclusive_group(required=True)
    servers.add_argument('--jellyfin-bin', type=Path)
    servers.add_argument('--emby-bin', type=Path)
    parser.add_argument('--spool-tests', required=True, type=Path)
    parser.add_argument('--report', required=True, type=Path)
    parser.add_argument('--time-limit', type=float, default=240.0, help='seconds for the whole run')
    args = parser.parse_args()
    deadline = time.monotonic() + args.time_limit
    kind = 'emby' if args.emby_bin else 'jellyfin'
    server_bin = args.emby_bin or args.jellyfin_bin
    report = {'feature': 'settings-sync', 'server': kind, 'passed': False, 'stage': 'prerequisites'}
    selector_lines = []
    tail = []
    server = None
    try:
        ffmpeg = shutil.which('ffmpeg')
        if not ffmpeg or not server_bin.is_file() or not args.spool_tests.is_file():
            raise Stage('a required executable is missing')
        if kind == 'emby':
            # Everything from here on shares Emby's loopback-only namespace.
            from emby_server import confine_to_loopback
            try:
                confine_to_loopback()
            except RuntimeError as error:
                raise Stage(str(error)) from None
        with tempfile.TemporaryDirectory(prefix=f'spool-{kind}-settings-sync-') as data:
            try:
                root = Path(data)
                media = root / 'movies'
                generate_high_bitrate_movie(ffmpeg, media / 'Settings Sync Fixture (2026).mkv', duration_s=2,
                                            video_mbps=1)
                report['stage'] = 'server-startup'
                if kind == 'emby':
                    from emby_server import EmbyTestServer
                    server_type = EmbyTestServer
                else:
                    server_type = JellyfinTestServer
                username, password = throwaway_credentials()
                server = server_type(root, str(server_bin.resolve()), media, username=username, password=password)
                server.start()
                report['serverVersion'] = server.server_version

                report['stage'] = 'app-settings-sync-contract'
                env = os.environ | {
                    f'SPOOL_LIVE_{kind.upper()}': server.base_url,
                    'SPOOL_LIVE_USER': server.username,
                    'SPOOL_LIVE_PASSWORD': server.password,
                    'QT_QPA_PLATFORM': 'offscreen',
                    'NO_PROXY': '127.0.0.1,localhost',
                    'no_proxy': '127.0.0.1,localhost',
                }
                remaining = max(10.0, deadline - time.monotonic())
                result = subprocess.run([str(args.spool_tests.resolve()), f'live-{kind}-settings-sync'], env=env,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=min(150.0, remaining),
                                        text=True, errors='replace')
                # Only the selector's own step and require lines; never its logs.
                selector_lines = [line for line in result.stdout.splitlines() if SELECTOR_LINE.match(line)]
                report['selectorExitCode'] = result.returncode
                report['steps'] = [line[len('settings-sync step: '):] for line in selector_lines
                                   if line.startswith('settings-sync step: ')]
                documents = [line for line in selector_lines if line.startswith('settings-sync documents: ')]
                if documents:
                    report['maxDocuments'] = int(documents[0].rsplit(' ', 1)[1])
                if result.returncode != 0:
                    raise Stage('the selector failed')
                report['passed'] = True
                report['stage'] = 'done'
            finally:
                # The log and the server go before their directory does.
                if server is not None:
                    if not report['passed']:
                        tail = [line.replace(server.password, '<redacted>').replace(server.username, '<user>')
                                for line in log_tail(server.log_path)]
                    try:
                        server.stop()
                    except Exception:
                        pass
    except (OSError, RuntimeError, ValueError, Stage, subprocess.SubprocessError) as error:
        report['error'] = redact(str(error)) if isinstance(error, Stage) else type(error).__name__
    report['seconds'] = round(time.monotonic() - deadline + args.time_limit, 1)
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    if report['passed']:
        print(f"settings sync passed against {kind.capitalize()} {report.get('serverVersion', '?')} "
              f"({report.get('maxDocuments', '?')} documents) in {report['seconds']} s")
        return 0
    print(f"settings sync failed at {report['stage']}: {report.get('error', '')}", file=sys.stderr)
    for line in selector_lines:
        print('  ' + redact(line), file=sys.stderr)
    for line in tail:
        print('  server: ' + line, file=sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main())
