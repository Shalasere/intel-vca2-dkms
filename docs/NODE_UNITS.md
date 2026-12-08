# VCA2 node units (stage 5)

One systemd template unit per card-0 node: `vca-node@0`, `vca-node@1`,
`vca-node@2`. The unit is a thin wrapper; the logic is in
`/usr/local/sbin/vca-node.sh start|stop|status N`, which uses `vcactl` with the
same commands and state names as `tools/vca-smoke.sh`. `vcactld` and the ioctls
are unchanged.

## Install

    sudo tools/install-host-tools.sh

Installs `vca-node.sh`, `vca-thermal.sh`, `vca-reload.sh`, `vca-smoke.sh` to
`/usr/local/sbin`, the units to `/etc/systemd/system`, this file to
`/usr/local/share/doc/vca`, and creates `/etc/vca/vca.conf` and
`/etc/vca/node{0,1,2}.conf` from the examples only if they do not exist. Runs
`systemctl daemon-reload`. Nothing is enabled or started, and the unit has no
`[Install]` section, so it cannot be enabled by accident.

## Configure

- `/etc/vca/vca.conf`: `VCA_MAX_ACTIVE` (default 1), `SSH_KEY` (root key for
  the nodes, used for a clean `poweroff`), `BOOT_TIMEOUT` (default 90 s).
- `/etc/vca/nodeN.conf`: `IMAGE=` (the `.vcad` file) and `MODE=RW` or `RO`.
  For Debian 13 on node 1 set
  `IMAGE=/home/shalasere/vca-images/persistent/debian13-node1.vcad`.

## Use

    systemctl start vca-node@1     # power on, reset, attach disk, boot, ping
    systemctl stop vca-node@1      # ssh poweroff -> pwrbtn-short -> pwrbtn-long, close disk
    vca-node.sh status 1           # the card's real state (exit 0 up, 3 off, 4 other)
    journalctl -u vca-node@1

`vcactld` must be running (it is not a systemd unit here; `vca-reload.sh`
starts it). Start takes 15-30 s once the node is in BIOS, up to about 1 min
from power-off. A failed start powers the node off and closes `vcablk0`
before returning. Start on a running node and stop on an off node succeed.
Nodes that are off read `power_off`, or `bios_down` with the link down when
plx87xx is loaded with `boot_power_on=0`; both count as off.

## One node at a time

Cooling only copes with one powered node. `start` refuses (exit 5, message
names the other node and its state) when `VCA_MAX_ACTIVE` other nodes are not
off. This counts every node, also ones started by hand or by `vca-smoke.sh`.
Raise `VCA_MAX_ACTIVE` only with extra airflow and `vca-thermal.timer` running.
Starts and stops are serialised by a lock (`/run/vca-node.lock`).

## Thermal guard and reload

- When `vca-thermal.sh` trips on a node whose unit is active, it runs
  `systemctl stop --no-block vca-node@N` instead of pressing the button
  itself, so the unit goes inactive and the disk is closed. Its 2-minute
  `pwrbtn-long` fallback is unchanged. After a BIOS-idle power-off it also
  stops the unit.
- If a unit still shows active while the node is off (e.g. powered off by
  hand), `vca-node.sh status N` tells the truth; run `systemctl stop
  vca-node@N` to clean up (stop on an off node just closes the disk).
- `vca-reload.sh` refuses to unload while any `vca-node@` unit is active,
  activating or deactivating: `systemctl stop 'vca-node@*'` first.

## Untested

Written without hardware access. Not yet run on compono: everything above,
in particular the ssh `poweroff` path (which card state the node reports
after an OS poweroff is assumed to be `power_off` or `bios_down`/link down;
otherwise `pwrbtn-long` finishes it), the timeout clean-up (`KillMode=mixed`
then the script's TERM trap), the thermal-guard hand-off, and host shutdown
ordering (`vcactld` is started from a shell, not a unit, so at host shutdown
it may be killed before the units stop and `vcactl` then cannot reach the
card: stop the nodes before rebooting the host).

## vcactld as a service

`vcactld.service` runs the control daemon and is the one unit meant to be
enabled (`systemctl enable vcactld`). After it starts it runs
`vca-node.sh settle`: after a host boot, off nodes read `link_down` instead of
`power_off`, and the one-node rule does not accept that as off, so `settle`
forces each such node off once (nodes owned by an active `vca-node@N` are left
alone). `vca-reload.sh` stops and starts the daemon through the service when
it is installed.
