#!/usr/bin/env bash

# Windows ships the interpreter as python only; every other platform here has
# python3. Resolve it once rather than assuming, and let the caller override.
MANIFEST_PYTHON="${MANIFEST_PYTHON:-$(command -v python3 || command -v python || true)}"
if [ -z "$MANIFEST_PYTHON" ]; then
  echo "error: python3 is required to read the build manifests" >&2
  exit 1
fi

# macOS ships a patch implementation with different fuzzy-hunk behavior.
# The Apple build installs GNU patch explicitly; use it for the same pinned
# source transformations that run on Linux, falling back elsewhere.
MANIFEST_PATCH="${MANIFEST_PATCH:-$(command -v gpatch || command -v patch || true)}"

manifest_source_field() {
  local manifest="$1"
  local source_name="$2"
  local field="$3"
  "$MANIFEST_PYTHON" -c '
import json
import sys
sys.stdout.reconfigure(newline="\n")

with open(sys.argv[1], encoding="utf-8") as handle:
    data = json.load(handle)
value = data["sources"][sys.argv[2]][sys.argv[3]]
print(value)
' "$manifest" "$source_name" "$field"
}

manifest_tool_field() {
  local manifest="$1"
  local tool_name="$2"
  local field="$3"
  "$MANIFEST_PYTHON" -c '
import json
import sys
sys.stdout.reconfigure(newline="\n")

with open(sys.argv[1], encoding="utf-8") as handle:
    data = json.load(handle)
print(data["tools"][sys.argv[2]][sys.argv[3]])
' "$manifest" "$tool_name" "$field"
}

manifest_json_array() {
  local manifest="$1"
  local key="$2"
  "$MANIFEST_PYTHON" -c '
import json
import sys
sys.stdout.reconfigure(newline="\n")

with open(sys.argv[1], encoding="utf-8") as handle:
    values = json.load(handle)
for key in sys.argv[2].split("."):
    values = values[key]
for value in values:
    print(value)
' "$manifest" "$key"
}

manifest_source_patches() {
  local manifest="$1"
  local source_name="$2"
  "$MANIFEST_PYTHON" -c '
import json
import sys
sys.stdout.reconfigure(newline="\n")

with open(sys.argv[1], encoding="utf-8") as handle:
    data = json.load(handle)
for patch in data["sources"][sys.argv[2]].get("patches", []):
    print(patch)
' "$manifest" "$source_name"
}

manifest_vendored_sources() {
  local manifest="$1"
  local source_name="$2"
  "$MANIFEST_PYTHON" -c '
import json
import sys
sys.stdout.reconfigure(newline="\n")

with open(sys.argv[1], encoding="utf-8") as handle:
    data = json.load(handle)
sources = data["sources"][sys.argv[2]].get("vendoredSources", {})
for path, source in sources.items():
    print(path, source["url"], source["sha256"], sep="\t")
' "$manifest" "$source_name"
}

verify_sha256() {
  local file="$1"
  local expected="$2"
  local actual
  actual="$(sha256sum "$file" | cut -d' ' -f1)"
  if [[ "$actual" != "$expected" ]]; then
    echo "error: checksum mismatch for $file" >&2
    echo "  expected: $expected" >&2
    echo "  actual:   $actual" >&2
    return 1
  fi
}

# download_root ROOT
#
# Where verified archives are kept: SPOOL_DOWNLOAD_DIR, which the Nix shells
# point at one directory for every worktree outside CI, else the tree's own
# build/downloads. Every archive is checked against its pin before use, and
# names in it carry the pin, so worktrees on different pins never replace
# each other's archive.
download_root() {
  printf '%s\n' "${SPOOL_DOWNLOAD_DIR:-$1/build/downloads}"
}

