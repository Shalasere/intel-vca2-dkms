#!/bin/sh
# vca-reload.sh - unload and reload the VCA2 host driver stack (run as root
# on the host).
#
# Usage: vca-reload.sh [options] [plx87xx_param=value ...]
#
#   --allow-bios    also accept nodes in bios_up / bios_down / bios_ready
#                   (default: every node must be power_off)
#   --unload-only   stop the users and unload, do not load again
#   --load-only     only load (the stack must not be loaded)
#   --ko-dir DIR    insmod the .ko files found under DIR (e.g. a fresh
#                   build tree) instead of modprobe'ing the installed ones
#   --no-start      do not start vcactld and vca-thermal.timer afterwards
#   -n, --dry-run   print what would be done, change nothing
#   -h, --help
#
# Any NAME=VALUE argument is passed to plx87xx, e.g. boot_power_on=0 (leave
# node power alone at load; without it a VCA2 card powers every node on).
#
# Steps: refuse if a vca-node@N unit is active; check node states; stop
# vca-thermal.timer and vcactld; refuse if a VCA device file is open; rmmod
# in dependency order (each bounded to 30 s, stop at the first failure, never
# -f); load in the order of vca2-load-modules; start vcactld and the timer;
# print the node states.
# Safe to run again: modules that are not loaded are skipped.
#
# Run it from a console that does not depend on the VCA link (NanoKVM,
# serial, or ssh over the host's own NIC) and keep "dmesg -w" open.

PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH

VCACTLD=/usr/sbin/vcactld
TIMER=vca-thermal.timer
RMMOD_TIMEOUT=30
LOAD_TIMEOUT=60
LOCK=/run/vca-reload.lock

# Unload order (docs/TEARDOWN_AUDIT.md section 1.2): management clients,
# plx87xx, the DMA engine, blockio, vop, virtio, then the buses.
UNLOAD="vca_mgr_extd vca_mgr vca_csm plx87xx plx87xx_dma vcablk_bckend vcablkfe
	vop vca_virtio_net vca_vringh vca_virtio_ring vca_virtio vca_csa
	vca_csa_bus vca_mgr_extd_bus vca_mgr_bus vca_csm_bus vop_bus"
# Load order: debian/vca2-load-modules (vca_csa is never loaded on the host).
LOAD="vop_bus vop vca_csm_bus vca_mgr_bus vca_mgr_extd_bus vca_csa_bus
	vca_virtio vca_virtio_ring vca_vringh vca_virtio_net
	vcablkfe vcablk_bckend
	vca_csm vca_mgr vca_mgr_extd
	plx87xx_dma plx87xx"

allow_bios=0
do_unload=1
do_load=1
do_start=1
dry=0
kodir=
params=

say() { echo "vca-reload: $*"; }
die() { echo "vca-reload: ERROR: $*" >&2; exit 1; }
usage() { sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }

# run CMD...: execute, or print it in dry-run mode
run() {
	if [ "$dry" = 1 ]; then
		echo "  [dry-run] $*"
		return 0
	fi
	"$@"
}

while [ $# -gt 0 ]; do
	case "$1" in
	--allow-bios) allow_bios=1 ;;
	--unload-only) do_load=0; do_start=0 ;;
	--load-only) do_unload=0 ;;
	--ko-dir) [ $# -ge 2 ] || usage 1; kodir=$2; shift ;;
	--no-start) do_start=0 ;;
	-n|--dry-run) dry=1 ;;
	-h|--help) usage 0 ;;
	*=*)
		case "$1" in
		*[!A-Za-z0-9_=,.:-]*) die "bad plx87xx parameter: $1" ;;
		esac
		params="$params $1" ;;
	*) echo "unknown argument: $1" >&2; usage 1 ;;
	esac
	shift
done

[ "$(id -u)" = 0 ] || [ "$dry" = 1 ] || die "must run as root"
[ -z "$kodir" ] || [ -d "$kodir" ] || die "--ko-dir $kodir: not a directory"

if [ "$dry" = 0 ]; then
	mkdir "$LOCK" 2>/dev/null || die "another vca-reload is running ($LOCK)"
	trap 'rmdir "$LOCK" 2>/dev/null' EXIT
	trap 'exit 1' INT TERM HUP
fi

loaded() { [ -e "/sys/module/$1/initstate" ]; }

show_dmesg() { dmesg 2>/dev/null | tail -n "${1:-40}" | sed 's/^/    /'; }

# bounded CMD...: run CMD with "timeout", but poll from here so that a
# command stuck in the kernel (D state, which no signal ends) cannot hang
# this script. Returns CMD's status, or 124 if it did not finish in time.
bounded() {
	limit=$1; shift
	if [ "$dry" = 1 ]; then
		echo "  [dry-run] timeout $limit $*"
		return 0
	fi
	timeout "$limit" "$@" &
	bpid=$!
	waited=0
	while kill -0 "$bpid" 2>/dev/null; do
		if [ "$waited" -ge $((limit + 10)) ]; then
			say "'$*' did not return after $waited s (stuck in the kernel?); not waiting any longer"
			return 124
		fi
		sleep 1
		waited=$((waited + 1))
	done
	wait "$bpid"
}

