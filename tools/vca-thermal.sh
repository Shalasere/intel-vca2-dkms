#!/bin/sh
# VCA2 thermal guard, run every minute by vca-thermal.timer (as root).
#  - powers a node off when its hottest core reaches MAX_TEMP
#  - powers a node off when it has idled in BIOS for BIOS_IDLE_MIN minutes
#    (nodes in BIOS run hot and report no temperature)
# A node run by vca-node@N.service is stopped through its unit instead, so
# the unit does not stay "active" and vcablk0 gets closed.
# Settings: /etc/default/vca-thermal
MAX_TEMP=85
BIOS_IDLE_MIN=10
[ -r /etc/default/vca-thermal ] && . /etc/default/vca-thermal
V=/usr/sbin/vcactl
RUN=/run/vca-thermal
mkdir -p $RUN
unit_active() { systemctl is-active --quiet "vca-node@$1.service" 2>/dev/null; }
stop_unit() { systemctl stop --no-block "vca-node@$1.service"; }
now=$(date +%s)
for n in 0 1 2; do
	st=$($V status 0 $n 2>/dev/null | sed -n 's/.*STATE: //p')
	case "$st" in
	bios_up|bios_ready|bios_down)
		f=$RUN/bios_since.$n
		[ -f $f ] || echo $now > $f
		if [ $(( (now - $(cat $f)) / 60 )) -ge "$BIOS_IDLE_MIN" ]; then
			logger -t vca-thermal "node $n idle in BIOS (${st}) for ${BIOS_IDLE_MIN} min: powering off"
			$V pwrbtn-long 0 $n >/dev/null 2>&1
			unit_active $n && stop_unit $n
			rm -f $f
		fi
		;;
	net_device_ready|os_ready|dhcp_done|dhcp_in_progress|dhcp_error|net_device_no_ip)
		rm -f $RUN/bios_since.$n
		t=$($V temp 0 $n 2>/dev/null | tr -cd '[:print:]\n' |
			sed -n 's/^Core [0-9]*: *+\([0-9]*\).*/\1/p' | sort -n | tail -1)
		if [ -n "$t" ] && [ "$t" -ge "$MAX_TEMP" ]; then
			logger -t vca-thermal "node $n at ${t} C (limit ${MAX_TEMP}): powering off"
			if unit_active $n; then stop_unit $n
			else $V pwrbtn-short 0 $n >/dev/null 2>&1; fi
			echo $now > $RUN/hot.$n
		elif [ -f $RUN/hot.$n ] && [ $((now - $(cat $RUN/hot.$n))) -ge 120 ]; then
			logger -t vca-thermal "node $n still up 2 min after shutdown request: forcing off"
			$V pwrbtn-long 0 $n >/dev/null 2>&1
			unit_active $n && stop_unit $n
			rm -f $RUN/hot.$n
		fi
		;;
	*)
		rm -f $RUN/bios_since.$n $RUN/hot.$n
		;;
	esac
done
