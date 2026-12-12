#!/usr/bin/env bash
# Keep macOS background work off a hosted Apple runner's three vCPUs.
#
#   quiet-runner.sh               every Apple job, first step: record Spotlight's
#                                 state, then stop indexing every mounted volume
#                                 (boot, data, /nix) and the workspace
#   quiet-runner.sh --simulators  simulator legs only, just before the early
#                                 simulator boot: start CoreSimulator with no
#                                 booted device, then stop indexing the runtime
#                                 volumes it mounted
#
# Load on these runners is mostly blocked threads, not our CPU: Spotlight
# (mds, mds_stores, several mdworker_shared) indexing freshly written build
# trees, the Nix store and simulator runtime images, and CoreSimulator, whose
# service mounts every runtime image the first time anything asks it a
# question. Build and device legs never start CoreSimulator, and simulator
# legs start it here, bounded, ahead of the boot that overlaps the build.
# Every action is best effort: a runner this cannot quiet still runs the job.
set -uo pipefail

simulators=0
case "${1:-}" in
  '') ;;
  --simulators) simulators=1 ;;
  *) echo "usage: $0 [--simulators]" >&2; exit 2 ;;
esac

with_timeout() { # seconds command...: macOS has no timeout(1)
  perl -e 'alarm shift; exec @ARGV or exit 127' "$@"
}

now_ms() { perl -MTime::HiRes=time -e 'printf "%d", time * 1000'; }

# Spotlight's state before and after, one line per volume, so a run shows
# whether the image already had indexing off and which volume was still on.
spotlight_state() { # label
  with_timeout 30 mdutil -sa 2>&1 | awk -v label="$1" '
    /^\// { volume = $0; sub(/:$/, "", volume); next }
    NF { state = $0; sub(/^[ \t]+/, "", state); printf "spotlight %s: %s: %s\n", label, volume, state }'
}

index_off() { # mount point
  with_timeout 30 sudo -n mdutil -i off "$1" >/dev/null 2>&1 ||
    echo "spotlight: could not turn indexing off on $1 (continuing)"
}

spotlight_off() {
  with_timeout 60 sudo -n mdutil -a -i off >/dev/null 2>&1 ||
    echo "spotlight: could not turn indexing off on all volumes (continuing)"
  # -a covers what is mounted now. Name the volumes jobs write to or mount
  # later explicitly, so a second call after they appear covers them too.
  local volume
  for volume in /nix /Library/Developer/CoreSimulator/Volumes/*; do
    [ -d "$volume" ] && mount | grep -q " on $volume (" && index_off "$volume"
  done
  for volume in "${GITHUB_WORKSPACE:-}" "${RUNNER_TEMP:-}"; do
    [ -n "$volume" ] && [ -d "$volume" ] && touch "$volume/.metadata_never_index"
  done
}

[ "$(uname -s)" = Darwin ] || { echo "quiet-runner: not macOS, nothing to do"; exit 0; }

spotlight_state before
spotlight_off
if [ "$simulators" = 1 ]; then
  # The first simctl call starts CoreSimulatorService and mounts the runtime
  # images; time it so a cold start shows here, not as a stalled test.
  start=$(now_ms)
  with_timeout 180 xcrun simctl shutdown all >/dev/null 2>&1
  status=$?
  if [ "$status" = 142 ]; then # SIGALRM from with_timeout
    echo "coresimulator: no answer within 180 s (continuing; the tests retry it)"
  else
    echo "coresimulator: answered in $(($(now_ms) - start)) ms to shut down every booted device (exit $status)"
  fi
  spotlight_off
fi
spotlight_state after
exit 0