# ---------------------------------------------------------------- states
node_states() {
	for f in /sys/class/vca/vca*/state; do
		[ -r "$f" ] || continue
		d=${f%/state}
		printf '  %s: %s\n' "${d##*/}" "$(cat "$f" 2>/dev/null)"
	done
}

check_states() {
	found=0
	bad=0
	for f in /sys/class/vca/vca0*/state; do
		[ -r "$f" ] || continue
		found=1
		st=$(cat "$f" 2>/dev/null)
		d=${f%/state}
		case "$st" in
		power_off) ;;
		bios_up|bios_down|bios_ready)
			[ "$allow_bios" = 1 ] || { say "${d##*/} is $st (use --allow-bios to accept nodes in BIOS)"; bad=1; } ;;
		*) say "${d##*/} is '$st'"; bad=1 ;;
		esac
	done
	if [ "$found" = 0 ]; then
		if loaded plx87xx || loaded vca_csm; then
			die "VCA modules are loaded but no /sys/class/vca/vca0*/state: cannot check the nodes"
		fi
		say "VCA stack not loaded: no node states to check"
		return 0
	fi
	[ "$bad" = 0 ] || die "every node must be power_off$( [ "$allow_bios" = 1 ] && echo ' or in BIOS'); power them off first (vcactl pwrbtn-long 0 N)"
}

# vca-node@N units still active: refuse (their ExecStop would run vcactl
# against a stack that is gone, and systemd would report nodes as running)
check_units() {
	command -v systemctl >/dev/null 2>&1 || return 0
	u=$(systemctl list-units --state=active,activating,deactivating --plain \
		--no-legend 'vca-node@*.service' 2>/dev/null | awk '{print $1}' | tr '\n' ' ')
	[ -z "$u" ] || die "node units active: $u- stop them first: systemctl stop 'vca-node@*'"
}

# ---------------------------------------------------------------- users
timer_was_active=0
daemon_was_running=0

wait_gone() { # wait_gone NAME SECONDS
	n=0
	while pgrep -x "$1" >/dev/null 2>&1; do
		[ "$n" -ge "$2" ] && return 1
		sleep 1
		n=$((n + 1))
	done
	return 0
}

stop_users() {
	if command -v systemctl >/dev/null 2>&1; then
		if systemctl is-active --quiet "$TIMER" 2>/dev/null; then
			timer_was_active=1
		fi
		say "stopping $TIMER"
		run systemctl stop "$TIMER" vca-thermal.service 2>/dev/null
	fi
	# a vcactl started by the timer (or by hand) must finish first
	if [ "$dry" = 0 ] && ! wait_gone vcactl 20; then
		die "vcactl still running after 20 s: $(pgrep -a -x vcactl | tr '\n' ' ')"
	fi

	# started as a service: stop it that way so systemd's view stays right
	if systemctl -q is-active vcactld.service 2>/dev/null; then
		daemon_was_running=1
		say "stopping vcactld.service"
		[ "$dry" = 1 ] || systemctl stop vcactld.service
	fi
	pids=$(pgrep -x vcactld 2>/dev/null | tr '\n' ' ')
	if [ -n "$pids" ]; then
		daemon_was_running=1
		say "stopping vcactld ($pids)"
		run kill -TERM $pids
		if [ "$dry" = 0 ] && ! wait_gone vcactld 15; then
			say "vcactld ignored SIGTERM, sending SIGKILL"
			kill -KILL $(pgrep -x vcactld) 2>/dev/null
			wait_gone vcactld 10 || die "vcactld did not exit (stuck in the kernel?): $(pgrep -a -x vcactld | tr '\n' ' ')"
		fi
	fi
}