download_verified() {
  local url="$1"
  local expected="$2"
  local destination="$3"
  # Several worktrees may fetch the same archive at once: each downloads to
  # its own name and renames the verified file into place.
  local partial="$destination.part-$$"

  mkdir -p "$(dirname "$destination")"
  # Partial downloads that an interrupted fetch left behind.
  find "$(dirname "$destination")" -maxdepth 1 -name '*.part-*' -mmin +1440 -delete 2>/dev/null || true
  if [[ -f "$destination" ]] \
      && verify_sha256 "$destination" "$expected" >/dev/null 2>&1; then
    return 0
  fi

  # Upstream release hosts fail transiently (5xx, or 618 for an expired signed
  # redirect) and sometimes serve an error page with 200. Retry both with
  # backoff; the pin still decides what is accepted.
  local attempt attempts="${SPOOL_DOWNLOAD_ATTEMPTS:-4}" delay="${SPOOL_DOWNLOAD_RETRY_DELAY:-5}"
  rm -f "$destination"
  for (( attempt = 1; ; attempt++ )); do
    rm -f "$partial"
    if curl -L --fail --connect-timeout 30 --retry 2 --retry-all-errors -o "$partial" "$url" \
        && verify_sha256 "$partial" "$expected"; then
      mv -f "$partial" "$destination"
      return 0
    fi
    rm -f "$partial"
    (( attempt < attempts )) || return 1
    echo "warning: download attempt $attempt/$attempts failed; retrying in ${delay}s" >&2
    sleep "$delay"
    delay=$(( delay * 2 ))
  done
}

extract_verified_source() {
  local archive="$1"
  local expected="$2"
  local destination="$3"
  local marker="$destination/.jellyfin-source-sha256"

  if [[ -f "$marker" ]] && [[ "$(<"$marker")" == "$expected" ]]; then
    return 0
  fi

  rm -rf "$destination"
  mkdir -p "$destination"
  tar -xf "$archive" -C "$destination" --strip-components=1
  printf '%s\n' "$expected" >"$marker"
}

prepare_manifest_source() {
  local root="$1"
  local manifest="$2"
  local source_name="$3"
  local destination="$4"
  local url sha archive patch

  url="$(manifest_source_field "$manifest" "$source_name" url)"
  sha="$(manifest_source_field "$manifest" "$source_name" sha256)"
  archive="$(download_root "$root")/$source_name-$sha.archive"

  download_verified "$url" "$sha" "$archive"
  extract_verified_source "$archive" "$sha" "$destination"

  while IFS= read -r patch; do
    [[ -n "$patch" ]] || continue
    if ! "$MANIFEST_PATCH" -d "$destination" -p1 --dry-run --reverse --silent \
        <"$root/$patch" >/dev/null 2>&1; then
      "$MANIFEST_PATCH" -d "$destination" -p1 <"$root/$patch"
    fi
  done < <(manifest_source_patches "$manifest" "$source_name")
}

# The toolchain manifest is the single source of truth for the Qt and FFmpeg
# versions every platform builds against. Read a dotted path out of it, e.g.
# `toolchain_field "$ROOT" ffmpeg.url`.
toolchain_field() {
  local root="$1"
  local path="$2"
  "$MANIFEST_PYTHON" -c '
import json
import sys
sys.stdout.reconfigure(newline="\n")

with open(sys.argv[1] + "/tools/manifests/toolchain.json", encoding="utf-8") as handle:
    value = json.load(handle)
for key in sys.argv[2].split("."):
    value = value[key]
print(" ".join(value) if isinstance(value, list) else value)
' "$root" "$path"
}

toolchain_qt_sources_url() {
  local root="$1"
  local archive_field="${2:-qt.archiveBaseUrl}"
  printf '%s/%s/%s/submodules\n' \
    "$(toolchain_field "$root" "$archive_field")" \
    "$(toolchain_field "$root" qt.series)" \
    "$(toolchain_field "$root" qt.version)"
}

# FFmpeg is pinned centrally rather than repeated per platform, so the cross
# builds fetch it straight from the toolchain manifest.
prepare_toolchain_ffmpeg() {
  local root="$1"
  local destination="$2"
  local url sha archive

  url="$(toolchain_field "$root" ffmpeg.url)"
  sha="$(toolchain_field "$root" ffmpeg.sha256)"
  archive="$(download_root "$root")/ffmpeg-$sha.archive"

  download_verified "$url" "$sha" "$archive"
  extract_verified_source "$archive" "$sha" "$destination"
}
