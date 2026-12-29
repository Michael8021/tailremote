#!/usr/bin/env bash
# The end to end test across simulated routers (Linux, root):
#   nat.sh <relay> <devhost> <enginehost> <h264> <chromium>
# Each case has a viewer and a host behind a router of their own, and the relay between them.
#   cone: an ordinary home router    strict: gives every destination another port    noudp: drops UDP
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
relay=$1 devhost=$2 engine=$3 video=$4 chromium=$5
work=$(mktemp -d)
public=203.0.113.1

side() { # side <name> <kind> <public net prefix> <offset>
  local n=$1 kind=$2 gateway=$3.$(($4 + 1)) address=$3.$(($4 + 2))
  ip netns add "$n"
  ip netns add "$n-nat"
  ip link add "$n-up" type veth peer name wan netns "$n-nat"
  ip addr add "$gateway/30" dev "$n-up"
  ip link set "$n-up" up
  ip -n "$n-nat" link add lan type veth peer name eth0 netns "$n"
  ip -n "$n-nat" addr add "$address/30" dev wan
  ip -n "$n-nat" addr add 10.0.0.1/24 dev lan
  ip -n "$n" addr add 10.0.0.2/24 dev eth0
  ip -n "$n" link set lo up
  ip -n "$n" link set eth0 up
  for d in lo wan lan; do ip -n "$n-nat" link set dev "$d" up; done
  ip -n "$n-nat" route add default via "$gateway"
  ip -n "$n" route add default via 10.0.0.1
  ip netns exec "$n-nat" sysctl -qw net.ipv4.ip_forward=1
  local random=
  [ "$kind" != strict ] || random=--random-fully
  # shellcheck disable=SC2086
  ip netns exec "$n-nat" iptables -t nat -A POSTROUTING -o wan -j MASQUERADE $random
  [ "$kind" != noudp ] || ip netns exec "$n-nat" iptables -A FORWARD -p udp -j DROP
}

ip link add assist0 type dummy
ip addr add "$public/32" dev assist0
ip link set assist0 up
sysctl -qw net.ipv4.ip_forward=1
iptables -I FORWARD -j ACCEPT
# The routers are far apart: a packet sent with a short reach opens the sender's and stops here.
iptables -I FORWARD -m ttl --ttl-lt 10 -j DROP

run() { # run <number> <viewer kind> <host kind> <expected path>
  local i=$1 v=v$1 h=h$1
  printf '#!/bin/sh\nexec ip netns exec %s "%s" "$@"\n' "$v" "$chromium" >"$work/$v"
  printf '#!/bin/sh\nexec ip netns exec %s "%s" "$@"\n' "$h" "$devhost" >"$work/$h"
  chmod +x "$work/$v" "$work/$h"
  node "$here/assist.mjs" --relay "$relay" --host "$work/$h" --engine "$engine" --video "$video" --port $((18790 + i * 200)) \
    --public "$public" --host-ip 10.0.0.2 --browser "$work/$v" --expect "$4" >"$work/$i.log" 2>&1 &&
    touch "$work/$i.passed"
}

n=0 failed=0
declare -a names
check() {
  side "v$n" "$1" 198.51.100 $((n * 4))
  side "h$n" "$2" 192.0.2 $((n * 4))
  names[n]="viewer $1, host $2: $3"
  run "$n" "$@" &
  n=$((n + 1))
  # Three browsers at a time is what a small machine can decode video in.
  [ $((n % 3)) != 0 ] || wait
}
check cone cone 'direct'
check cone strict 'peer-relay · their network allows no direct path'
check strict cone 'peer-relay · your network or proxy allows no direct path'
check cone noudp 'peer-relay · UDP blocked on their network'
check noudp cone 'peer-relay · UDP blocked on your network'
check noudp noudp 'peer-relay · UDP blocked on your network'
wait
for i in "${!names[@]}"; do
  if [ -e "$work/$i.passed" ]; then
    echo "PASS ${names[i]}"
    grep firstFrameMs "$work/$i.log"
  else
    failed=1
    echo "FAIL ${names[i]}"
    cat "$work/$i.log"
  fi
done
exit $failed
