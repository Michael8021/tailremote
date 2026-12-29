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
export CURL_CA_BUNDLE=$T/ca.pem ASSIST_PASSWORD='correct horse battery'
printf '%s\n' 'SSH="sudo bash -c"' DOMAIN=assist.test "PUBLIC_IP=$IP" CERT_DIR=/etc/assist-test "EXE=$T/exe" > "$T/env"

deploy() { assist/deploy/deploy.sh "$T/env" "$1"; }
served() { curl -fsS --resolve "assist.test:443:$IP" https://assist.test/download; }
login() {
  curl -sS -o /dev/null -w '%{http_code}' --resolve "assist.test:443:$IP" -H 'Origin: https://assist.test' \
    -H 'Content-Type: application/json' -d "{\"password\":\"$1\"}" https://assist.test/assist/login
}
expect() { [ "$2" = "$3" ] || { echo "$1: $2 instead of $3" >&2; exit 1; }; echo "ok: $1"; }

echo one > "$T/exe"
deploy install 2>&1 | tee "$T/log"
if grep -q Warning "$T/log"; then exit 1; fi
expect "exe after install" "$(served)" one
expect "right password" "$(login "$ASSIST_PASSWORD")" 200
expect "wrong password" "$(login 'something else')" 401
deploy install
expect "install again" "$(login "$ASSIST_PASSWORD")" 200

git config user.name test && git config user.email test@example.com
git commit -q --allow-empty -m "Another commit, the same relay"
echo two > "$T/exe"
started=$(systemctl show -p ExecMainStartTimestampMonotonic tailremote-assist)
deploy update
expect "exe after update" "$(served)" two
expect "same relay keeps running" "$(systemctl show -p ExecMainStartTimestampMonotonic tailremote-assist)" "$started"

sed -i 's/^\tflag.Parse()$/\tflag.Parse()\n\tif !*makeHash {\n\t\tos.Exit(1)\n\t}/' assist/relay/main.go
git commit -qam broken
echo three > "$T/exe"
if deploy update; then echo "A broken relay was accepted" >&2; exit 1; fi
expect "exe after a broken update" "$(served)" two
expect "relay after a broken update" "$(login "$ASSIST_PASSWORD")" 200
git reset -q --hard HEAD~

deploy update
expect "exe after another update" "$(served)" three
deploy rollback
expect "exe after going back" "$(served)" two
