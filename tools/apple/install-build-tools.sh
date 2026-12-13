#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

formulae=()
packages=()
while IFS= read -r entry; do
  case "$entry" in
    ''|\#*) ;;
    *==*) packages+=("$entry") ;;
    *) formulae+=("$entry") ;;
  esac
done <"$ROOT/tools/manifests/macos-tools.txt"

missing=()
for formula in "${formulae[@]}"; do
  if ! brew list --formula "$formula" >/dev/null 2>&1; then
    missing+=("$formula")
  fi
done
if [[ -n "${missing[0]:-}" ]]; then
  # A hosted macOS image sometimes fails Homebrew's sandbox self-check; that
  # fault alone is retried once (tools/ci/infra-failure.py: homebrew-sandbox).
  brew_log="$(mktemp)"
  if ! HOMEBREW_NO_AUTO_UPDATE=1 brew install "${missing[@]}" 2>&1 | tee "$brew_log"; then
    grep -qF "Homebrew's files could not be checked inside the macOS sandbox." "$brew_log" || exit 1
    echo "brew install failed Homebrew's sandbox check; retrying once" >&2
    HOMEBREW_NO_AUTO_UPDATE=1 brew install "${missing[@]}"
  fi
  rm -f "$brew_log"
fi
python3 -m venv "$RUNNER_TEMP/apple-build-tools"
"$RUNNER_TEMP/apple-build-tools/bin/pip" install "${packages[@]}"
echo "$RUNNER_TEMP/apple-build-tools/bin" >>"$GITHUB_PATH"
