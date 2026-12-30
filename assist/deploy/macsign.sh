#!/usr/bin/env bash
# Signs the Mac app with a certificate of our own, so that macOS keeps its permissions across updates:
#   macsign.sh <TailRemote.app> <folder>
# The folder is outside the repository and holds signing.keychain-db and its password.
set -euo pipefail
app=$1 keychain=$2/signing.keychain-db
lists=()
while IFS= read -r line; do lists+=("$(sed 's/^ *"//; s/"$//' <<<"$line")"); done < <(security list-keychains -d user)
# codesign finds a certificate only in the listed keychains.
trap 'security list-keychains -d user -s "${lists[@]}"; security lock-keychain "$keychain"' EXIT
security list-keychains -d user -s "${lists[@]}" "$keychain"
security unlock-keychain -p "$(cat "$2/password")" "$keychain"
identity=$(grep -oE -m1 '[0-9A-F]{40}' < <(security find-identity -p codesigning "$keychain"))
codesign --force --timestamp=none --sign "$identity" "$app"
codesign --verify --deep --strict "$app"
