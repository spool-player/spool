#!/usr/bin/env python3
"""Check package overrides before any webOS phase can remove a directory."""
import os
from pathlib import Path
import sys


def shared(path):
    # The component lock directory exists even before an entry gets its marker.
    for parent in (path, *path.parents):
        if (parent / '.spool-prereq.json').exists() or (parent / '.locks').is_dir():
            return True
    return False


def check_sdk(value):
    sdk = Path(value).resolve()
    layout = 'arm-webos-linux-gnueabi_sdk-buildroot'
    if sdk.name == layout and not (sdk / '.spool-prereq.json').exists():
        if os.access(sdk / 'bin/arm-webos-linux-gnueabi-gcc', os.X_OK):
            return  # Already restored, including a read-only shared SDK.
        if not shared(sdk) and (not sdk.exists() or (sdk.is_dir() and not any(sdk.iterdir()))):
            return
    sys.exit(f'error: refusing WEBOS_SDK_ROOT={value}; expected an empty or restored webos-sdk/{layout}')


phase = sys.argv[1]
if phase == 'heaptrack':
    paths = ['HEAPTRACK_BUILD_ROOT']
else:
    check_sdk(os.environ['WEBOS_SDK_ROOT'])
    paths = ['MPV_BUILD' if os.environ.get('MPV_BUILD') else 'MPV_SRC', 'WEBOS_STAGE_DIR', 'WEBOS_DEBUG_DIR']
    if phase == 'all' and os.environ.get('SPOOL_WEBOS_DEPENDENCIES_READY') != '1':
        paths.extend(['STREAMING_BUILD_DIR', 'FFMPEG_SRC_DIR', 'FFMPEG_BUILD_DIR', 'QCORO_BUILD_DIR',
                      'WEBOS_NATIVE_BUILD_ROOT', 'QT6_HOST_PREFIX', 'QT6_PREFIX'])
for name in paths:
    value = os.environ.get(name)
    if value and shared(Path(value).resolve()):
        sys.exit(f'error: refusing {name}={value}; expected a private build directory outside the prerequisite cache')
