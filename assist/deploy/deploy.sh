#!/bin/bash
# deploy.sh <config> install    A new Debian or Ubuntu server, from nothing. Safe to run again.
# deploy.sh <config> update     This commit's relay, pages and apps. Goes back by itself if they do not work.
# deploy.sh <config> rollback   What ran before the last update.
# deploy.sh <config> trace on [computer] | show | off
#   Notes of a connection that stays on the relay: from the one session running now, for 30 minutes at most.
# The config is a copy of example.env, kept outside the repository.
set -euo pipefail

die() { echo "$*" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
[ $# = 2 ] || [ "${2:-}" = trace ] || { sed -n '2,7s/^# //p' "$0"; exit 2; }

NAME=tailremote-assist
CERT_DIR=
EXE=
SETUP=
MAC_ZIP=
MAC_SIGNING=
PACKAGE_KEY_FILE=$HOME/.config/tailremote-assist/package.key
# shellcheck disable=SC1090
. "$1"
: "${SSH:?}" "${DOMAIN:?}" "${PUBLIC_IP:?}"
[[ $NAME =~ ^[a-z][a-z0-9-]{0,30}$ ]] || die "NAME: lower-case letters, digits and hyphens only"
[[ $DOMAIN =~ ^[a-z0-9.-]+$ ]] || die "DOMAIN: a host name only"
[[ $PUBLIC_IP =~ ^[0-9]+(\.[0-9]+){3}$ ]] || die "PUBLIC_IP: an IPv4 address"
[[ $CERT_DIR =~ ^[A-Za-z0-9/._-]*$ ]] || die "CERT_DIR: a plain path"

# remote_with passes our input on; remote keeps it for the questions asked here.
remote_with() {
  local vars="set -euo pipefail; NAME=$NAME DOMAIN=$DOMAIN PUBLIC_IP=$PUBLIC_IP CERT_DIR=$CERT_DIR; APP=/opt/$NAME; NEW=/root/$NAME-new; PREV=/root/$NAME-prev
# Done once it answers. A version that kept failing must not count against the next one.
restart_relay() {
  systemctl reset-failed $NAME 2>/dev/null || true
  systemctl restart $NAME
  for _ in {1..50}; do
    if (exec 3<>/dev/tcp/127.0.0.1/8790) 2>/dev/null; then return 0; fi
    sleep 0.2
  done
  echo 'The relay does not answer.' >&2; return 1
}"
  # shellcheck disable=SC2086
  $SSH "bash -c $(printf %q "$vars
$1")"
}
remote() { remote_with "$1" < /dev/null; }

work=$(mktemp -d)
trap 'rm -rf "$work"; git -C "$root" worktree prune' EXIT

# ---- What gets deployed ----

fetch_apps() {
  if [ -n "$EXE" ] && [ -n "$SETUP" ] && [ -n "$MAC_ZIP" ]; then
    cp "$EXE" "$work/stage/download/TailRemote.exe"
    cp "$SETUP" "$work/stage/download/TailRemote-setup.exe"
    cp "$MAC_ZIP" "$work/stage/download/TailRemote.zip"
    return
  fi
  # The newest build of exactly this code that is ready. Notes and tests may have changed since.
  local run sha jobs found=
  local repo; repo=$(git -C "$root" remote get-url origin | sed -E 's#^.*[:/]([^/]+/[^/]+)$#\1#; s#\.git$##')
  while read -r run sha; do
    git -C "$root" diff --quiet "$sha" HEAD -- . ':!*.md' ':!*.MD' ':!assist/deploy' ':!assist/e2e' ':!assist/test.sh' ':!tests' ':!.github' 2>/dev/null || continue
    jobs=$(gh run view "$run" -R "$repo" --json jobs --jq '.jobs[]|"\(if .conclusion == "" then .status else .conclusion end) \(.name)"')
    if grep -qx 'success ready' <<<"$jobs"; then found=$run; break; fi
  done < <(gh run list -R "$repo" --workflow assist.yml -L 20 --json databaseId,headSha --jq '.[]|"\(.databaseId) \(.headSha)"')
  [ -n "$found" ] || die "No build of this code is ready. Push it, then: gh workflow run assist.yml --ref <branch>"
  echo "Build $found"
  grep -v '^success ' <<<"$jobs" | sed 's/^/Not passed, holds nothing up: /' || true
  gh run download "$found" -R "$repo" -n installer-encrypted -D "$work/ci"
  gh run download "$found" -R "$repo" -n mac-encrypted -D "$work/ci" 2>/dev/null || build_mac "$sha"
  local file
  mv "$(find "$work/ci" -name "*-setup.exe.enc")" "$work/ci/TailRemote-setup.exe.enc"
  for file in TailRemote.exe TailRemote-setup.exe TailRemote.zip; do
    [ ! -e "$work/stage/download/$file" ] || continue
    openssl enc -d -aes-256-cbc -pbkdf2 -iter 600000 -pass "file:$PACKAGE_KEY_FILE" \
      -in "$(find "$work/ci" -name "$file.enc")" -out "$work/stage/download/$file"
  done
  [ -z "$MAC_SIGNING" ] || sign_mac
}

# GitHub is often short of Macs. From the commit the other apps were built from, so that all have the same version.
build_mac() {
  [ "$(uname)" = Darwin ] || die "GitHub has not built the Mac app yet, and this is not a Mac."
  echo "GitHub has no Mac app of this build; building it here."
  local tree=$work/source
  git -C "$root" worktree add -q --detach "$tree" "$1"
  if ! TAILREMOTE_ASSIST_SERVER=$DOMAIN "$tree/assist/macbuild.sh" >"$work/mac.log" 2>&1; then
    tail -n 30 "$work/mac.log" >&2; die "The Mac app does not build."
  fi
  ditto -c -k --norsrc --keepParent "$tree/macos/.build/TailRemote.app" "$work/stage/download/TailRemote.zip"
}

# Without a certificate of its own the app is a new one to macOS after every update, and the
# permissions it was given are gone. The key stays on this computer, so it is signed here.
sign_mac() {
  mkdir "$work/mac"
  ditto -x -k "$work/stage/download/TailRemote.zip" "$work/mac"
  "$here/macsign.sh" "$work/mac/TailRemote.app" "$MAC_SIGNING"
  ditto -c -k --norsrc --keepParent "$work/mac/TailRemote.app" "$work/stage/download/TailRemote.zip"
}

upload() {
  local arch
  # The pages, the relay and the apps belong together, so all of them come from the commit.
  git -C "$root" diff --quiet HEAD -- assist web || die "assist/ or web/ has changes that are not committed."
  mkdir -p "$work/stage/download"
  git -C "$root" archive HEAD web assist | tar -x -C "$work/stage"
  mv "$work/stage/assist" "$work/source"
  mv "$work/source/portal" "$work/stage/portal"
  fetch_apps
  # The apps ask for it to learn of a newer one.
  python3 - "$work/stage/download" "https://$DOMAIN/download" > "$work/stage/portal/latest.json" <<'EOF' || die "No version in the apps."
import hashlib, json, plistlib, struct, sys, zipfile
exe, setup, mac = (open(f'{sys.argv[1]}/TailRemote{rest}', 'rb').read() for rest in ('.exe', '-setup.exe', '.zip'))
def version(data):
    at = data.index(b'\xbd\x04\xef\xfe\0\0\1\0') # VS_FIXEDFILEINFO
    minor, major, build, patch = struct.unpack('<4H', data[at + 8:at + 16])
    return f'{major}.{minor}.{patch}+{build}'
info = plistlib.loads(zipfile.ZipFile(f'{sys.argv[1]}/TailRemote.zip').read('TailRemote.app/Contents/Info.plist'))
def entry(number, url, data): return {'version': number, 'urls': [url], 'sha256': hashlib.sha256(data).hexdigest()}
print(json.dumps({'platforms': {
    'windows-x64': entry(version(exe), sys.argv[2], exe),
    'windows-x64-setup': entry(version(setup), sys.argv[2] + '/setup', setup),
    'macos-arm64': entry(f"{info['CFBundleShortVersionString']}+{info['CFBundleVersion']}", sys.argv[2] + '/mac', mac)}}))
EOF
  case $(remote 'uname -m') in
    x86_64) arch=amd64 ;;
    aarch64) arch=arm64 ;;
    *) die "The relay is not built for this kind of server." ;;
  esac
  # Without the commit in it, the same source gives the same file and needs no restart.
  (cd "$work/source" && CGO_ENABLED=0 GOOS=linux GOARCH=$arch go build -trimpath -buildvcs=false -ldflags='-s -w' -o "$work/stage/relay" ./relay)
  chmod -R u=rwX,go=rX "$work/stage"
  # Without this macOS adds files of its own.
  COPYFILE_DISABLE=1 tar --no-xattrs -C "$work/stage" -czf "$work/stage.tgz" relay web portal download
  remote_with 'rm -rf "$NEW"; mkdir -m 700 "$NEW"; tar -xz --no-same-owner -C "$NEW"' < "$work/stage.tgz"
}

