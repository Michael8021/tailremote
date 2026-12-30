#!/bin/bash
# The official version this fork sits on, and how many changes it has made since: "2.5.1+56".
# Counting needs the whole history; without it only the official version comes out.
set -euo pipefail
cd "$(dirname "$0")/.."
version=$(grep -m1 -oE '^## v[0-9]+\.[0-9]+\.[0-9]+' CHANGELOG.md | cut -c5-)
if [ "$(git rev-parse --is-shallow-repository 2>/dev/null || echo true)" = false ]; then
  official=$(git log -1 --first-parent -m --format=%H -- CHANGELOG.md)
  version+=+$(git rev-list --count --first-parent "$official..HEAD")
fi
echo "$version"
