#!/bin/bash
# What can be tested on this computer, in a few minutes: test.sh [--quick]
# --quick leaves out the sessions with the real Mac app. Those click nothing and leave the clipboard alone.
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
cd "$root" || exit 1
names=() pids=()
start() { # start <name> <command>
  bash -c "$2" >"$work/$1.log" 2>&1 & names+=("$1") pids+=($!)
}
start relay 'cd assist && go vet ./... && go test -race -timeout 120s ./...'
start web 'node --test tests/*.test.mjs'
start scripts 'shellcheck -e SC2016 assist/deploy/deploy.sh assist/test.sh assist/macbuild.sh && for f in assist/e2e/*.mjs; do node --check "$f" || exit; done'
if [ "$(uname)" = Darwin ] && [ "${1:-}" != --quick ]; then
  start mac "export TMPDIR='$work'
    TAILREMOTE_ASSIST_SERVER= TAILREMOTE_UI_TEST=1 assist/macbuild.sh && (cd assist && go build -o '$work/relay' ./relay) || exit
    [ -d assist/e2e/node_modules ] || (cd assist/e2e && npm install --no-audit --no-fund) || exit
    for mode in '' --relay-only; do node assist/e2e/assist.mjs --relay '$work/relay' --host \"\$PWD/macos/.build/TailRemote.app\" --gentle \$mode || exit; done"
fi
failed=0
for i in "${!pids[@]}"; do
  if wait "${pids[i]}"; then echo "PASS ${names[i]}"; else failed=1; echo "FAIL ${names[i]}"; tail -n 40 "$work/${names[i]}.log"; fi
done
exit $failed
