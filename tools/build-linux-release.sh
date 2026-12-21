#!/usr/bin/env bash
set -euo pipefail

APP_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=tools/lib/build-common.sh
source "$APP_ROOT/tools/lib/build-common.sh"
# shellcheck source=tools/lib/prereq-cache.sh
source "$APP_ROOT/tools/lib/prereq-cache.sh"
ensure_native_shell "$APP_ROOT" "$APP_ROOT/tools/build-linux-release.sh" "$@"
MPV_SRC="${MPV_SRC:-$APP_ROOT/mpv}"
BUILD_ROOT="${BUILD_ROOT:-$APP_ROOT/build/linux-release}"
MPV_BUILD="${MPV_BUILD:-$BUILD_ROOT/mpv}"
MPV_PREFIX="${MPV_PREFIX:-$BUILD_ROOT/mpv-prefix}"
APP_BUILD="${APP_BUILD:-$BUILD_ROOT/app}"
APP_INSTALL="${APP_INSTALL:-$BUILD_ROOT/install}"

setup_native_ccache "$APP_ROOT"
mkdir -p "$APP_BUILD"

native_mpv_prefix "$MPV_SRC" "$MPV_BUILD" "$MPV_PREFIX" linux

append_colon_path PKG_CONFIG_PATH "$MPV_PREFIX/lib/pkgconfig"
while IFS= read -r pc_dir; do
  append_colon_path PKG_CONFIG_PATH "$pc_dir"
done < <(find "$MPV_PREFIX/lib" -path '*/pkgconfig/mpv.pc' -exec dirname {} \;)

configure=(
  "$APP_ROOT" "$APP_BUILD"
  -DCMAKE_BUILD_TYPE=Release
  -DSPOOL_WEBOS=OFF
  -DSPOOL_DEV_BUILD=OFF
  -DSPOOL_PROVIDER_SOURCES="${SPOOL_PROVIDER_SOURCES:-open}"
  -DSPOOL_PROVIDER_OVERRIDES="${SPOOL_PROVIDER_OVERRIDES:-}"
  -DCMAKE_PREFIX_PATH="$MPV_PREFIX${CMAKE_PREFIX_PATH:+;$CMAKE_PREFIX_PATH}"
  -DCMAKE_INSTALL_PREFIX="$APP_INSTALL"
)
if [[ "${1:-}" == --tests-only ]]; then
  cmake_configure_app "${configure[@]}"
  jobs="$(recommended_parallel_jobs)"
  cmake --build "$APP_BUILD" --parallel "$jobs" --target spool-tests
  exit 0
fi

rm -rf "$APP_INSTALL"
mkdir -p "$APP_INSTALL"
cmake_build_app "${configure[@]}"
stage_elf_shared_library "$MPV_PREFIX/lib/libmpv.so*" "$APP_INSTALL/lib" "${READELF:-readelf}" >/dev/null

printf '%s\n' "$APP_INSTALL/bin/spool"
