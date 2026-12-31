#!/usr/bin/env bash
# The end to end test across simulated routers (Linux, root):
#   nat.sh <relay> <devhost> <enginehost> <h264> <chromium>
# With LATENCY set, it measures how long frames take through the relay instead.
# Each case has a viewer and a host behind a router of their own, and the relay between them.
#   cone: an ordinary home router    strict: gives every destination another port    noudp: drops UDP
#   proxied: cone toward the relay, strict toward everyone else
#   open: cone that lets in everybody, not only those who were sent something
#   counting: like strict, but the ports follow each other
#   separate: like counting, but with a count of its own for every destination    upnp: cone that opens ports when asked
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
relay=$1 devhost=$2 engine=$3 video=$4 chromium=$5
work=$(mktemp -d)
public=203.0.113.1 other=203.0.113.2

# So that it can run again on the same machine.
clean() {
  local n
  for n in $(ip netns list | grep -oE '^[vh][0-9]+(-nat)?'); do
    ip netns pids "$n" | xargs -r kill 2>/dev/null || true
    ip netns del "$n"
  done
  for n in $(ip -o link | grep -oE ' [vh][0-9]+-up'); do ip link del "$n" 2>/dev/null || true; done
  ip link del assist0 2>/dev/null || true
  iptables -D FORWARD -j ACCEPT 2>/dev/null || true
  iptables -D FORWARD -m ttl --ttl-lt 10 -j DROP 2>/dev/null || true
  rm -rf "$work"
}
trap clean EXIT

side() { # side <name> <kind> <public net prefix> <offset>
  local n=$1 kind=$2 gateway=$3.$(($4 + 1)) address=$3.$(($4 + 2))
  ip netns add "$n"
  ip netns add "$n-nat"
  # Its address appears a second or two later, and Chromium then drops what it is loading (ERR_NETWORK_CHANGED).
  ip netns exec "$n" sysctl -qw net.ipv6.conf.all.disable_ipv6=1 net.ipv6.conf.default.disable_ipv6=1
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
  # The UPnP daemon knows only the older kind of table.
  local random= iptables=iptables
  [ "$kind" != upnp ] || iptables=iptables-legacy
  [ "$kind" != strict ] && [ "$kind" != proxied ] || random=--random-fully
  [ "$kind" != proxied ] || ip netns exec "$n-nat" iptables -t nat -A POSTROUTING -o wan -d "$public" -j MASQUERADE
  if [ "$kind" = counting ]; then
    local ports
    ports=$(for p in $(seq 0 899); do printf '%d : %d, ' "$p" $((3000 + p)); done)
    printf 'table ip count {\n chain out {\n  type nat hook postrouting priority 90;\n  oifname "wan" ip protocol udp snat to %s : numgen inc mod 900 map { %s }\n }\n}\n' \
      "$address" "${ports%, }" | ip netns exec "$n-nat" nft -f -
  fi
  if [ "$kind" = separate ]; then
    count() { # count <what the packet is for> <first port>
      printf '  oifname "wan" ip protocol udp %s snat to %s : numgen inc mod 900 map { %s }\n' "$1" "$address" \
        "$(for p in $(seq 0 899); do printf '%d : %d, ' "$p" $(($2 + p)); done | sed 's/, $//')"
    }
    { printf 'table ip count {\n chain out {\n  type nat hook postrouting priority 90;\n'
      count "ip daddr $public udp dport $((13790 + $4 * 50))" 3000 # Where assist.mjs puts the STUN server.
      count "ip daddr $public" 8000
      count "ip daddr $other" 12000
      count '' 30000
      printf ' }\n}\n'; } | ip netns exec "$n-nat" nft -f -
  fi
  # shellcheck disable=SC2086
  ip netns exec "$n-nat" "$iptables" -t nat -A POSTROUTING -o wan -j MASQUERADE $random
  if [ "$kind" = upnp ]; then
    printf 'ext_ifname=wan\nlistening_ip=lan\nenable_natpmp=no\nenable_upnp=yes\nsecure_mode=yes\nport=5000\nuuid=00000000-0000-0000-0000-000000000000\nallow 1024-65535 10.0.0.0/24 1024-65535\n' >"$work/$n.conf"
    ip -n "$n-nat" route add 239.0.0.0/8 dev lan
    ip -n "$n" route add 239.0.0.0/8 dev eth0
    ip netns exec "$n-nat" "$iptables" -t nat -N MINIUPNPD
    ip netns exec "$n-nat" "$iptables" -t nat -A PREROUTING -i wan -j MINIUPNPD
    ip netns exec "$n-nat" "$iptables" -N MINIUPNPD
    ip netns exec "$n-nat" "$iptables" -A FORWARD -i wan ! -o wan -j MINIUPNPD
    ip netns exec "$n-nat" "$iptables" -t nat -N MINIUPNPD-POSTROUTING
    # In a subshell of its own, or "wait" below would wait for it as well.
    (ip netns exec "$n-nat" miniupnpd -d -f "$work/$n.conf" >"$work/$n-upnp.log" 2>&1 &)
  fi
  # What the line of this side is like, both ways. Large offloaded packets would hide the queue.
  if [ -n "${5:-}" ]; then
    ethtool -K "$n-up" tso off gso off gro off >/dev/null
    ip netns exec "$n-nat" ethtool -K wan tso off gso off gro off >/dev/null
    # shellcheck disable=SC2086
    tc qdisc add dev "$n-up" root netem $5
    # shellcheck disable=SC2086
    ip netns exec "$n-nat" tc qdisc add dev wan root netem $5
  fi
  [ "$kind" != open ] || ip netns exec "$n-nat" iptables -t nat -A PREROUTING -i wan -p udp -j DNAT --to-destination 10.0.0.2
  [ "$kind" != noudp ] || ip netns exec "$n-nat" iptables -A FORWARD -p udp -j DROP
}

