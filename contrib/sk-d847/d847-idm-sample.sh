#!/bin/sh
set -eu
count=${1:-30}
case "$count" in ''|*[!0-9]*) exit 2;; esac
[ "$count" -gt 0 ] && [ "$count" -le 3600 ] || exit 2
[ "$(cat /tmp/sysinfo/board_name)" = skyworth,sk-d847 ]
[ "$(uci -q get network.lan.d847_mode)" = bridge ]
[ "$(cat /sys/devices/system/cpu/online)" = 0-1 ]
pp=/sys/kernel/debug/zx279131-pp/offload
freq=/sys/devices/system/cpu/cpu0/cpufreq/stats/time_in_state
set -- /proc/stat /proc/interrupts /proc/net/dev "$pp" "$freq" /proc/uptime
for file do [ -r "$file" ] || exit 1; done
{
	while :; do
		cat "$@" || break
		[ "$count" -gt 0 ] || break
		count=$((count - 1))
		sleep 2
	done
} | awk -v expected="$count" '
BEGIN {
	OFS=","
	print "uptime_s,dt_s,up_Mbps,down_Mbps,busy_pct,cpu0_pct,cpu1_pct,softirq0_pct,softirq1_pct,avg_MHz,up_pps,down_pps,idm_tx_pps,idm_rx_pps,idm_irq_s,mt76_irq_s,pp_Mbps,idm_tx_drop,idm_rx_drop,unmapped,qmg_drop,wifi_rx_drop,wifi_tx_drop,flows"
}
/^cpu[01] / {
	i=substr($1,4)
	v["total" i]=$2+$3+$4+$5+$6+$7+$8+$9
	v["idle" i]=$5+$6
	v["soft" i]=$8
}
$NF=="zx279131-idm" {v["idm"]=$2+$3}
$NF=="mt7915e" {v["mt"]=$2+$3}
$1=="phy1-ap0:" {
	v["up"]=$2; v["down"]=$10; v["up_pkt"]=$3; v["down_pkt"]=$11
	v["rx_drop"]=$5; v["tx_drop"]=$13
}
/^up=/ || /^trace:/ {
	for(i=1;i<=NF;i++) if(split($i,p,"=")==2 && p[1] ~ /^(tx|rx|tx_drop|drops|unmapped|qmg_drop|ready)$/)
		v["pp_" p[1]]=p[2]+0
}
/^flows_active:/ {flows=$2; v["hw"]=$NF+0}
NF==2 && $1 ~ /^[0-9]+$/ {v["ticks"]+=$2; v["khz"]+=$1*$2}
NF==2 && $1 ~ /^[0-9]+\.[0-9]+$/ {
	if(length(v)!=24 || v["pp_ready"]!=1) {
		print "Incomplete counters or inactive IDM" > "/dev/stderr"; exit 1
	}
	if(t) {
		dt=$1-t
		for(k in v) {
			d[k]=v[k]-prev[k]
			if(d[k]<0) {print "Counter reset: " k > "/dev/stderr"; exit 1}
		}
		if(dt<=0 || !d["total0"] || !d["total1"] || !d["ticks"]) exit 1
		for(i=0;i<2;i++) {
			b[i]=100*(1-d["idle" i]/d["total" i])
			s[i]=100*d["soft" i]/d["total" i]
		}
		m=8/1000000/dt
		print $1,dt,d["up"]*m,d["down"]*m,(b[0]+b[1])/2,b[0],b[1],s[0],s[1],d["khz"]/d["ticks"]/1000,d["up_pkt"]/dt,d["down_pkt"]/dt,d["pp_tx"]/dt,d["pp_rx"]/dt,d["idm"]/dt,d["mt"]/dt,d["hw"]*m,d["pp_tx_drop"],d["pp_drops"],d["pp_unmapped"],d["pp_qmg_drop"],d["rx_drop"],d["tx_drop"],flows
		fflush()
		rows++
	}
	t=$1
	for(k in v) prev[k]=v[k]
	delete v
}
END {if(rows!=expected) exit 1}'
