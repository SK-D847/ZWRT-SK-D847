#!/bin/sh
set -eu
param=/sys/module/zx279131_eth/parameters/d847_direct
pp=/sys/kernel/debug/zx279131-pp/offload
[ "$(cat /tmp/sysinfo/board_name)" = skyworth,sk-d847 ]
[ "$(cat /sys/devices/system/cpu/online)" = 0-1 ]
[ "$(uci -q get network.lan.d847_mode)" = bridge ]
[ -r "$pp" ] && [ -w "$param" ] || exit 1
saved=$(cat "$param")
case "$saved" in Y|N) ;; *) exit 1 ;; esac
trap 'printf "%s\n" "$saved" > "$param"' EXIT
trap 'exit 1' HUP INT TERM

snapshot() {
	awk '
	/^cpu[01] / {
		i=substr($1,4)
		t[i]=$2+$3+$4+$5+$6+$7+$8+$9
		idle[i]=$5+$6
		soft[i]=$8
	}
	$1=="phy1-ap0:" {up=$2; down=$10; wd=$5+$13}
	/^up=/ || /^trace:/ {
		for(i=1;i<=NF;i++) if(split($i,p,"=")==2) v[p[1]]=p[2]
	}
	/^bridge_direct:/ {split($2,p,"="); direct=p[2]}
	END {
		if (v["ready"]!=1 || !t[0] || !t[1] || up=="" || direct=="" ||
		    v["tx"]=="" || v["tx_drop"]=="" || v["drops"]=="" ||
		    v["unmapped"]=="" || v["qmg_drop"]=="") exit 1
		printf "%.2f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f\n", $1,t[0],idle[0],soft[0],t[1],idle[1],soft[1],up,down,v["tx"],direct,v["tx_drop"],v["drops"],v["unmapped"],v["qmg_drop"],wd
	}' /proc/stat /proc/net/dev "$pp" /proc/uptime
}

snapshot >/dev/null
rows=
for mode in N Y Y N; do
	printf '%s\n' "$mode" > "$param"
	sleep 1
	[ "$(cat "$param")" = "$mode" ]
	first=$(snapshot)
	sleep 3
	last=$(snapshot)
	[ "$(cat "$param")" = "$mode" ]
	rows="$rows$mode $first $last
"
done
printf '%s\n' "$saved" > "$param"
[ "$(cat "$param")" = "$saved" ]
trap - EXIT HUP INT TERM

printf '%s' "$rows" | awk '
BEGIN {print "direct,up_Mbps,down_Mbps,busy_pct,cpu0_pct,cpu1_pct,soft0_pct,soft1_pct,idm_tx,direct_tx,tx_drop,rx_drop,unmapped,qmg_drop,wifi_drops,core_ms_per_Gbit"}
{
	if(NF!=33) exit 1
	for(i=1;i<=16;i++) {
		d[i]=$(i+17)-$(i+1)
		if(d[i]<0) exit 1
	}
	if(!d[1] || !d[2] || !d[5]) exit 1
	u=d[8]*8/1e6/d[1]; v=d[9]*8/1e6/d[1]
	a=100*(1-d[3]/d[2]); b=100*(1-d[6]/d[5])
	cost=u>0 ? 10000*(a+b)/u : -1
	printf "%s,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.2f\n",$1,u,v,(a+b)/2,a,b,100*d[4]/d[2],100*d[7]/d[5],d[10],d[11],d[12],d[13],d[14],d[15],d[16],cost
	if(u<500 || v>u/5 || !d[10] || ($1=="N" && d[11]) ||
	   ($1=="Y" && !d[11]) || d[12]+d[13]+d[14]+d[15]+d[16]) reject=1
	if(!lo || u<lo) lo=u
	if(u>hi) hi=u
	ms[$1]+=(a+b)*10*d[1]; gb[$1]+=d[8]*8/1e9
}
END {
	if(NR!=4 || reject || hi>lo*1.10 || !gb["N"] || !gb["Y"] || !ms["N"]) {
		print "Inconclusive: check rate, direction, hits, counter resets and drops" > "/dev/stderr"
		exit 1
	}
	printf "OFF %.2f ON %.2f core-ms/Gbit, change %+.2f%%\n",ms["N"]/gb["N"],ms["Y"]/gb["Y"],100*(ms["Y"]/gb["Y"]*gb["N"]/ms["N"]-1) > "/dev/stderr"
}'