modprobe -a iptable_nat iptable_filter
ip link add assist0 type dummy
ip addr add "$public/32" dev assist0
ip addr add "$other/32" dev assist0
ip link set assist0 up
sysctl -qw net.ipv4.ip_forward=1
iptables -I FORWARD -j ACCEPT
# The routers are far apart: a packet sent with a short reach opens the sender's and stops here.
iptables -I FORWARD -m ttl --ttl-lt 10 -j DROP

run() { # run <number> <viewer kind> <host kind> <expected path>
  local i=$1 v=v$1 h=h$1
  printf '#!/bin/sh\nexec ip netns exec %s "%s" "$@"\n' "$v" "$chromium" >"$work/$v"
  printf '#!/bin/sh\nexec ip netns exec %s env TR_GATEWAY=10.0.0.1 "%s" "$@"\n' "$h" "$devhost" >"$work/$h"
  chmod +x "$work/$v" "$work/$h"
  local trace=
  if [ -z "${LATENCY:-}" ]; then
    case "$2 $3" in 'cone strict') trace=relay ;; 'cone cone') trace=direct ;; 'open strict') trace=port ;; esac
  fi
  node "$here/assist.mjs" --relay "$relay" --host "$work/$h" --engine "$engine" --video "$video" --port $((18790 + i * 200)) \
    --public "$public" --other "$other" --host-ip 10.0.0.2 --browser "$work/$v" --expect "$4" ${trace:+--trace "$trace"} ${6:+--max-latency "$6"} >"$work/$i.log" 2>&1 &&
    { touch "$work/$i.passed"; return; }
  # What the routers still know, before they forget it.
  for r in "$v" "$h"; do echo "router $r"; ip netns exec "$r-nat" conntrack -L -p udp; done >>"$work/$i.log" 2>&1 || true
}

n=0 failed=0
declare -a names
check() { # check <viewer kind> <host kind> <expected path> [netem of each line] [median latency limit in ms]
  side "v$n" "$1" 198.51.100 $((n * 4)) "${4:-}"
  side "h$n" "$2" 11.0.2 $((n * 4)) "${4:-}" # Not a documentation address: the UPnP daemon refuses those.
  names[n]="viewer $1, host $2: $3${4:+ [$4]}"
  run "$n" "$@" &
  n=$((n + 1))
  # Three browsers at a time is what a small machine can decode video in.
  [ $((n % 3)) != 0 ] || wait
}
if [ "${LATENCY:-}" ]; then
  # Through the relay: over UDP, over TCP from the viewer, over a WebSocket from the host. Each line
  # takes 10 ms one way, so 20 ms in all is what the distance costs.
  for line in 'delay 10ms limit 1000' 'delay 10ms rate 4mbit limit 100' 'delay 10ms loss 1% limit 1000'; do
    check strict cone 'peer-relay · your network or proxy allows no direct path' "$line" 80
    check noudp cone 'peer-relay · UDP blocked on your network' "$line" 120
    check cone noudp 'peer-relay · UDP blocked on their network' "$line" 120
  done
else
  check cone cone 'direct'
  check cone strict 'peer-relay · their network allows no direct path'
  check strict cone 'peer-relay · your network or proxy allows no direct path'
  check proxied cone 'peer-relay · your network or proxy allows no direct path'
  check strict upnp 'direct'
  check open strict 'direct'
  check counting cone 'direct'
  check separate cone 'direct'
  check cone noudp 'peer-relay · UDP blocked on their network'
  check noudp cone 'peer-relay · UDP blocked on your network'
  check noudp noudp 'peer-relay · UDP blocked on your network'
fi
wait
for i in "${!names[@]}"; do
  if [ -e "$work/$i.passed" ]; then
    echo "PASS ${names[i]}"
    grep '^{' "$work/$i.log"
  else
    failed=1
    echo "FAIL ${names[i]}"
    cat "$work/$i.log"
    tail -n 20 "$work/h$i-upnp.log" 2>/dev/null || true
  fi
done
exit $failed
