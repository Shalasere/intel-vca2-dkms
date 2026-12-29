# Intel VCA2 hardware bring-up

This guide brings one Intel VCA2 (VCA1585LMV) from PCIe enumeration to a
Debian 13 node with persistent storage, SSH and VAAPI H.264 encoding. Use
this repository's **`engine-reads` branch** for both the host and node driver.
The earlier [VCAC-SW port](https://github.com/Shalasere/VCAC-SW-port) is
background work, not an additional driver to install alongside this one.

## Tested baseline and limits

The recorded December 8-9, 2026 setup was an ASRock Z370M-ITX/ac, Core
i5-8600K, 16 GB RAM, Debian 13 and Linux 6.12 (including 6.12.121). The card
had Intel switch EEPROM release 2.11 and node BIOS 0ACIE203. All three nodes
booted Debian images and exercised bitrate-controlled H.264 VAAPI encoding,
one at a time. Other kernel versions in the packaging README have separate
build evidence; they are not all hardware-tested configurations.

Read the [current development status](../REWRITE_PLAN.md),
[node service details](NODE_UNITS.md), [node DKMS notes](../NODE_DKMS.md) and
[teardown results](TEARDOWN_CHANGES.md#10-hardware-results-2026-12-08-compono-kernel-612121).
This is development software. Reloading with a node OS running remains
unsafe and is refused by the helper. The scripts in this guide manage
**card 0, nodes 0-2**; multi-card operation needs additional configuration.

Commands below run on the **PCIe host**, except the explicitly labelled
node checks. They describe a fresh installation. On an existing system,
stop its nodes cleanly and review existing packages, services and configuration
before replacing them. Do not run these installation steps against a busy card.

## 1. Fit the card and provide cooling

1. Shut down and disconnect host power before fitting the card. Seat it in a
   suitable PCIe slot, and connect the board's required auxiliary power using
   the correct cabling for that board. Check its hardware documentation for
   connector and power requirements.
2. Arrange forced airflow through the card's heatsinks **before powering the
   host**. These are passively cooled server cards; an open desktop case alone
   is not adequate cooling.
3. Keep a host console or independent host network connection available.
   Recovery must not depend on a connection through a VCA node.

A host power cycle can power the nodes into BIOS even when the driver is
configured with `boot_power_on=0`. BIOS-idle nodes get hot and do not expose
the OS temperature readings. Settle them off promptly after loading the stack.
The default operating policy below permits only one powered node at a time.

## 2. Check host firmware and PCIe enumeration

The tested host used Above 4G Decoding enabled, CSM disabled, integrated
primary graphics, PCIe Gen3 and UEFI-only option ROMs. Names vary by motherboard;
these describe the working baseline, not a requirement to flash or copy a
motherboard BIOS configuration. Host VT-d/IOMMU remained enabled in the final
working setup.

```bash
uname -a
lspci -nn
lspci -tv
sudo journalctl -k -b --no-pager | tail -n 100
```

On the recorded card, the full tree contained 13 devices: PLX PEX8749/PEX8717
bridges, Intel `8086:2952` DMA functions and `8086:2954`, `2955`, `2956` node
endpoints. PCI bus addresses depend on the host. If parts of the tree are
missing, resolve seating, power, firmware resource allocation or PCIe errors
before working on node boot. No EEPROM or node BIOS flashing is part of this
procedure.

## 3. Get the source and build the packages

Use a Debian 13 amd64 host for the closest match to the tested setup. Install
headers for the **running** kernel. If those headers are unavailable, install a
kernel/header pair supported by your distribution and boot that kernel first.

```bash
sudo apt update
sudo apt install -y git build-essential devscripts debhelper fakeroot dkms \
  cmake g++ pkg-config python3 rsync bash-completion pciutils \
  "linux-headers-$(uname -r)" \
  libboost-filesystem-dev libboost-thread-dev libboost-system-dev \
  libboost-date-time-dev libboost-chrono-dev libboost-atomic-dev

git clone --branch engine-reads https://github.com/Shalasere/intel-vca2-dkms.git
cd intel-vca2-dkms
git rev-parse HEAD
dpkg-buildpackage -us -uc -b
```

Record the commit and kernel version with your test results. If Secure Boot
is enforced, the DKMS modules need signing and an enrolled trusted key under
your distribution's normal procedure; a successful build alone does not make
an unsigned module loadable.

## 4. Install only the host packages and disable automatic node boot

First make the initial driver load conservative:

```bash
printf '%s\n' 'options plx87xx boot_power_on=0 remote_read=dma' | \
  sudo tee /etc/modprobe.d/vca2-power.conf
```

`boot_power_on=0` suppresses the driver's initial node power-button thread.
`remote_read=dma` explicitly selects the peer-read path used on the tested
host. The source default is `auto`, not `dma`. The requester-ID slot-zero
workaround, `rid_lut_skip_slot0`, is enabled by default; leave it enabled.

Select the three host packages produced by this build. The commands derive
the version from this checkout so an old `.deb` in the parent directory is
not selected accidentally:

```bash
version=$(dpkg-parsechangelog -S Version)
arch=$(dpkg --print-architecture)
sudo apt install \
  "../vca2-vcass-modules-dkms_${version}_all.deb" \
  "../daemon-vca_${version}_${arch}.deb" \
  "../vca2-host_${version}_all.deb"
sudo systemctl disable vcactl.service
```

Do **not** install `vca2-vcass-node-modules-dkms` on the PCIe host. It is
card-side software. Do not use a wildcard that installs every generated
`.deb`. The host loader deliberately excludes `vca_csa`, whose sysfs class
conflicts with the host's `vca_csm`.

The packaged legacy `vcactl.service` is enabled by package installation.
Leave it disabled; the newer `vcactld.service` below owns the daemon. Before
starting any daemon, back up `/etc/vca_config.d/vca_config.xml` and set only
`global/auto-boot` to `0`:

```bash
sudo cp -a /etc/vca_config.d/vca_config.xml \
  /etc/vca_config.d/vca_config.xml.before-bringup
sudo python3 - <<'PY'
from pathlib import Path
import xml.etree.ElementTree as ET
p = Path('/etc/vca_config.d/vca_config.xml')
tree = ET.parse(p)
field = tree.getroot().find('./global/auto-boot')
if field is None:
    raise SystemExit('Missing global/auto-boot; inspect configuration before proceeding')
field.text = '0'
tree.write(p, encoding='UTF-8', xml_declaration=True)
PY
```

This controls daemon auto-boot separately from the driver's power setting.
For a fresh install no daemon should be running yet. If `pgrep -a vcactld`
finds an existing process, resolve its service ownership and existing node
state before continuing; do not start a second daemon.

## 5. Load the host stack and install the control units

Run from the source checkout:

```bash
dkms status
sudo /usr/sbin/vca2-load-modules
sudo tools/install-host-tools.sh
sudo systemctl enable --now vcactld.service
sudo /usr/sbin/vcactl status
sudo systemctl status vcactld.service --no-pager
```

The loader uses the packaged dependency order. Do not substitute an arbitrary
`insmod` order. The installer copies scripts and units but starts nothing;
starting `vcactld.service` runs the `settle` helper to force unowned
`link_down` nodes off after host boot.

Confirm all three nodes are off: `power_off`, or `bios_down` **with link down**.
A `bios_up` node is powered, not an acceptable idle-off result. If a fresh
card remains in BIOS with no OS or active node unit, use the normal stop helper:

```bash
sudo /usr/local/sbin/vca-node.sh stop 0
sudo /usr/local/sbin/vca-node.sh stop 1
sudo /usr/local/sbin/vca-node.sh stop 2
sudo /usr/sbin/vcactl status
```

Inspect link state with `cat /sys/class/vca/vca0{0,1,2}/link_state` if needed.
An unexpected state is a reason to inspect logs before proceeding.

## 6. Enable the thermal guard

```bash
sudo systemctl enable --now vca-thermal.timer
systemctl list-timers vca-thermal.timer
```

Defaults are an 85 C OS temperature threshold and a 10-minute BIOS-idle limit,
checked once a minute. Overrides live in `/etc/default/vca-thermal`.
Temperature polling requires a working node OS/agent. This guard supplements
physical airflow; it cannot measure BIOS temperature or compensate for
inadequate cooling. Do not deliberately heat the card to test it.

## 7. Build a persistent Debian node image

The image builder creates a sparse 8 GiB GPT disk with an EFI partition and a
root filesystem booted through `/dev/vcablk0p2`. A generic Debian ISO is not a
substitute: the node needs its VCA modules, agent and initramfs support.

Create a dedicated host key for node administration if you do not already
have one. Use a fresh filename; keep the private key on the host. Only the
public key goes into the image.

```bash
sudo install -d -m 0700 /root/.ssh
sudo ssh-keygen -t ed25519 -f /root/.ssh/vca-node -N ''
sudo install -d /var/lib/vca/images /var/lib/vca/image-build
sudo env REPO="$PWD" \
  SSH_PUBKEY=/root/.ssh/vca-node.pub \
  OUTPUT=/var/lib/vca/images/debian13-base.vcad \
  WORKDIR=/var/lib/vca/image-build \
  bash tools/build-node-image.sh
sudo sh -c 'cd /var/lib/vca/images && sha256sum -c debian13-base.vcad.sha256'
```

The empty passphrase supports unattended shutdown by the root-run node unit;
protect the private key accordingly. The builder runs as root, uses mounts,
installs missing build utilities through APT and downloads Debian packages.
Use a dedicated scratch `WORKDIR`: it cleans its mount tree and temporary
image, and replaces the requested output. Reserve space for the image,
package cache, build tree and three writable copies (up to 32 GiB for the
four fully allocated image files, plus build space).

The builder includes the card-side DKMS package, matching node kernel headers,
SSH, the VCA agent/network setup, Intel graphics firmware and VAAPI tools.
It uses `i915.enable_guc=2` for HuC support needed by bitrate-controlled
encoding. Root password login is disabled; SSH uses your supplied key.
The image records its build information in `/etc/vca-node-image`.

## 8. Create separate writable disks and configure the units

Make these copies **before first boot**. The builder clears the machine ID
and SSH host keys so each copy generates its own identity. Never share one
writable backing file between running nodes or copy an image while in use.
The following assumes these destination files do not already exist:

```bash
for n in 0 1 2; do
  sudo cp --reflink=auto --sparse=always \
    /var/lib/vca/images/debian13-base.vcad \
    "/var/lib/vca/images/debian13-node${n}.vcad"
  printf 'IMAGE=/var/lib/vca/images/debian13-node%s.vcad\nMODE=RW\n' "$n" | \
    sudo tee "/etc/vca/node${n}.conf"
done
printf '%s\n' 'VCA_MAX_ACTIVE=1' 'SSH_KEY=/root/.ssh/vca-node' \
  'BOOT_TIMEOUT=180' | sudo tee /etc/vca/vca.conf
```

Keep `VCA_MAX_ACTIVE=1` until cooling has been assessed for more nodes.
`BOOT_TIMEOUT=180` here gives extra allowance for the post-boot ready-state
wait; the script's default is 90 seconds. Firmware/power-on/reset waits are
separate. A recorded cold unit start took about 115 seconds, including about
86 seconds in firmware. The overall unit start limit is 10 minutes.

The installer preserves existing `/etc/vca` files. Its example paths refer to
the original development machine, so explicitly configuring them is essential.

## 9. Boot node 0 and check storage and networking

```bash
sudo systemctl start vca-node@0.service
sudo /usr/local/sbin/vca-node.sh status 0
sudo /usr/sbin/vcactl blockio list 0 0
sudo /usr/sbin/vcactl temp 0 0
sudo journalctl -u vca-node@0.service -b --no-pager
ping -c 3 172.31.1.1
sudo ssh -i /root/.ssh/vca-node root@172.31.1.1
```

Expected: `net_device_ready`, an active `vcablk0`, successful ping and SSH.
Verify the new SSH host fingerprint through your trusted console before
accepting it. The shutdown helper currently bypasses SSH host-key checking
internally; keep these control links on a trusted host/node network.

Default addresses come from `/etc/vca_config.d/vca_config.xml`:

| Node | Node address | Host-side address |
| --- | --- | --- |
| 0 | 172.31.1.1 | 172.31.1.254 |
| 1 | 172.31.2.1 | 172.31.2.254 |
| 2 | 172.31.3.1 | 172.31.3.254 |

Check for conflicts with existing host routes. The helper assumes these node
addresses; changing XML addresses also requires changing the helper.
Internet access from the node is not required for these checks, and host
routing/NAT to other networks is outside this procedure.

Inside the **node SSH session**, check the installed image:

```bash
uname -a
cat /etc/vca-node-image
findmnt /
lsblk
ip -4 address show eth0
dkms status
systemctl status vca_agent.service --no-pager
ls -l /dev/dri
```

The root device should be the BlockIO root partition, and the node should have
a DRM render device. Do not attempt host driver reloads while this OS is up.

## 10. Exercise the node's video encoder

Still **inside the node SSH session**, use a generated test pattern; no media
file is needed:

```bash
vainfo --display drm --device /dev/dri/renderD128
ffmpeg -hide_banner -vaapi_device /dev/dri/renderD128 \
  -f lavfi -i 'testsrc2=size=1280x720:rate=30' \
  -vf 'format=nv12,hwupload' -c:v h264_vaapi -b:v 4M \
  -frames:v 120 -f null -
exit
```

Expected: H.264 encode capabilities and an encode that completes without a
VAAPI initialization/encoding error. If the render-device number differs,
use the one found in the preceding step. Watch temperature from a second
host terminal using `sudo vcactl temp 0 0`.

The recorded Debian r2 image passed bitrate-controlled encoding on all three
nodes. The commands above are a concise acceptance check, not a performance
benchmark or a claim that every freshly rebuilt Debian package combination
has been tested.

## 11. Shut down cleanly, then repeat for nodes 1 and 2

Back on the **host**:

```bash
sudo systemctl stop vca-node@0.service
sudo /usr/local/sbin/vca-node.sh status 0
sudo /usr/sbin/vcactl blockio list 0 0
```

`status` deliberately returns exit code 3 for an off node (0 means running;
4 means another state). Confirm the node is off and the disk is no longer
active. The stop helper first requests SSH `poweroff`, then escalates through
power-button actions if needed, and closes the backing disk afterward.

Repeat steps 9-11 for node 1, then node 2, changing the unit, `vcactl` node
argument and SSH address together. Stop each node before starting the next.
Do not enable the `vca-node@` units at boot: they intentionally have no
`[Install]` section. Start them explicitly when needed. Use the units for
routine operation so ownership, shutdown and the one-node rule stay aligned.

## 12. Recovery, updates and collecting useful results

Before changing the driver, rebooting or shutting down the host:

```bash
sudo systemctl stop vca-node@0.service vca-node@1.service vca-node@2.service
sudo /usr/sbin/vcactl status
```

Confirm every node is off. For a driver reload with the **nodes off**, the
reviewed helper preserves the intended ordering and daemon lifecycle:

```bash
sudo /usr/local/sbin/vca-reload.sh --dry-run boot_power_on=0 remote_read=dma
sudo /usr/local/sbin/vca-reload.sh boot_power_on=0 remote_read=dma
```

Install/rebuild the intended DKMS version before reloading an updated driver.
Do not use forced `rmmod`, unload with an OS running, reset PCI functions by
hand or close a live node's backing file. BIOS-only reload was separately
tested but is not the default bring-up/recovery path here.

| Symptom | Check next |
| --- | --- |
| Missing PCIe functions | Physical power/seating, firmware resource allocation, host PCIe errors; resolve before loading drivers. |
| DKMS or module load failure | Exact running-kernel headers, DKMS build log, Secure Boot trust, conflicting old modules/packages. |
| Daemon missing or nodes stuck `link_down` | `journalctl -u vcactld -b`, service ownership, `/sys/class/vca`, settle output. |
| Start refuses because another node is powered | Inspect all three states; stop the other node through its unit. Do not raise the active-node limit to bypass the check. |
| Boot fails or times out | `journalctl -u vca-node@N -b`, image path, VCA initramfs modules, agent, firmware wait and block-device state; failed starts try to power off and close the disk. |
| Ready state but no SSH | Host routes, XML addresses, node `eth0`, `vca_agent`/`vca-net-retry`, authorized public key and configured host private-key path. |
| H.264 VAAPI fails | Node render device, i915/firmware logs, `i915.enable_guc=2`, HuC loading and the installed media driver. |
| Completion timeouts or `dma_hang` | Stop nodes, collect logs and use the nodes-off reload path; the requester-ID fix is already in this branch. |

Avoid reading the old VOP debugfs entries: a known divide-by-zero path can
oops the host when a node is off. Do not run the legacy `vca-smoke.sh` blindly;
it has development-machine/Intel-image defaults and does not read the new
per-node image configuration. This guide uses the configured units instead.

For a useful report, save the source commit, host and node kernel versions,
`dkms status`, `lspci -nn`, `vcactl status`, unit logs, relevant kernel errors,
image build metadata/checksum and encode result. Review logs for credentials
and private network details before publishing them. Hardware observations and
historical image-build logs are in
[vca2-tools](https://github.com/Shalasere/vca2-tools).
