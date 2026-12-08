#!/bin/bash
# vca-node.sh start|stop|status N - run one VCA2 node (card 0, node N = 0..2)
# as a service. Called by vca-node@N.service; can also be run by hand as root.
#
# start: refuse if VCA_MAX_ACTIVE other nodes are not off; power on if off;
#        reset (mandatory before boot); blockio open; boot; wait for
#        net_device_ready and ping. On failure the node is powered off and
#        vcablk0 closed again. Starting a running node succeeds.
# stop:  ssh poweroff, else pwrbtn-short, else pwrbtn-long; blockio close.
#        Stopping an off node succeeds.
# status: print the state; exit 0 running, 3 off, 4 anything else.
#
# Exit codes: 0 ok, 1 failed, 2 usage/config/precondition, 3/4 status (above),
# 5 start refused (one-node rule), 6 another vca-node.sh holds the lock.
# Command sequence and state names follow tools/vca-smoke.sh.
# Config: /etc/vca/vca.conf (shared), /etc/vca/nodeN.conf (IMAGE=, MODE=).
set -u
PATH=/usr/sbin:/usr/bin:/sbin:/bin

VCA_MAX_ACTIVE=1
SSH_KEY=/home/shalasere/.ssh/id_ed25519_vcanode
BOOT_TIMEOUT=90
LOCK_WAIT=60
IMAGE=
MODE=RW
V=/usr/sbin/vcactl
LOCK=/run/vca-node.lock

say() { echo "vca-node $node: $*"; }
die() { rc=$1; shift; echo "vca-node ${node:-?}: ERROR: $*" >&2; exit "$rc"; }

[ "${1:-}" = settle ] && set -- settle all
[ $# -eq 2 ] || { echo "usage: $0 start|stop|status N | settle" >&2; exit 2; }
cmd=$1 node=$2
case "$node" in 0|1|2) ;; all) [ "$cmd" = settle ] || { node=; die 2 "node must be 0, 1 or 2"; } ;;
*) node=; die 2 "node must be 0, 1 or 2" ;; esac
[ -r /etc/vca/vca.conf ] && . /etc/vca/vca.conf
[ -r "/etc/vca/node$node.conf" ] && . "/etc/vca/node$node.conf"

v() { "$V" "$@" 2>&1 | grep -av "named mutex"; }
state() { v status 0 "$1" | sed -n 's/.*STATE: //p' | head -n 1; }
link() { cat "/sys/class/vca/vca0$1/link_state" 2>/dev/null; }
# Off nodes read "power_off" after a button event, but "bios_down" with the
# link down when the driver was loaded with boot_power_on=0.
is_off() {
	s=$(state "$1")
	[ "$s" = power_off ] || { [ "$s" = bios_down ] && [ "$(link "$1")" = down ]; }
}
# as is_off, but a bios_down/link-down must persist 15 s (as vca-smoke.sh)
is_off_settled() {
	[ "$(state "$1")" = power_off ] && return 0
	is_off "$1" && sleep 15 && is_off "$1"
}
is_up() { [ "$(state "$1")" = net_device_ready ]; }
wait_state() {	# node, state, seconds
	t=0
	while [ "$t" -lt "$3" ]; do
		[ "$(state "$1")" = "$2" ] && return 0
		sleep 3; t=$((t + 3))
	done
	return 1
}
wait_off() {	# node, seconds
	t=0
	while [ "$t" -lt "$2" ]; do
		is_off "$1" && return 0
		sleep 3; t=$((t + 3))
	done
	return 1
}
nodeip() { echo "172.31.$(($1 + 1)).1"; }
nssh() { n=$1; shift; timeout 20 ssh -i "$SSH_KEY" -o StrictHostKeyChecking=no \
	-o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=6 \
	-o BatchMode=yes "root@$(nodeip "$n")" "$@"; }
blk() { v blockio list 0 "$1" | awk '$3=="vcablk0"{print $4}'; }

# force off and close the disk; used by stop and by a failed start
force_off() {
	if ! is_off "$node"; then
		v pwrbtn-long 0 "$node" >/dev/null
		wait_off "$node" 30 || say "WARNING: still '$(state "$node")' after pwrbtn-long"
	fi
	v blockio close 0 "$node" vcablk0 >/dev/null
}

do_status() {
	s=$(state "$node")
	echo "node $node: state ${s:-unknown}, link $(link "$node"), vcablk0 $(blk "$node")"
	is_up "$node" && return 0
	is_off "$node" && return 3
	return 4
}

