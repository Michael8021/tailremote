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
printf '%s\n' 'SSH="sudo bash -c"' DOMAIN=assist.test "PUBLIC_IP=$IP" CERT_DIR=/etc/assist-test "EXE=$T/exe" "MAC_ZIP=$T/zip" > "$T/env"
echo mac > "$T/zip"

# What it needs to be of an exe: a version. The first line says which one it is.
exe() { printf '%s\n\xbd\x04\xef\xfe\0\0\1\0\5\0\2\0\x4f\0\1\0' "$1" > "$T/exe"; }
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
expect "what the exe asks for" "$(served assist/latest.json)" "{\"version\": \"2.5.1+79\", \"platforms\": {\"windows-x64\": {\"urls\": [\"https://assist.test/download\"], \"sha256\": \"$(sha256sum < "$T/exe" | cut -c1-64)\"}}}"
expect "Mac app" "$(served download/mac)" mac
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
if deploy update; then echo "A broken relay was accepted" >&2; exit 1; fi
expect "exe after a broken update" "$(served)" two
code
expect "relay after a broken update" "$(login "$used")" 200
git reset -q --hard HEAD~

deploy update
expect "exe after another update" "$(served)" three
deploy rollback
expect "exe after going back" "$(served)" two
