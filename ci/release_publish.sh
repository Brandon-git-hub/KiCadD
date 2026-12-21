#!/usr/bin/env bash
# Add one platform's files to the tag's draft release (made by release.yml), and publish the
# release once every platform's files are there. Run by the release job of windows.yml, macos.yml
# and linux.yml, each when its own build is done, in any order:
#
#   ci/release_publish.sh PLATFORM FILE...      (TAG, GH_REPO and GH_TOKEN in the environment)
#
# Each FILE is uploaded with its SHA-256 in SHA256SUMS-PLATFORM.txt. The job that finds all of
# REQUIRED there (the last one up, or two at once: publishing twice is the same) writes the
# SHA-256 lines and the CI runs into the notes and takes the release out of draft (a tag with a
# "-" stays a pre-release). A platform that fails leaves the draft unpublished: Actions says which.
# DRY_RUN=1: says what it would publish, publishes nothing (for trying it on a draft).
set -euo pipefail

platform=$1; shift
: "${TAG:?}" "${GH_REPO:?}"   # gh: GH_TOKEN in CI, its own login elsewhere

REQUIRED=(kicadd-windows-x64.zip kicadd-macos-arm64.dmg kicadd-linux-x86_64.AppImage kicadd-skill.zip
          SHA256SUMS-windows.txt SHA256SUMS-macos.txt SHA256SUMS-linux.txt)

# release.yml makes the draft within a minute or two of the tag; wait for it a while anyway
for i in $(seq 1 60); do
  gh release view "$TAG" --json isDraft >/dev/null 2>&1 && break
  sleep 30
done
gh release view "$TAG" --json isDraft >/dev/null || { echo "::error::no release $TAG (did release.yml run?)"; exit 1; }

sums="SHA256SUMS-$platform.txt"
sha256sum "$@" | sed 's| .*/|  |' > "$sums"
echo "run: ${GITHUB_SERVER_URL:-https://github.com}/$GH_REPO/actions/runs/${GITHUB_RUN_ID:-local}" >> "$sums"
cat "$sums"
gh release upload "$TAG" "$@" "$sums" --clobber

have=$(gh release view "$TAG" --json assets --jq '.assets[].name')
missing=()
for f in "${REQUIRED[@]}"; do
  grep -qxF "$f" <<<"$have" || missing+=("$f")
done

if [ "${#missing[@]}" -gt 0 ]; then
  echo "uploaded; still waiting for: ${missing[*]} (the last platform up publishes)"
  exit 0
fi

draft=$(gh release view "$TAG" --json isDraft --jq .isDraft)
[ "$draft" = true ] || { echo "already published"; exit 0; }

# the notes: release.yml's, then each platform's SHA-256 and CI run
gh release view "$TAG" --json body --jq .body > notes.md
if ! grep -q 'SHA-256' notes.md; then
  {
    echo
    echo '| 檔案 | SHA-256 |'
    echo '|---|---|'
    for p in windows macos linux; do
      gh release download "$TAG" -p "SHA256SUMS-$p.txt" -O - | awk '$1 != "run:" { printf "| `%s` | `%s` |\n", $2, $1 }'
    done
    echo
    for p in windows macos linux; do
      run=$(gh release download "$TAG" -p "SHA256SUMS-$p.txt" -O - | awk '$1 == "run:" { print $2 }')
      echo "$p 建置：$run  "
    done
  } >> notes.md
fi

pre=()
case "$TAG" in *-*) pre=(--prerelease) ;; esac

if [ "${DRY_RUN:-}" = 1 ]; then
  echo "DRY_RUN: would publish $TAG ${pre[*]} with these notes:"; cat notes.md
  exit 0
fi

gh release edit "$TAG" --notes-file notes.md --draft=false "${pre[@]}"
echo "published $TAG"
