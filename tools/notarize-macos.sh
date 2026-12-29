#!/usr/bin/env bash
set -euo pipefail
exec python3 "$(dirname "$0")/notarize-macos.py" "${1:?usage: notarize-macos.sh DMG}"