# Puts what was uploaded in place and keeps what was there. Restarting ends a session that is running, so
# the relay is only restarted when it changed.
swap() {
  remote '
    rm -rf "$PREV"; mkdir -m 700 "$PREV"
    mkdir -p "$APP"; chmod 755 "$APP"
    restart=
    cmp -s "$NEW/relay" "$APP/relay" || restart=1
    for part in relay web portal download; do
      if [ -e "$APP/$part" ]; then mv "$APP/$part" "$PREV/"; fi
      mv "$NEW/$part" "$APP/"
    done
    rmdir "$NEW"
    if [ -n "$restart" ]; then restart_relay; fi'
}

rollback() {
  remote '
    [ -e "$PREV/relay" ] || { echo "Nothing to go back to." >&2; exit 1; }
    restart=
    cmp -s "$PREV/relay" "$APP/relay" || restart=1
    for part in relay web portal download; do
      if [ -e "$PREV/$part" ]; then rm -rf "${APP:?}/$part"; mv "$PREV/$part" "$APP/"; fi
    done
    rmdir "$PREV"
    if [ -n "$restart" ]; then restart_relay; fi'
}

# From here, as a visitor sees it. Does not need the DNS record yet.
# CURL_CA_BUNDLE names the certificate to trust if it is your own.
get() { curl -fsS --noproxy '*' --max-time 60 --retry 3 --retry-connrefused --resolve "$DOMAIN:443:$PUBLIC_IP" "https://$DOMAIN$1"; }
stun() {
  perl -MIO::Socket::INET -e '
    my $s = IO::Socket::INET->new(PeerAddr => $ARGV[0], PeerPort => $ARGV[1], Proto => "udp") or exit 1;
    for (1..3) {
      $s->send(pack("nnNa12", 1, 0, 0x2112A442, "deploy-check"));
      my ($r, $b) = ("", ""); vec($r, fileno($s), 1) = 1;
      if (select($r, undef, undef, 1)) { $s->recv($b, 1500); exit(unpack("n", $b) == 0x0101 ? 0 : 1) }
    }
    exit 1' "$PUBLIC_IP" "$1"
}
sum() { shasum -a 256 | cut -c1-64; }
check() {
  local file page
  remote 'sleep 2; systemctl is-active --quiet "$NAME"' || { echo "The relay does not run." >&2; return 1; }
  [ "$(get /download | sum)" = "$(sum < "$work/stage/download/TailRemote.exe")" ] || { echo "/download is not the new exe." >&2; return 1; }
  [ "$(get /download/setup | sum)" = "$(sum < "$work/stage/download/TailRemote-setup.exe")" ] || { echo "/download/setup is not the new installer. Does nginx know it? Compare its settings with nginx.conf here." >&2; return 1; }
  [ "$(get /download/mac | sum)" = "$(sum < "$work/stage/download/TailRemote.zip")" ] || { echo "/download/mac is not the new Mac app. Does nginx know it? Compare its settings with nginx.conf here." >&2; return 1; }
  for file in index.html get.html get-mac.html portal.js files.js viewer.js latest.json; do
    case $file in index.html) page=/assist/ ;; get.html) page=/get ;; get-mac.html) page="/get?for=mac" ;; *) page=/assist/$file ;; esac
    [ "$(get "$page" | sum)" = "$(sum < "$work/stage/portal/$file")" ] || { echo "$page is not the new one." >&2; return 1; }
  done
  # Not a failure: the network this runs in may be the one that blocks UDP.
  local port
  for port in 3478 30140; do
    stun "$port" || echo "Warning: no answer from UDP $port. Does the provider's firewall let in UDP 3478 and 30100-30140?" >&2
  done
}

