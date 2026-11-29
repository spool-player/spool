#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
app="${1:?Pass the built Apple simulator Spool.app}"
platform="${SPOOL_APPLE_TEST_PLATFORM:-tvos}"
case "$platform" in
  tvos) runtime_name=tvOS; device_name='Apple TV 4K' ;;
  ios) runtime_name=iOS; device_name=iPhone ;;
  *) echo 'error: SPOOL_APPLE_TEST_PLATFORM must be ios or tvos' >&2; exit 2 ;;
esac
[[ "$(uname -s)" == Darwin ]] || { echo 'error: Apple TV simulator requires macOS/Xcode' >&2; exit 1; }
host_build="${SPOOL_DEVICE_HOST_BUILD_DIR:-$ROOT/build/macos/app}"
if [[ -z "${SPOOL_DEVICE_HOST_E2E:-}" ]]; then
  [[ -f "$host_build/native-spool-e2e-path.txt" ]] || {
    echo "error: missing native journey controller path in $host_build" >&2
    exit 1
  }
  read -r SPOOL_DEVICE_HOST_E2E <"$host_build/native-spool-e2e-path.txt"
fi
if [[ -z "${SPOOL_E2E_SPOOLET:-}" ]]; then
  [[ -f "$host_build/native-spoolet-path.txt" ]] || {
    echo "error: missing native spoolet path in $host_build" >&2
    exit 1
  }
  read -r SPOOL_E2E_SPOOLET <"$host_build/native-spoolet-path.txt"
fi
export SPOOL_DEVICE_HOST_E2E SPOOL_E2E_SPOOLET
export SPOOL_E2E_ISOLATED_DEVICE=1
exec python3 "$ROOT/tools/apple/smoke-simulator.py" "$platform" "$app" \
  "$ROOT/build/$platform/smoke" "${SPOOL_TVOS_TEST_BUILD_DIR:-$(dirname "$app")/../app}"