do_start() {
	if is_up "$node"; then
		say "already running ($(nodeip "$node"))"
		[ "$(blk "$node")" = active ] || say "WARNING: vcablk0 is '$(blk "$node")', not active"
		return 0
	fi
	[ -n "$IMAGE" ] || die 2 "IMAGE not set in /etc/vca/node$node.conf"
	[ -r "$IMAGE" ] || die 2 "image $IMAGE not readable"
	case "$MODE" in RW|RO) ;; *) die 2 "MODE must be RW or RO, not '$MODE'" ;; esac
	case "$VCA_MAX_ACTIVE" in [1-3]) ;; *) die 2 "VCA_MAX_ACTIVE must be 1..3" ;; esac

	# one-node rule (cooling)
	active=0 list=
	for o in 0 1 2; do
		[ "$o" = "$node" ] && continue
		is_off "$o" && continue
		active=$((active + 1)); list="$list node$o=$(state "$o")"
	done
	if [ "$active" -ge "$VCA_MAX_ACTIVE" ]; then
		die 5 "refusing to start: VCA_MAX_ACTIVE=$VCA_MAX_ACTIVE and not off:$list." \
			"Stop it first (systemctl stop vca-node@N) or raise VCA_MAX_ACTIVE in /etc/vca/vca.conf"
	fi

	# from here on a failure (or a systemd timeout) must leave the node off
	trap 'say "interrupted, powering off"; force_off; exit 1' TERM INT HUP
	fail=
	if is_off_settled "$node"; then
		say "powering on"
		v pwrbtn-short 0 "$node" >/dev/null
		wait_state "$node" bios_up 120 || fail="no bios_up after power-on ($(state "$node"))"
	fi
	if [ -z "$fail" ]; then
		say "reset"
		v reset 0 "$node" >/dev/null; sleep 6
		wait_state "$node" bios_up 150 || fail="no bios_up after reset ($(state "$node"))"
	fi
	if [ -z "$fail" ]; then
		v blockio close 0 "$node" vcablk0 >/dev/null	# stale open from earlier
		say "blockio open vcablk0 $MODE $IMAGE; boot"
		v blockio open 0 "$node" vcablk0 "$MODE" "$IMAGE" >/dev/null
		v boot 0 "$node" vcablk0 >/dev/null
		wait_state "$node" net_device_ready "$BOOT_TIMEOUT" ||
			fail="boot stalled in $(state "$node")"
	fi
	if [ -z "$fail" ]; then
		t=0
		until ping -c 1 -W 2 "$(nodeip "$node")" >/dev/null 2>&1; do
			[ "$t" -ge 30 ] && { fail="no ping from $(nodeip "$node")"; break; }
			sleep 3; t=$((t + 3))
		done
	fi
	if [ -z "$fail" ] && [ "$(blk "$node")" != active ]; then
		fail="vcablk0 is '$(blk "$node")', not active"
	fi
	if [ -n "$fail" ]; then
		say "start failed: $fail; powering off"
		force_off
		trap - TERM INT HUP
		return 1
	fi
	trap - TERM INT HUP
	say "running ($(nodeip "$node"), $IMAGE)"
}

do_stop() {
	if is_off "$node"; then
		v blockio close 0 "$node" vcablk0 >/dev/null
		say "already off"
		return 0
	fi
	if is_up "$node" && [ -r "$SSH_KEY" ] && ping -c 1 -W 2 "$(nodeip "$node")" >/dev/null 2>&1; then
		say "ssh poweroff"
		nssh "$node" poweroff >/dev/null 2>&1
		wait_off "$node" 60 || say "not off 60 s after ssh poweroff ($(state "$node"))"
	fi
	if is_up "$node"; then
		say "pwrbtn-short"
		v pwrbtn-short 0 "$node" >/dev/null
		wait_off "$node" 90 || say "not off 90 s after pwrbtn-short ($(state "$node"))"
	fi
	force_off
	is_off "$node" || { say "stop failed: node is '$(state "$node")'"; return 1; }
	say "off"
}

# After a host boot (driver loaded with boot_power_on=0) off nodes read
# "link_down", which is also what a powered node with its link gone reads, so
# is_off cannot accept it. Force every such node off once, so that the card
# starts from a known "power_off". Nodes owned by an active unit are left alone.
do_settle() {
	i=0
	while [ -z "$(state 0)" ] && [ $i -lt 30 ]; do sleep 1; i=$((i + 1)); done
	rc=0
	for n in 0 1 2; do
		node=$n
		[ "$(state "$n")" = link_down ] || continue
		systemctl -q is-active "vca-node@$n.service" 2>/dev/null && continue
		say "state link_down with no unit active: forcing off"
		v pwrbtn-long 0 "$n" >/dev/null
		wait_off "$n" 30 || { say "WARNING: still '$(state "$n")'"; rc=1; }
	done
	node=all
	return $rc
}

case "$cmd" in start|stop|status|settle) ;; *) die 2 "unknown command '$cmd' (start|stop|status|settle)" ;; esac
[ "$(id -u)" = 0 ] || die 2 "must run as root"
[ -x "$V" ] || die 2 "$V not found"
pgrep -x vcactld >/dev/null || die 2 "vcactld is not running"
[ "$cmd" = status ] && { do_status; exit $?; }
exec 9>"$LOCK"
flock -w "$LOCK_WAIT" 9 || die 6 "another vca-node.sh is busy (waited ${LOCK_WAIT} s)"
"do_$cmd"
