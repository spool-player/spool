#!/usr/bin/env bash
set -euo pipefail

APP_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=tools/lib/build-common.sh
source "$APP_ROOT/tools/lib/build-common.sh"
ensure_native_shell "$APP_ROOT" "$APP_ROOT/tools/package-macos-dmg.sh" "$@"
APP_VERSION="$(read_project_version "$APP_ROOT")"
BUILD_ROOT="${BUILD_ROOT:-$APP_ROOT/build/macos}"
APP_BUNDLE="${APP_BUNDLE:-$BUILD_ROOT/install/Spool.app}"
ARTIFACT_DIR="${ARTIFACT_DIR:-$APP_ROOT/dist}"

if [[ ! -d "$APP_BUNDLE" ]]; then
  echo "error: app bundle not found at $APP_BUNDLE" >&2
  exit 1
fi

# Apple Silicon and Intel DMGs ship side by side in one release, so name each
# for the architecture its binary actually carries rather than for the host
# that happened to build it.
APP_BINARY="$APP_BUNDLE/Contents/MacOS/Spool"
if [[ -z "${APP_ARCH:-}" ]]; then
  APP_ARCH="$(lipo -archs "$APP_BINARY" 2>/dev/null | tr ' ' '-')"
fi
if [[ -z "$APP_ARCH" ]]; then
  echo "error: could not determine the architecture of $APP_BINARY" >&2
  exit 1
fi
DMG_PATH="$ARTIFACT_DIR/Spool-${APP_VERSION}-macOS-${APP_ARCH}.dmg"

mkdir -p "$ARTIFACT_DIR"
rm -f "$DMG_PATH"

command -v create-dmg >/dev/null 2>&1 || {
  echo "error: create-dmg is required for macOS release packaging" >&2
  exit 1
}
create_dmg_args=(
  --volname "Spool"
  --window-pos 200 120
  --window-size 640 420
  --icon-size 96
  --app-drop-link 460 185
  --format "${DMG_FORMAT:-ULMO}"
)
if [[ "${CI:-}" == true ]]; then
  # Finder can retain the temporary image until hdiutil's two-minute detach
  # timeout expires on hosted runners. CI needs a reliable image, not Finder
  # window metadata.
  create_dmg_args+=(--skip-jenkins)
fi
# Match the backing image path in hdiutil info before selecting its whole disk.
clean_scratch_image() {
  local scratch_image="$1" device
  if ! device="$(hdiutil info | SPOOL_SCRATCH_IMAGE="$scratch_image" awk '
    /^image-path[[:space:]]*:/ {
      sub(/^image-path[[:space:]]*:[[:space:]]*/, "")
      matches = ($0 == ENVIRON["SPOOL_SCRATCH_IMAGE"])
    }
    matches && !found && $1 ~ /^\/dev\/disk[0-9]+$/ { print $1; found = 1 }
  ')"; then
    echo "warning: could not inspect disk image mounts" >&2
    return 0
  fi
  if [[ -n "$device" ]] && ! hdiutil detach "$device" -force >&2; then
    printf 'warning: could not detach scratch image %s\n' "$scratch_image" >&2
    return 0
  fi
  rm -f "$scratch_image"
}

artifact_path="$(cd "$ARTIFACT_DIR" && pwd -P)/${DMG_PATH##*/}"
create_dmg_log="$(mktemp "${TMPDIR:-/tmp}/spool-create-dmg.XXXXXXXX")"
trap 'rm -f "$create_dmg_log"' EXIT
max_attempts=3
for (( attempt = 1; attempt <= max_attempts; attempt++ )); do
  # create-dmg names its writable image rw.<pid>.<output filename>.
  create-dmg "${create_dmg_args[@]}" "$artifact_path" "$APP_BUNDLE" >"$create_dmg_log" 2>&1 &
  create_dmg_pid=$!
  create_dmg_status=0
  wait "$create_dmg_pid" || create_dmg_status=$?
  cat "$create_dmg_log" >&2
  if (( create_dmg_status == 0 )); then
    break
  fi

  # A late detach failure can still leave a valid image.
  if [[ -f "$DMG_PATH" ]] && hdiutil verify "$DMG_PATH" >/dev/null 2>&1; then
    printf 'warning: create-dmg exited %d but the image verifies; continuing\n' \
      "$create_dmg_status" >&2
    break
  fi

  if (( attempt == max_attempts )) || ! {
    grep -qxF 'hdiutil: create failed - Resource busy' "$create_dmg_log" ||
      { [[ ! -e "$DMG_PATH" ]] && grep -qE '^hdiutil: .*Resource busy$' "$create_dmg_log"; }
  }; then
    printf 'error: create-dmg failed with %d and produced no valid image\n' \
      "$create_dmg_status" >&2
    exit "$create_dmg_status"
  fi

  delay=$((attempt * 2))
  printf 'warning: hdiutil reported Resource busy; retrying create-dmg in %ds (attempt %d/%d)\n' \
    "$delay" "$((attempt + 1))" "$max_attempts" >&2
  clean_scratch_image "${artifact_path%/*}/rw.${create_dmg_pid}.${artifact_path##*/}"
  rm -f "$DMG_PATH"
  sleep "$delay"
done

printf '%s\n' "$DMG_PATH"
