#!/usr/bin/env bash
set -euo pipefail

# With just the tag, reject unfinished notes before starting platform builds.
notes="docs/release-notes/${1:?expected a release tag}.md"
if [[ -f "$notes" ]] && grep -Eq '^[[:space:]]*To be written[[:space:]]*$' "$notes"; then
  echo "Finish $notes before releasing" >&2
  exit 1
fi
if (( $# == 1 )); then
  exit 0
fi

generated=$2
update=$3
if [[ -f "$notes" ]]; then
  cp "$notes" "$update"
  cat "$notes"
  printf '\n\n<details>\n<summary>Pull requests and contributors</summary>\n\n'
  cat "$generated"
  printf '\n\n</details>\n'
else
  cp "$generated" "$update"
  cat "$generated"
fi
