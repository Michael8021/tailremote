#!/bin/bash
# Runs deploy.sh against this machine, which must be a throwaway one with sudo and systemd.
set -euo pipefail
cd "$(dirname "$0")/../.."
[ -n "${CI:-}" ] || { echo "Only for CI: this changes the machine." >&2; exit 1; }
T=$(mktemp -d)
IP=$(ip -4 route get 1.1.1.1 | sed -nE 's/.* src ([0-9.]+).*/\1/p')
sudo mkdir -p /etc/assist-test
sudo openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=assist.test -addext subjectAltName=DNS:assist.test \
  -keyout /etc/assist-test/privkey.pem -out /etc/assist-test/fullchain.pem 2>/dev/null
cp /etc/assist-test/fullchain.pem "$T/ca.pem"
export CURL_CA_BUNDLE=$T/ca.pem
printf '%s\n' 'SSH="sudo bash -c"' DOMAIN=assist.test "PUBLIC_IP=$IP" CERT_DIR=/etc/assist-test "EXE=$T/exe" "SETUP=$T/setup" "MAC_ZIP=$T/zip" > "$T/env"
python3 -c '
import plistlib, sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w") as z:
    z.writestr("TailRemote.app/Contents/Info.plist", plistlib.dumps({"CFBundleShortVersionString": "2.5.1", "CFBundleVersion": "78"}))
' "$T/zip"

# What it needs to be of an exe: a version. The first line says which one it is.
app() { printf '%s\n\xbd\x04\xef\xfe\0\0\1\0\5\0\2\0\x4f\0\1\0' "$1"; }
exe() { app "$1" > "$T/exe"; }
app setup > "$T/setup"
deploy() { assist/deploy/deploy.sh "$T/env" "$@"; }
served() { curl -fsS --resolve "assist.test:443:$IP" "https://assist.test/${1:-download}" | head -1 | tr -d "\0"; }
login() {
  curl -sS -o /dev/null -w '%{http_code}' --resolve "assist.test:443:$IP" -H 'Origin: https://assist.test' \
    -H 'Content-Type: application/json' -d "{\"code\":\"$1\"}" https://assist.test/assist/login
}
# Each code works once, so wait for one that has not been used.
used=
code() {
  local now
  while now=$(sudo cat /etc/tailremote-assist/login.key | python3 -c '
import base64, hashlib, hmac, struct, sys, time
mac = hmac.new(base64.b32decode(sys.stdin.read().strip()), struct.pack(">Q", int(time.time()) // 30), hashlib.sha1).digest()
at = mac[19] & 15
print("%06d" % ((struct.unpack(">I", mac[at:at + 4])[0] & 0x7fffffff) % 1000000))'); [ "$now" = "$used" ]; do sleep 1; done
  used=$now
}
expect() { [ "$2" = "$3" ] || { echo "$1: $2 instead of $3" >&2; exit 1; }; echo "ok: $1"; }

exe one
deploy install 2>&1 | tee "$T/log"
if grep -q Warning "$T/log"; then exit 1; fi
expect "exe after install" "$(served)" one
sum() { sha256sum | cut -c1-64; }
entry() { echo "{\"version\": \"$1\", \"urls\": [\"https://assist.test/$2\"], \"sha256\": \"$(sum < "$3")\"}"; }
expect "what the apps ask for" "$(served assist/latest.json)" \
  "{\"platforms\": {\"windows-x64\": $(entry 2.5.1+79 download "$T/exe"), \"windows-x64-setup\": $(entry 2.5.1+79 download/setup "$T/setup"), \"macos-arm64\": $(entry 2.5.1+78 download/mac "$T/zip")}}"
expect "installer" "$(served download/setup)" setup
expect "Mac app" "$(curl -fsS --resolve "assist.test:443:$IP" https://assist.test/download/mac | sum)" "$(sum < "$T/zip")"
grep -q "authenticator app" "$T/log"
code
expect "right code" "$(login "$used")" 200
expect "the same code again" "$(login "$used")" 401
deploy install
code
expect "install again" "$(login "$used")" 200

expect "notes without a session" "$(deploy trace on "a PC's name")" "not turned on: 0 sessions match"
expect "no notes" "$(deploy trace show 2>&1)" "No notes."
deploy trace off

git config user.name test && git config user.email test@example.com
git commit -q --allow-empty -m "Another commit, the same relay"
exe two
started=$(systemctl show -p ExecMainStartTimestampMonotonic tailremote-assist)
deploy update
expect "exe after update" "$(served)" two
expect "same relay keeps running" "$(systemctl show -p ExecMainStartTimestampMonotonic tailremote-assist)" "$started"

sed -i 's/^\tflag.Parse()$/\tflag.Parse()\n\tos.Exit(1)/' assist/relay/main.go
git commit -qam broken
exe three
echo 'package main; not in the commit' > assist/relay/stray.go
if deploy update; then echo "A broken relay was accepted" >&2; exit 1; fi
expect "exe after a broken update" "$(served)" two
code
expect "relay after a broken update" "$(login "$used")" 200
git reset -q --hard HEAD~

deploy update
expect "exe after another update" "$(served)" three
deploy rollback
expect "exe after going back" "$(served)" two
