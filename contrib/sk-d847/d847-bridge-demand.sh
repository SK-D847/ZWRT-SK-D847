#!/bin/sh
set -eu
seconds=${1:-60}
profile=${2:-demand}
case "$profile" in demand|local-tx) ;; *) exit 2 ;; esac
case "$seconds" in ''|*[!0-9]*) exit 2 ;; esac
[ "$seconds" -ge 5 ] && [ "$seconds" -le 3600 ] || exit 2
[ "$(cat /tmp/sysinfo/board_name)" = skyworth,sk-d847 ]
[ "$(uci -q get network.lan.d847_mode)" = bridge ]
[ "$(cat /sys/devices/system/cpu/online)" = 0-1 ]
param=/sys/module/zx279131_eth/parameters/d847_l2_auto
wifi=/sys/class/net/phy1-ap0/statistics
lock=/tmp/d847-bridge-demand.lock
[ -w "$param" ] && [ "$(cat "$param")" = Y ] || exit 1
mkdir "$lock" || exit 1
owned=0
worker=
original=
cleanup() {
	set +e
	if [ "$owned" = 1 ] && [ "$(uci -q get network.lan.d847_mode)" = bridge ]; then
		echo Y > "$param" || echo "Failed to restore d847_l2_auto" >&2
	fi
	if [ -n "$worker" ] && [ -n "$original" ] &&
	   [ "$(cat "/proc/$worker/comm" 2>/dev/null)" = "mt76-tx phy0" ] &&
	   [ "$(awk '/^Cpus_allowed_list:/ {print $2}' "/proc/$worker/status")" = 1 ]; then
		taskset -pc "$original" "$worker" || echo "Failed to restore mt76-tx" >&2
	fi
	rmdir "$lock"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
if [ "$profile" = local-tx ]; then
	for f in /proc/[0-9]*/comm; do
		read -r name < "$f" || continue
		[ "$name" = "mt76-tx phy0" ] || continue
		[ -z "$worker" ] || exit 1
		p=${f%/comm}
		worker=${p##*/}
	done
	[ -n "$worker" ] || exit 1
	original=$(awk '/^Cpus_allowed_list:/ {print $2}' "/proc/$worker/status")
	[ -n "$original" ] || exit 1
	taskset -pc 1 "$worker"
fi
read -r rx < "$wifi/rx_bytes"
read -r tx < "$wifi/tx_bytes"
idle=0
while [ "$seconds" -gt 0 ]; do
	sleep 1
	seconds=$((seconds - 1))
	read -r r < "$wifi/rx_bytes"
	read -r t < "$wifi/tx_bytes"
	[ "$r" -ge "$rx" ] && [ "$t" -ge "$tx" ] || exit 1
	up=$((r-rx))
	down=$((t-tx))
	rx=$r
	tx=$t
	read -r state < "$param"
	if [ "$owned" = 1 ]; then
		[ "$state" = N ] || exit 1
		if [ "$up" -ge 2500000 ] || [ "$down" -ge 2500000 ]; then
			[ "$(uci -q get network.lan.d847_mode)" = bridge ] || exit 1
			echo Y > "$param"
			owned=0
			idle=0
			echo "learn rx=$up tx=$down"
		fi
	else
		[ "$state" = Y ] || exit 1
		if [ "$up" -lt 1000000 ] && [ "$down" -lt 1000000 ]; then
			idle=$((idle+1))
		else
			idle=0
		fi
		if [ "$idle" -ge 3 ]; then
			[ "$(uci -q get network.lan.d847_mode)" = bridge ] || exit 1
			owned=1
			echo N > "$param"
			echo "idle rx=$up tx=$down"
		fi
	fi
done
