#!/usr/bin/env bash
# Inspect and maintain the shared prerequisite store (tools/lib/prereq_cache.py).
#
#   tools/prereq-cache.sh list [--json]        entries, sizes, worktrees using them
#   tools/prereq-cache.sh prune [--keep N]     drop old entries no worktree uses
#   tools/prereq-cache.sh verify [ENTRY...]    check published entries are unchanged
#   tools/prereq-cache.sh inputs COMPONENT     what a component's key is made of
#
# Run inputs inside the Nix shell the component builds in (nix develop .#native
# for linux-mpv): the shell's store paths are part of the key.
set -euo pipefail
exec python3 "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/prereq_cache.py" "$@"