# path is open by some process? print the holders
holders() {
	if command -v fuser >/dev/null 2>&1; then
		fuser "$1" 2>/dev/null | tr -s ' ' | sed 's/^ //'
		return
	fi
	for l in /proc/[0-9]*/fd/*; do
		[ "$(readlink "$l" 2>/dev/null)" = "$1" ] || continue
		p=${l#/proc/}
		printf '%s ' "${p%%/*}"
	done
}

check_not_open() {
	busy=0
	for f in /dev/vca[0-9]* /dev/vca_mgr* /dev/vca_blk_bcknd* /dev/vop_virtio* \
		 /proc/vca_os_reboot; do
		[ -e "$f" ] || continue
		h=$(holders "$f")
		if [ -n "$h" ]; then
			say "$f is open by pid(s) $h"
			for p in $h; do
				p=${p%%[!0-9]*}
				[ -n "$p" ] && [ -r "/proc/$p/cmdline" ] &&
					say "    $p: $(tr '\0' ' ' < "/proc/$p/cmdline")"
			done
			busy=1
		fi
	done
	[ "$busy" = 0 ] || die "close the VCA device files above first"
	# with the teardown fixes every open file also holds a plx87xx reference
	if loaded plx87xx; then
		rc=$(cat /sys/module/plx87xx/refcnt 2>/dev/null)
		[ -z "$rc" ] || [ "$rc" = 0 ] || die "plx87xx refcnt is $rc: something still uses it"
	fi
}

# ---------------------------------------------------------------- unload
unload_all() {
	for m in $UNLOAD; do
		loaded "$m" || continue
		say "rmmod $m"
		bounded "$RMMOD_TIMEOUT" rmmod "$m"
		rc=$?
		if [ "$rc" != 0 ]; then
			if [ "$rc" = 124 ]; then
				say "rmmod $m timed out after ${RMMOD_TIMEOUT} s: its remove is probably stuck."
				say "Do NOT retry; collect dmesg and 'cat /proc/\$(pgrep -x rmmod)/stack'."
			else
				say "rmmod $m failed (status $rc)"
			fi
			say "last kernel messages:"
			show_dmesg 40
			exit 1
		fi
	done
	for m in $UNLOAD; do
		loaded "$m" && [ "$dry" = 0 ] && die "$m is still loaded"
	done
	say "all VCA modules unloaded"
}

# ---------------------------------------------------------------- load
ko_path() { # ko_path NAME: the .ko for NAME under $kodir
	find "$kodir" -name "$1.ko" -type f 2>/dev/null | head -n 1
}

load_all() {
	for m in $LOAD; do
		loaded "$m" && continue
		p=
		[ "$m" = plx87xx ] && p=$params
		if [ -n "$kodir" ]; then
			ko=$(ko_path "$m")
			[ -n "$ko" ] || die "$m.ko not found under $kodir"
			say "insmod $ko$p"
			# shellcheck disable=SC2086
			bounded "$LOAD_TIMEOUT" insmod "$ko" $p
		else
			say "modprobe $m$p"
			# shellcheck disable=SC2086
			bounded "$LOAD_TIMEOUT" modprobe "$m" $p
		fi
		rc=$?
		if [ "$rc" != 0 ]; then
			say "loading $m failed (status $rc); last kernel messages:"
			show_dmesg 40
			exit 1
		fi
	done
	[ "$dry" = 1 ] && return 0
	if [ -r /sys/module/plx87xx/parameters/boot_power_on ]; then
		say "plx87xx boot_power_on=$(cat /sys/module/plx87xx/parameters/boot_power_on)"
	fi
	if dmesg 2>/dev/null | tail -n 400 | grep -E 'dma hang detected|Probe failed|DMA channels # 0|engine not stopped'; then
		say "WARNING: the kernel log above shows a probe or DMA problem"
	fi
	command -v udevadm >/dev/null 2>&1 && udevadm settle --timeout=10
	n=0
	while ! ls /sys/class/vca/vca*/state >/dev/null 2>&1; do
		[ "$n" -ge 10 ] && { say "WARNING: no /sys/class/vca/vca*/state after 10 s"; break; }
		sleep 1
		n=$((n + 1))
	done
}

# ---------------------------------------------------------------- start
start_users() {
	if [ -x "$VCACTLD" ]; then
		if pgrep -x vcactld >/dev/null 2>&1; then
			say "vcactld already running"
		else
			say "starting $VCACTLD"
			if [ "$dry" = 1 ]; then
				echo "  [dry-run] start vcactld (service if installed, else setsid)"
			elif systemctl cat vcactld.service >/dev/null 2>&1; then
				systemctl start vcactld.service || say "WARNING: vcactld.service failed to start"
			else
				setsid "$VCACTLD" </dev/null >/dev/null 2>&1 &
				sleep 2
				pgrep -x vcactld >/dev/null 2>&1 || say "WARNING: vcactld is not running"
			fi
		fi
	else
		say "WARNING: $VCACTLD not found, daemon not started"
	fi
	if command -v systemctl >/dev/null 2>&1 &&
	   { [ "$timer_was_active" = 1 ] || systemctl is-enabled --quiet "$TIMER" 2>/dev/null; }; then
		say "starting $TIMER"
		run systemctl start "$TIMER"
	fi
}

# ---------------------------------------------------------------- main
say "node states before:"
node_states
if [ "$do_unload" = 1 ]; then
	check_units
	check_states
	stop_users
	check_not_open
	unload_all
else
	loaded plx87xx && die "--load-only: plx87xx is already loaded"
fi
if [ "$do_load" = 1 ]; then
	load_all
	[ "$do_start" = 1 ] && start_users
	say "node states after:"
	node_states
fi
[ "$daemon_was_running" = 1 ] && [ "$do_start" = 0 ] && say "note: vcactld was running and has not been restarted"
exit 0
