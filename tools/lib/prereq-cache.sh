#!/usr/bin/env bash
# Shared, content-addressed store for build prerequisites (libmpv, Qt, FFmpeg,
# SDKs): one entry per component and input key, built once and then reused by
# every worktree. tools/lib/prereq_cache.py computes the keys and documents
# the layout; tools/prereq-cache.sh lists, prunes and verifies the store.
#
# Source this file; it defines functions only.
#
#   if prereq_cache_locate linux-mpv; then
#     prereq_cache_ensure build_fn args...   # build_fn args... DEST on a miss
#     use "$PREREQ_DIR"
#   else
#     build into the worktree as before      # store off, or inputs unkeyable
#   fi
#
# Call prereq_cache_ensure as a plain statement, never as the condition of an
# if, ||, && or !: bash ignores set -e inside such commands, so a failed step
# in the builder would not stop it and a broken build could be published.

PREREQ_CACHE_PY="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/prereq_cache.py"
PREREQ_CACHE_WORKTREE="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

# prereq_cache_locate COMPONENT
#
# Returns 0 and sets PREREQ_COMPONENT, PREREQ_KEY and PREREQ_DIR (the entry,
# which may not exist yet) when COMPONENT can come from the store. Returns 1
# when the store is off (SPOOL_PREREQ_CACHE=0, or CI), cannot be written, or
# the inputs cannot be keyed, such as local edits under mpv/ or an override
# of a pin or flag; the reason goes to stderr.
prereq_cache_locate() {
  local lines=()
  PREREQ_COMPONENT="$1"
  PREREQ_DIR=""
  PREREQ_KEY=""
  mapfile -t lines < <(python3 "$PREREQ_CACHE_PY" locate "$1")
  (( ${#lines[@]} == 3 )) || return 1
  PREREQ_DIR="${lines[1]}"
  PREREQ_KEY="${lines[2]}"
}

# prereq_cache_ensure [--in-place] [--sync PATH] BUILDER [ARGS...]
#
# Makes the located entry exist, then records that this worktree uses it.
# On a miss, takes the entry's lock (another worktree building the same key
# makes this one wait, then reuse its result) and runs BUILDER ARGS... DEST
# in a subshell, so nothing it sets leaks into the caller:
#
#   default     DEST is a private staging directory. When BUILDER returns,
#               the directory is sealed and renamed onto the entry in one
#               step. BUILDER's output must not embed DEST.
#   --in-place  DEST is the entry itself, for outputs that bake their install
#               path into .pc files or CMake packages. Readers ignore an entry
#               until its marker appears, which happens last, atomically.
#
# Either way, a build that fails or is interrupted leaves no marker, and the
# next build of that key starts over. After publishing, the component's older
# entries that no worktree uses are pruned, keeping the newest two.
#
# --sync PATH makes PATH this worktree's own copy of the entry, replacing only
# the files that differ. Build trees then keep one path across keys, and
# ninja still sees exactly which headers and libraries changed.
prereq_cache_ensure() {
  local in_place=0 sync=""
  while (( $# )); do
    case "$1" in
      --in-place) in_place=1; shift ;;
      --sync) sync="$2"; shift 2 ;;
      *) break ;;
    esac
  done
  local entry="$PREREQ_DIR" key="$PREREQ_KEY" component="$PREREQ_COMPONENT"
  local base="${entry%/*}" lock_fd staging
  [[ -n "$entry" && -n "$key" ]] || {
    echo "error: prereq_cache_ensure called without prereq_cache_locate" >&2
    return 1
  }

  mkdir -p "$base/.locks"
  exec {lock_fd}>>"$base/.locks/$key"
  # Shared while checking, so prune never removes an entry being picked up.
  python3 "$PREREQ_CACHE_PY" flock "$lock_fd" --shared --what "a prune"
  if [[ ! -f "$entry/.spool-prereq.json" ]]; then
    exec {lock_fd}>&-
    exec {lock_fd}>>"$base/.locks/$key"
    python3 "$PREREQ_CACHE_PY" flock "$lock_fd" --what "another worktree's build of $component ($key)"
    if [[ ! -f "$entry/.spool-prereq.json" ]]; then
      echo "prereq-cache: building $component ($key) into $base" >&2
      rm -rf "$entry"
      if (( in_place )); then
        mkdir -p "$entry"
        ( "$@" "$entry" ) {lock_fd}>&-
        python3 "$PREREQ_CACHE_PY" mark "$component" "$key" "$entry" "$PREREQ_CACHE_WORKTREE"
      else
        staging="$base/.staging-$key-$$"
        rm -rf "$staging"
        mkdir -p "$staging"
        ( "$@" "$staging" ) {lock_fd}>&-
        python3 "$PREREQ_CACHE_PY" mark "$component" "$key" "$staging" "$PREREQ_CACHE_WORKTREE" \
          --publish "$entry"
      fi
      echo "prereq-cache: published $component ($key)" >&2
      python3 "$PREREQ_CACHE_PY" prune --only "${base#"${base%/*/*}/"}" --keep 2 >&2
    fi
  fi
  python3 "$PREREQ_CACHE_PY" use "$entry" "$PREREQ_CACHE_WORKTREE" ${sync:+--sync "$sync"}
  exec {lock_fd}>&-
}

# prereq_cache_published COMPONENT
#
# For a step that needs COMPONENT but does not build it: returns 0 and sets
# PREREQ_DIR when the store is on and holds a finished entry for the current
# inputs, recording the use. Returns 1 otherwise; the caller then falls back
# to its in-tree default, whose absence it reports as before.
prereq_cache_published() {
  local lock_fd status=1
  prereq_cache_locate "$1" || return 1
  [[ -f "$PREREQ_DIR/.spool-prereq.json" ]] || return 1
  # Shared, so a prune cannot remove the entry between the check and the use.
  exec {lock_fd}>>"${PREREQ_DIR%/*}/.locks/$PREREQ_KEY"
  python3 "$PREREQ_CACHE_PY" flock "$lock_fd" --shared --what "a prune"
  if [[ -f "$PREREQ_DIR/.spool-prereq.json" ]] \
      && python3 "$PREREQ_CACHE_PY" use "$PREREQ_DIR" "$PREREQ_CACHE_WORKTREE"; then
    status=0
  fi
  exec {lock_fd}>&-
  return "$status"
}
