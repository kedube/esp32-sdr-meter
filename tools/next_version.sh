#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Print the version after the newest tag: tools/next_version.sh major|minor|patch
set -eu
newest=$(git ls-remote --tags --refs "${REMOTE:-origin}" | sed 's|.*refs/tags/||' |
    grep -E '^[0-9]+\.[0-9]+\.[0-9]+$' | sort -t. -k1,1n -k2,2n -k3,3n | tail -n 1)
[ -n "$newest" ] || { echo "No version has been tagged yet." >&2; exit 1; }
IFS=. read -r major minor patch <<END
$newest
END
case "${1-}" in
    major) echo "$((major + 1)).0.0" ;;
    minor) echo "$major.$((minor + 1)).0" ;;
    patch) echo "$major.$minor.$((patch + 1))" ;;
    *) echo "Usage: $0 major|minor|patch" >&2; exit 2 ;;
esac
