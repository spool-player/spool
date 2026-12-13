#!/usr/bin/env bash
set -euo pipefail

# Propose a published release's checksum for the AUR recipe. master takes
# changes only through the merge queue, and a pull request opened with the
# workflow's GITHUB_TOKEN would never run ci-gate (the repository does not let
# that token open one anyway). So the release workflow pushes
# chore/aur-checksum-<tag>, and the job summary carries the checksum and the one
# command that opens the pull request as a person, which does run ci-gate.
#
# usage: propose-aur-checksum.sh TAG   (from a checkout of master, with gh)

tag="${1:?usage: propose-aur-checksum.sh TAG}"
version="${tag#v}"
bundle="Spool-$version-linux-x86_64.tar.zst"
branch="chore/aur-checksum-$tag"
repo="${GITHUB_REPOSITORY:?}"
summary="${GITHUB_STEP_SUMMARY:-/dev/stderr}"

# master can already be on the next version by the time a tag finishes. A
# checksum for a release the recipe no longer names would be worse than none.
if [[ "$(cat VERSION)" != "$version" ]] ||
  ! grep -Fqx "pkgver=$version" packaging/aur/PKGBUILD; then
  echo "::notice::packaging/aur is past $version on master; left alone"
  exit 0
fi
proposal="$(gh pr list --repo "$repo" --head "$branch" --state all \
  --json url --jq '.[0].url // ""')"
if [[ -n "$proposal" ]]; then
  echo "::notice::$proposal already proposes the $tag checksum; left alone"
  exit 0
fi

sums="$(mktemp -d)"
next=""
finish() {
  rm -rf "$sums"
  [[ -z "$next" ]] && return
  # shellcheck disable=SC2016 # Markdown code formatting.
  printf '### AUR checksum for %s\n\n`%s`  %s\n\n%s\n' \
    "$tag" "$checksum" "$bundle" "$next" >>"$summary"
}
trap finish EXIT

gh release download "$tag" --repo "$repo" --pattern SHA256SUMS.txt --dir "$sums"
checksum="$(awk -v want="$bundle" \
  '{ sub(/^\*/, "", $2); if ($2 == want) print $1 }' "$sums/SHA256SUMS.txt")"
[[ "$checksum" =~ ^[0-9a-f]{64}$ ]] || {
  echo "::error::no checksum for $bundle in the $tag release"
  exit 1
}

# Whatever stops this short from here on leaves the by-hand route.
next="Not pushed. Record it by hand: \`bash tools/update-aur-checksums.sh $checksum\` on a branch from master, then open a pull request."
if git ls-remote --exit-code --heads origin "$branch" >/dev/null; then
  echo "::notice::$branch is already pushed"
else
  git switch --quiet --create "$branch"
  bash tools/update-aur-checksums.sh "$checksum"
  if git diff --quiet -- packaging/aur; then
    next="master already records it."
    exit 0
  fi
  git -c user.name='github-actions[bot]' \
    -c user.email='41898282+github-actions[bot]@users.noreply.github.com' \
    commit --quiet -m "chore(aur): record the $tag tarball checksum" -- packaging/aur
  git push --quiet origin "HEAD:refs/heads/$branch"
fi
next="Pushed to \`$branch\`. Open its pull request so ci-gate runs: \`gh pr create --repo $repo --base master --head $branch --fill\`"
