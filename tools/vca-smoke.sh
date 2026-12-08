#!/bin/sh
# VCA2 smoke test: reset -> attach disk -> boot -> ping -> ssh -> temperature
# -> clean shutdown, one node at a time (cooling). Run as root on the host.
#   NODES="0 1 2" KEEP=0 ./vca-smoke.sh
# KEEP=1 leaves the last node running (for follow-up tests).
NODES=${NODES:-"0 1 2"}
KEEP=${KEEP:-0}
IMGDIR=${IMGDIR:-/home/shalasere/vca-images/persistent}
KEY=${KEY:-/home/shalasere/.ssh/id_ed25519_vcanode}
BOOT_TIMEOUT=${BOOT_TIMEOUT:-90}
V=/usr/sbin/vcactl

v() { $V "$@" 2>&1 | grep -av "named mutex"; }
state() { v status 0 "$1" | sed 's/.*STATE: //'; }
wait_state() {	# node, state, seconds
	t=0
	while [ $t -lt "$3" ]; do
		[ "$(state "$1")" = "$2" ] && return 0
		sleep 3; t=$((t + 3))
	done
	return 1
}
img() { [ "$1" = 0 ] && echo "$IMGDIR/node0-ubuntu16.04-2.3.26.vcad" || echo "$IMGDIR/node$1.vcad"; }
nssh() { n=$1; shift; ssh -i "$KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
	-o LogLevel=ERROR -o ConnectTimeout=6 -o BatchMode=yes "root@172.31.$((n + 1)).1" "$@"; }

pgrep -x vcactld >/dev/null || { echo "FAIL: vcactld not running"; exit 2; }
rc=0; last=
for n in $NODES; do
	fail=
	for o in $(seq 0 2); do
		[ "$o" != "$n" ] && [ "$(state "$o")" != power_off ] && v pwrbtn-long 0 "$o" >/dev/null
	done
	# Off nodes read "power_off" after a button event, but "bios_down" with the
	# link down when the driver was loaded with boot_power_on=0.
	if [ "$(state "$n")" = power_off ] ||
	   { [ "$(state "$n")" = bios_down ] && [ "$(cat /sys/class/vca/vca0$n/link_state 2>/dev/null)" = down ] &&
	     sleep 15 && [ "$(state "$n")" = bios_down ]; }; then
		v pwrbtn-short 0 "$n" >/dev/null
	fi
	wait_state "$n" bios_up 120 || fail="no bios_up after power-on"
	if [ -z "$fail" ]; then
		v reset 0 "$n" >/dev/null; sleep 6
		wait_state "$n" bios_up 150 || fail="no bios_up after reset ($(state "$n"))"
	fi
	if [ -z "$fail" ]; then
		v blockio open 0 "$n" vcablk0 RW "$(img "$n")" >/dev/null
		t0=$(date +%s)
		v boot 0 "$n" vcablk0 >/dev/null
		wait_state "$n" net_device_ready "$BOOT_TIMEOUT" || fail="boot stalled in $(state "$n")"
		bt=$(( $(date +%s) - t0 ))
	fi
	if [ -z "$fail" ]; then
		sleep 5
		rtt=$(ping -c 5 -W 2 "172.31.$((n + 1)).1" | sed -n 's|^rtt.*= [0-9.]*/\([0-9.]*\)/.*|\1|p')
		[ -n "$rtt" ] || fail="no ping"
		kver=$(nssh "$n" uname -r 2>/dev/null) || fail="${fail:+$fail; }no ssh"
		temp=$(v temp 0 "$n" | tr -cd '[:print:]\n' | sed -n 's/^Core [0-9]*: *+\([0-9]*\).*/\1/p' | sort -n | tail -1)
		[ -n "$temp" ] || fail="${fail:+$fail; }no temperature"
		blk=$(v blockio list 0 "$n" | awk '$3=="vcablk0"{print $4}')
		[ "$blk" = active ] || fail="${fail:+$fail; }blockio $blk"
	fi
	if [ -z "$fail" ]; then
		echo "PASS node $n: boot ${bt}s, ping ${rtt} ms, kernel $kver, max core ${temp} C"
	else
		echo "FAIL node $n: $fail"; rc=1
	fi
	last=$n
	if [ "$KEEP" = 1 ] && [ "$n" = "${NODES##* }" ] && [ -z "$fail" ]; then
		echo "node $n left running"
		break
	fi
	if [ "$(state "$n")" = net_device_ready ]; then
		v pwrbtn-short 0 "$n" >/dev/null
		wait_state "$n" power_off 120 || v pwrbtn-long 0 "$n" >/dev/null
	else
		v pwrbtn-long 0 "$n" >/dev/null
	fi
	wait_state "$n" power_off 30
	v blockio close 0 "$n" vcablk0 >/dev/null
done
exit $rc
