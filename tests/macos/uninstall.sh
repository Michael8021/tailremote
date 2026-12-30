#!/bin/bash
# Only for a disposable Mac: installs the app, gives it permissions, and uninstalls it from its menu.
set -euo pipefail
trap 'echo "Failed at line $LINENO" >&2' ERR
[[ ${CI:-} ]] || { echo 'Only for CI' >&2; exit 2; }
id=com.reddawn.tailremote
app=/Applications/TailRemote.app
support="$HOME/Library/Application Support/TailRemote"
db='/Library/Application Support/com.apple.TCC/TCC.db'
rows() { sudo sqlite3 "$db" "select count(*) from access where client='$id'"; }
wait_for() {
    local what=$1; shift
    for _ in {1..60}; do "$@" && return; sleep 0.5; done
    echo "Timed out: $what" >&2; exit 1
}
traces() {
    { find "$HOME/Library" "$HOME/.local" /Library /Applications /usr/local /opt/homebrew/bin -maxdepth 5 \
        \( -iname '*tailremote*' -o -iname '*reddawn*' \) 2>/dev/null || true; } | sort # Some folders are closed.
}
[[ ! -e "$app" ]]
rm -rf "$support" # Of the tests before.
defaults delete $id 2>/dev/null || true
before=$(traces)
pkill -x TailRemote || true
ditto "$1" "$app"
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$app"
sudo sqlite3 "$db" "
    delete from access where client='$id';
    create temp table t as select * from access where client_type=0 limit 1;
    update t set client='$id', service='kTCCServiceAccessibility', csreq=null; insert into access select * from t;
    update t set service='kTCCServiceScreenCapture'; insert into access select * from t;"
[[ $(rows) == 2 ]]
sudo pkill tccd || true
open "$app"
wait_for 'the app to write its files' test -e "$support/local.key"
defaults write $id Seen -bool true
osascript <<'END'
tell application "System Events" to tell process "TailRemote"
    repeat 40 times
        if exists menu bar item 1 of menu bar 2 then exit repeat
        delay 0.5
    end repeat
    ignoring application responses
        click menu bar item 1 of menu bar 2
    end ignoring
    delay 2
    click menu item "Uninstall" of menu 1 of menu bar item 1 of menu bar 2
    repeat with w in windows
        if exists button "Uninstall" of w then
            click button "Uninstall" of w
            return
        end if
    end repeat
    delay 2
    repeat with w in windows
        if exists button "Uninstall" of w then
            click button "Uninstall" of w
            return
        end if
    end repeat
    error "No question whether to uninstall"
end tell
END
gone() { [[ ! -e "$app" && ! -e "$support" ]]; }
wait_for 'the app to delete itself' gone
if pgrep -x TailRemote; then echo 'Still running' >&2; exit 1; fi
if defaults read $id 2>/dev/null; then echo 'Preferences are left' >&2; exit 1; fi
for _ in {1..20}; do
    left=$(comm -13 <(echo "$before") <(traces))
    [[ $left ]] || break
    sleep 1
done
[[ -z $left ]] || { echo "Left behind: $left" >&2; exit 1; }
[[ $(rows) == 0 ]] || { echo 'Permissions are left' >&2; exit 1; }
echo 'Uninstalled without a trace'
