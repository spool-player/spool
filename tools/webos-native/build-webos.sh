#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
usage() {
  echo "Usage: $0 [all|fetch|qt-host|qt-target|dependencies|app|stage|package]"
}
if (( $# > 1 )); then
  usage >&2
  exit 2
fi
PHASE="${1:-all}"
case "$PHASE" in
  -h|--help) usage; exit 0 ;;
  all|fetch|qt-host|qt-target|dependencies|app|stage|package) ;;
  *) usage >&2; exit 2 ;;
esac
TOOLS_ROOT="${WEBOS_TOOLS_ROOT:-$ROOT/tools/webos-native}"
# shellcheck source=tools/lib/manifest-sources.sh
source "$ROOT/tools/lib/manifest-sources.sh"
# shellcheck source=tools/lib/prereq-cache.sh
source "$ROOT/tools/lib/prereq-cache.sh"
SDK_ROOT="${WEBOS_SDK_ROOT:-$ROOT/build/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot}"
QT_BUILD_TAG="$(toolchain_field "$ROOT" qt.series)"
QT_BUILD_TAG="${QT_BUILD_TAG//./}"


fetch_toolchain_ffmpeg() {
  local version url sha
  version="$(toolchain_field "$ROOT" ffmpeg.version)"
  url="$(toolchain_field "$ROOT" ffmpeg.url)"
  sha="$(toolchain_field "$ROOT" ffmpeg.sha256)"
  download_verified "$url" "$sha" "$(download_root "$ROOT")/ffmpeg-$version-$sha.tar.xz"
}

run_phase() {
  local phase="$1"
  case "$phase" in
    fetch)
      "$TOOLS_ROOT/build-qt6.sh" fetch
      "$TOOLS_ROOT/build-third-party.sh" fetch
      "$TOOLS_ROOT/build-curl.sh" fetch
      "$TOOLS_ROOT/build-qcoro.sh" fetch
      fetch_toolchain_ffmpeg
      ;;
    qt-host)
      "$TOOLS_ROOT/build-qt6.sh" host
      ;;
    qt-target)
      WEBOS_SDK_ROOT="$SDK_ROOT" "$TOOLS_ROOT/restore-toolchain.sh"
      "$TOOLS_ROOT/build-curl.sh" build
      QT_STATIC="${QT_STATIC:-1}" "$TOOLS_ROOT/build-qt6.sh" target
      ;;
    dependencies)
      WEBOS_SDK_ROOT="$SDK_ROOT" "$TOOLS_ROOT/restore-toolchain.sh"
      "$TOOLS_ROOT/build-third-party.sh" build
      "$TOOLS_ROOT/build-curl.sh" build
      QT_STATIC="${QT_STATIC:-1}" "$TOOLS_ROOT/build-qcoro.sh" build
      "$TOOLS_ROOT/build-ffmpeg.sh"
      ;;
    app|stage|package)
      "$ROOT/build-ipk.sh" "$phase"
      ;;
    *)
      echo "unknown webOS build phase: $phase" >&2
      exit 2
      ;;
  esac
}

# use_webos_deps DIR
#
# Points every phase at one dependency tree: the SDK, whose sysroot receives
# the private libraries and FFmpeg, host and static target Qt side by side
# (target Qt finds host Qt by relative path), and the meson cross file.
use_webos_deps() {
  local deps="$1"
  SDK_ROOT="$deps/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot"
  export WEBOS_SDK_ROOT="$SDK_ROOT"
  export WEBOS_SDK_PARENT="$deps/webos-sdk"
  export QT6_HOST_PREFIX="$deps/qt6-$QT_BUILD_TAG-host-install"
  export QT6_PREFIX="$deps/qt6-$QT_BUILD_TAG-target-static-install"
  export WEBOS_CROSS_FILE="$deps/webos.cross.ini"
}

# build_webos_deps DEST: the dependency phases, installing into DEST.
build_webos_deps() {
  local phase
  use_webos_deps "$1"
  for phase in fetch qt-host qt-target dependencies; do
    echo
    echo ">>> webOS phase: $phase"
    run_phase "$phase"
  done
  cp "${WEBOS_NATIVE_BUILD_ROOT:-$ROOT/build/webos-thirdparty-build}/webos.cross.ini" "$WEBOS_CROSS_FILE"
}

if [[ "$PHASE" == "all" ]]; then
  phases=(app stage package)
  if [[ "${SPOOL_WEBOS_DEPENDENCIES_READY:-0}" == 1 ]]; then
    :
  elif prereq_cache_locate webos-deps; then
    # Built once per key for every worktree; see tools/lib/prereq_cache.py.
    prereq_cache_ensure --in-place build_webos_deps
    use_webos_deps "$PREREQ_DIR"
    # The app phase builds libdovi from this worktree's copy of its source.
    "$TOOLS_ROOT/build-third-party.sh" fetch
  else
    phases=(fetch qt-host qt-target dependencies "${phases[@]}")
  fi
  for phase in "${phases[@]}"; do
    echo
    echo ">>> webOS phase: $phase"
    run_phase "$phase"
  done
else
  run_phase "$PHASE"
fi
