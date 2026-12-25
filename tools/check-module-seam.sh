#!/usr/bin/env bash
# Fails when core reaches into a native provider. Everything under src/ is
# core except src/providers/ and the composition root, src/main.cpp; core
# reaches media only through src/provider/. Fails too when an item's watch state
# is pushed into a list by hand instead of published to provider/ItemStateLedger.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

violations=$(grep -rnE '^\s*#\s*include\s+"([^"]*/)?providers/' src \
  --include='*.cpp' --include='*.h' --include='*.mm' \
  | grep -v -e '^src/providers/' -e '^src/main\.cpp:' || true)
if [[ -n "$violations" ]]; then
  echo "core includes a native provider:" >&2
  echo "$violations" >&2
  exit 1
fi

pushed=$(grep -rnE '\b(updateResumeTicks|updateFavorite|updatePlayed|applyLocalPlaybackState)\b|(->|\.)applyUserState\(' src \
  --include='*.cpp' --include='*.h' --include='*.mm' \
  | grep -v '^src/provider/ItemStateLedger\.cpp:' || true)
if [[ -n "$pushed" ]]; then
  echo "watch state bypasses ItemStateLedger::publish:" >&2
  echo "$pushed" >&2
  exit 1
fi
echo "module seam: ok"
