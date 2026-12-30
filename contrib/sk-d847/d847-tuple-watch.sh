#!/bin/sh
set -eu
seconds=${1:-60}
case "$seconds" in ''|*[!0-9]*) exit 2 ;; esac
[ "$seconds" -ge 5 ] && [ "$seconds" -le 3600 ] || exit 2
[ "$(cat /tmp/sysinfo/board_name)" = skyworth,sk-d847 ]
params=/sys/module/zx279131_eth/parameters
auto=$params/d847_l2_auto
pp=/sys/kernel/debug/zx279131-pp/offload
wifi=/sys/class/net/phy1-ap0/statistics
lock=/tmp/d847-bridge-demand.lock
enabled() {
	[ "$(uci -q get network.lan.d847_mode)" = bridge ] &&
	[ "$(cat "$params/d847_l2_tuple")" = Y ] &&
	[ "$(cat "$params/d847_l2_download")" = Y ]
}
enabled && [ -w "$auto" ] && [ "$(cat "$auto")" = Y ] || exit 1
command -v ucode >/dev/null
mkdir "$lock"
owned=0
restore() {
	if [ "$owned" = 1 ] && enabled && [ "$(cat "$auto")" = N ]; then
		echo Y > "$auto" || return 1
	fi
	owned=0
}
trap 'restore || echo "Check d847_l2_auto" >&2; rmdir "$lock"' EXIT
trap 'exit 1' HUP INT TERM

snapshot() {
	awk '
	/^up=/ {
		for(i=1;i<=NF;i++) if(split($i,p,"=")==2) v[p[1]]=p[2]
	}
	/^flows_active:/ {active=$2}
	/ UP L2 v4 proto=6 rule=0x2c in=[0-3] out=24 / {tuple=1}
	END {
		if(v["ready"]!=1 || v["rx"]!~/^[0-9]+$/ || active=="") exit 1
		print v["rx"], (active==1 && tuple ? 1 : 0)
	}' "$pp"
}
read -r tx < "$wifi/tx_packets"
read -r up < "$wifi/rx_bytes"
sample=$(snapshot)
rx=${sample% *}
cooldown=0
read -r start rest < /proc/uptime
until_time=$((${start%.*}+seconds))
while :; do
	sleep 1
	read -r now rest < /proc/uptime
	[ "${now%.*}" -lt "$until_time" ] || break
	read -r state < "$auto"
	[ "$state" = Y ] || exit 1
	read -r t < "$wifi/tx_packets"
	read -r u < "$wifi/rx_bytes"
	sample=$(snapshot)
	r=${sample% *}
	[ "$t" -ge "$tx" ] && [ "$u" -ge "$up" ] && [ "$r" -ge "$rx" ] || exit 1
	packets=$((t-tx))
	hits=$((r-rx))
	if [ "${sample#* }" = 1 ] && [ "$packets" -ge 20000 ] &&
	   [ "$((u-up))" -lt 4000000 ] && [ "$((hits*4))" -lt "$packets" ] &&
	   [ "${now%.*}" -ge "$cooldown" ]; then
		enabled && [ "$(cat "$auto")" = Y ] || exit 1
		owned=1
		echo N > "$auto"
		ucode -e 'sleep(250)'
		restore
		echo "refresh uptime=$now wifi_packets=$packets idm_rx=$hits"
		cooldown=$((${now%.*}+4))
	fi
	tx=$t
	up=$u
	rx=$r
done
