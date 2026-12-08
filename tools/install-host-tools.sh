#!/bin/sh
# install-host-tools.sh - install the VCA2 host scripts and units (as root).
# Scripts and units are replaced; files under /etc/vca are only created if
# missing, never overwritten. Nothing is enabled or started.
#   DESTDIR=/tmp/stage ./install-host-tools.sh   (staging, no daemon-reload)
set -eu
cd "$(dirname "$0")"
D=${DESTDIR:-}
[ -n "$D" ] || [ "$(id -u)" = 0 ] || { echo "must run as root" >&2; exit 2; }

install -d "$D/usr/local/sbin" "$D/etc/systemd/system" "$D/etc/vca" "$D/usr/local/share/doc/vca"
for f in vca-node.sh vca-thermal.sh vca-reload.sh vca-smoke.sh; do
	install -m 0755 "$f" "$D/usr/local/sbin/$f"
done
for f in vcactld.service vca-node@.service vca-thermal.service vca-thermal.timer; do
	install -m 0644 "$f" "$D/etc/systemd/system/$f"
done
install -m 0644 ../docs/NODE_UNITS.md "$D/usr/local/share/doc/vca/NODE_UNITS.md"

conf() {	# conf SRC DST: copy only if DST does not exist
	if [ -e "$D$2" ]; then
		echo "kept existing $2"
	else
		install -m 0644 "$1" "$D$2"; echo "installed $2"
	fi
}
conf vca.conf.example /etc/vca/vca.conf
for n in 0 1 2; do conf "vca-node$n.conf.example" "/etc/vca/node$n.conf"; done

[ -z "$D" ] && systemctl daemon-reload
echo "done. Nothing enabled or started; see /usr/local/share/doc/vca/NODE_UNITS.md"