# ---- A new server ----

install_server() {
  remote '
    command -v apt-get >/dev/null || { echo "Only for Debian and Ubuntu." >&2; exit 1; }
    for f in /etc/systemd/system/$NAME.service /etc/nginx/conf.d/$NAME.conf; do
      if [ -e "$f" ] && ! grep -q "Written by assist/deploy" "$f"; then echo "$f was not written by this script; use update." >&2; exit 1; fi
    done
    if ! systemctl is-active --quiet "$NAME"; then
      used=$(ss -Hlnptu "( sport = :3478 or sport = :8790 or ( sport >= :30100 and sport <= :30140 ) )")
      [ -z "$used" ] || { echo "Other programs use the ports it needs:" >&2; echo "$used" >&2; exit 1; }
    fi
    if ! systemctl is-active --quiet nginx; then
      used=$(ss -Hlntp "( sport = :80 or sport = :443 )")
      [ -z "$used" ] || { echo "Nginx needs TCP 80 and 443, but other programs use them:" >&2; echo "$used" >&2; exit 1; }
    fi
    [ "$(cut -f1 /proc/sys/net/ipv4/ip_local_port_range)" -gt 30140 ] || echo "Warning: temporary ports of the system overlap 30100-30140."
    packages="nginx"; [ -n "$CERT_DIR" ] || packages="nginx certbot"
    export DEBIAN_FRONTEND=noninteractive
    dpkg -s $packages >/dev/null 2>&1 || { apt-get -qq update; apt-get -qq install -y --no-install-recommends $packages >/dev/null; }
    id "$NAME" >/dev/null 2>&1 || useradd --system --user-group --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin "$NAME"
    install -d -m 750 -o root -g "$NAME" "/etc/$NAME"'

  upload

  local key
  if ! remote '[ -s "/etc/$NAME/login.key" ]'; then
    remote '
      umask 077
      "$NEW/relay" -new-login-key > "/etc/$NAME/.new"
      chown root:"$NAME" "/etc/$NAME/.new"; chmod 640 "/etc/$NAME/.new"; mv "/etc/$NAME/.new" "/etc/$NAME/login.key"'
    key=$(remote 'cat "/etc/$NAME/login.key"')
    echo "Key for your authenticator app (time based), to sign in with its codes: $key"
  fi

  # Behind a cloud provider's NAT the server does not hold its public address itself.
  local listen
  listen=$(remote 'if ip -4 -o addr | grep -qF " $PUBLIC_IP/"; then echo "$PUBLIC_IP"; else ip -4 route get 1.1.1.1 | sed -nE "s/.* src ([0-9.]+).*/\1/p"; fi')
  [ -n "$listen" ] || die "The server has no IPv4 address."
  local certs=${CERT_DIR:-/etc/letsencrypt/live/$DOMAIN}
  fill() { sed "s#@NAME@#$NAME#g; s#@DOMAIN@#$DOMAIN#g; s#@PUBLIC_IP@#$PUBLIC_IP#g; s#@LISTEN_IP@#$listen#g; s#@CERT_DIR@#$certs#g" "$here/$1"; }
  fill relay.service | remote_with 'cat > "/etc/systemd/system/$NAME.service"; systemctl daemon-reload; systemctl enable --quiet "$NAME"'

  remote '
    if command -v ufw >/dev/null && ufw status | grep -q "^Status: active"; then
      for rule in 80/tcp 443/tcp 3478/tcp 3478/udp 30100:30140/udp; do ufw allow "$rule" comment "remote assist" >/dev/null; done
    fi'

  if [ -z "$CERT_DIR" ]; then
    remote '
      mkdir -p /var/www/$NAME
      cat > /etc/nginx/conf.d/$NAME-http.conf <<EOF
# Written by assist/deploy/deploy.sh
server {
    listen 80;
    server_name $DOMAIN;
    location /.well-known/acme-challenge/ { root /var/www/$NAME; }
    location / { return 301 https://\$host\$request_uri; }
}
EOF
      nginx -t 2>/dev/null; systemctl reload-or-restart nginx
      if [ ! -e "/etc/letsencrypt/live/$DOMAIN/fullchain.pem" ]; then
        getent ahostsv4 "$DOMAIN" | grep -qF "$PUBLIC_IP" || { echo "Point the DNS record of $DOMAIN to $PUBLIC_IP, then run install again." >&2; exit 1; }
        certbot certonly --quiet --non-interactive --agree-tos --register-unsafely-without-email \
          --webroot -w "/var/www/$NAME" -d "$DOMAIN" --deploy-hook "systemctl reload nginx"
      fi'
  fi
  fill nginx.conf | remote_with 'cat > "/etc/nginx/conf.d/$NAME.conf"; nginx -t 2>&1 | grep -v "syntax is ok\|test is successful" || true; nginx -t 2>/dev/null; systemctl reload-or-restart nginx || { journalctl -u nginx -n 20 --no-pager >&2; exit 1; }'

  swap
  remote 'restart_relay' # Its settings may be new even if the relay is not.
  check || die "It is installed but does not work. A firewall of the provider must let in TCP 443 and 3478, UDP 3478 and 30100-30140."
  echo "Ready: https://$DOMAIN"
}

# The relay's /tmp is its own (PrivateTmp) and goes with it. Everything there is done as the relay's user,
# so a link planted in it cannot lead root anywhere.
trace() {
  local inside='pid=$(systemctl show -p MainPID --value "$NAME"); [ "$pid" != 0 ] || { echo "The relay does not run." >&2; exit 1; }
    inside() { nsenter -t "$pid" -m setpriv --reuid "$(id -u "$NAME")" --regid "$(id -g "$NAME")" --clear-groups sh -c "umask 077; cd /tmp/trace && { $1; }"; }
    inside true 2>/dev/null || { echo "This relay keeps no notes; update it." >&2; exit 1; }'
  case ${1:-} in
    on) printf '%s\n' "${2:-}" | remote_with "$inside"'
      inside "cat > new; rm -f status; mv new on"
      for _ in {1..25}; do
        if inside "test -s status"; then inside "cat status"; exit; fi
        sleep 0.2
      done
      echo "The relay did not react." >&2; exit 1' ;;
    show) remote "$inside"'
      inside "if [ -e log ]; then cat log; else echo No notes. >&2; fi"' ;;
    # The relay looks once a second; after that nothing new is written.
    off) remote "$inside"'
      inside "rm -f on"; sleep 2; inside "rm -f log log.new status"' ;;
    *) die "trace on [computer], trace show or trace off" ;;
  esac
}

case $2 in
  install) install_server ;;
  update)
    remote '[ -e "$APP/relay" ]' || die "Nothing is installed there; use install."
    upload
    swap || { rollback; die "Went back to the version before."; }
    check || { rollback; die "Went back to the version before."; }
    echo "Updated: https://$DOMAIN" ;;
  trace) trace "${3:-}" "${4:-}" ;;
  rollback) rollback; echo "Went back to the version before." ;;
  *) die "install, update, rollback or trace" ;;
esac
