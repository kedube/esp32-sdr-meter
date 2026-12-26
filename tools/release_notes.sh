#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Print the notes of a release: the commits since the version before, then
# .github/release-notes.md. Usage: tools/release_notes.sh VERSION
set -eu
cd "$(dirname "$0")/.."
before=$(git describe --tags --abbrev=0 --match '[0-9]*.[0-9]*.[0-9]*' --exclude "$1")
echo "### New since $before"
echo
git log --no-merges --reverse --format='- %s' "$before..HEAD" | grep -vE '^- Version [0-9.]+$' || echo "- No changes"
echo
cat .github/release-notes.md
echo
echo "**All changes:** https://github.com/${GITHUB_REPOSITORY:-kedube/esp32-sdr-meter}/compare/$before...$1"
