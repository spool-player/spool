#!/usr/bin/env bash
# Makes build/linux-release/mpv-prefix a copy of the shared libmpv for this
# checkout's mpv commit, building it once per key. The #native shell runs this
# on entry so that `cmake --preset linux-dev` finds libmpv in a fresh worktree.
# It does nothing when the store is off or mpv/ has local edits:
# build-linux-release.sh then builds mpv inside the tree.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=tools/lib/build-common.sh
source "$ROOT/tools/lib/build-common.sh"
# shellcheck source=tools/lib/prereq-cache.sh
source "$ROOT/tools/lib/prereq-cache.sh"
ensure_native_shell "$ROOT" "$ROOT/tools/native-mpv.sh" "$@"

prereq_cache_locate linux-mpv 2>/dev/null || exit 0
mkdir -p "$ROOT/build/linux-release"
log="$ROOT/build/linux-release/mpv-store.log"
# The build goes to the log; waiting for another worktree and building are
# reported on the terminal.
store_native_mpv_logged() {
  echo "Building the shared libmpv for this mpv commit (log: $log)" >&2
  store_native_mpv "$@" >"$log" 2>&1
}
prereq_cache_ensure --sync "$ROOT/build/linux-release/mpv-prefix" \
  store_native_mpv_logged "$ROOT/mpv" "$ROOT/build/linux-release/mpv" linux
