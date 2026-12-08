#!/bin/bash
# build-node-image.sh - build a Debian 13 (trixie) BlockIO root disk image for
# an Intel VCA2 node.
#
# Run as root on a Debian/Ubuntu build machine.  Produces a sparse raw GPT
# disk image (.vcad) that the host serves to a node with
#   vcactl blockio open <card> <node> vcablk0 RW <image>.vcad
#   vcactl boot <card> <node> vcablk0
#
# Layout (same as Intel's persistent image):
#   p1  EFI System, FAT32, 100 MiB, sectors 2048..206847
#       /EFI/BOOT/BOOTX64.EFI  standalone GRUB
#       /grub.cfg              kernel command line
#       /startup.nsh           fallback for the EFI shell
#       /vmlinuz, /initrd.img  copies of the newest kernel + initramfs
#   p2  Linux ext4, rest of the disk, root filesystem (/dev/vcablk0p2)
#
# The node-side VCA modules are built by DKMS inside the image for the
# image's own kernel and are loaded from the initramfs, because the root
# filesystem itself lives behind vcablkfe.
#
# The image is the same for all three nodes: the network address is not
# baked in.  The host writes a shell script with the node's address to
# /sys/class/vca/vca/net_config, which the udev rule 97-eth_up.rules runs
# (via vca_eth_cfg.sh) when eth0 appears, exactly like Intel's image.
#
# The script is idempotent: every run starts from an empty image.  All
# mounts and loop devices are released on any exit.

set -Eeuo pipefail

# ---------------------------------------------------------------- parameters
IMAGE_SIZE="${IMAGE_SIZE:-8G}"                  # raw disk size (sparse)
ESP_SIZE_MIB="${ESP_SIZE_MIB:-100}"             # p1 size
SUITE="${SUITE:-trixie}"
MIRROR="${MIRROR:-http://deb.debian.org/debian}"
SECURITY_MIRROR="${SECURITY_MIRROR:-http://deb.debian.org/debian-security}"
OUTPUT="${OUTPUT:-/root/src/vca-node-image/out/debian13-node.vcad}"
WORKDIR="${WORKDIR:-/root/src/vca-node-image/work}"
NODE_HOSTNAME="${NODE_HOSTNAME:-vca-node}"
SSH_PUBKEY="${SSH_PUBKEY:-/root/src/vca-node-image/intel-ref/id_ed25519_vcanode.pub}"
# Repository holding modules/ and debian/ of the VCA2 driver (default: the
# repository this script lives in).
REPO="${REPO:-$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)}"
# Kernel command line.  Intel's: root=/dev/vcablk0p2 crashkernel=128M quiet
# rd.shell console=ttyS0,115200n8.  'quiet' removed, 'nokaslr' added so the
# kernel log can be read out of node RAM at a fixed address after a failed
# boot; net.ifnames=0 keeps the VCA virtio NIC named eth0, which the host's
# net_config script and Intel's udev rule depend on.  i915.enable_guc=2 makes
# i915 load the HuC firmware (authenticated through GuC) on the node's
# Skylake GT4e: iHD's bitrate-controlled encode (CBR/VBR) needs HuC, while
# constant-QP encode works without it.
KERNEL_CMDLINE="${KERNEL_CMDLINE:-root=/dev/vcablk0p2 crashkernel=128M rd.shell console=ttyS0,115200n8 nokaslr net.ifnames=0 i915.enable_guc=2}"

EXTRA_PACKAGES=(
	linux-image-amd64 linux-headers-amd64
	dkms build-essential initramfs-tools kmod udev
	openssh-server
	ifupdown isc-dhcp-client
	lm-sensors pciutils iproute2 ethtool less nano
	vainfo ffmpeg intel-media-va-driver
	# Debian 13 moved the i915 firmware (skl_dmc, skl_guc, ...) out of
	# firmware-misc-nonfree into firmware-intel-graphics.
	firmware-intel-graphics
	ca-certificates procps iputils-ping dbus zstd
)
# Module load order inside the initramfs.  Intel's image:
#   softdep plx87xx pre: vca_virtio vop vca_csa plx87xx_dma
# plx87xx's hard dependencies pull in the bus modules, vop and vcablkfe;
# vcablkfe is listed again last so that it is loaded even if plx87xx's
# dependency list changes.
INITRAMFS_MODULES=(
	vca_virtio vca_virtio_ring vca_vringh vca_virtio_net
	vop vca_csa plx87xx_dma plx87xx vcablkfe
)
REQUIRED_MODULES=(plx87xx_dma plx87xx vca_virtio vca_virtio_ring vca_vringh
	vca_virtio_net vop vca_csa vcablkfe)
# ---------------------------------------------------------------------------

log() { printf '\n=== %s\n' "$*" >&2; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "must run as root"
[ -d "$REPO/modules" ] && [ -f "$REPO/debian/vca2-vcass-node.dkms.conf" ] ||
	die "REPO=$REPO does not look like the intel-vca2-dkms tree"
[ -r "$SSH_PUBKEY" ] || die "SSH public key $SSH_PUBKEY not readable"

MNT="$WORKDIR/mnt"
CACHE="$WORKDIR/debootstrap-cache"
TMP_IMAGE="$WORKDIR/image.tmp"
LOOP=""

# ------------------------------------------------------------------ cleanup
kill_chroot_procs() {
	local p root
	for p in /proc/[0-9]*; do
		root=$(readlink "$p/root" 2>/dev/null) || continue
		case "$root" in
		"$MNT"|"$MNT"/*) kill -9 "${p#/proc/}" 2>/dev/null || true ;;
		esac
	done
}

cleanup() {
	local rc=$?
	set +e
	trap - EXIT INT TERM
	if [ -d "$MNT" ]; then
		kill_chroot_procs
		# deepest mount points first
		findmnt -rn -o TARGET | grep -E "^${MNT}(/|$)" | sort -r |
		while read -r m; do
			umount "$m" 2>/dev/null || umount -l "$m"
		done
	fi
	if [ -n "$LOOP" ]; then
		losetup -d "$LOOP" 2>/dev/null
	fi
	# loops left over from an earlier, killed run of this script
	losetup -j "$TMP_IMAGE" -O NAME -n 2>/dev/null | while read -r l; do
		losetup -d "$l"
	done
	[ $rc -ne 0 ] && echo "build FAILED (rc=$rc); partial image left at $TMP_IMAGE" >&2
	exit $rc
}
trap cleanup EXIT
trap 'exit 130' INT TERM

in_chroot() {
	chroot "$MNT" /usr/bin/env -i \
		HOME=/root TERM=dumb LC_ALL=C.UTF-8 LANG=C.UTF-8 \
		DEBIAN_FRONTEND=noninteractive DEBCONF_NONINTERACTIVE_SEEN=true \
		PATH=/usr/sbin:/usr/bin:/sbin:/bin "$@"
}

# ------------------------------------------------------- host prerequisites
log "Host build tools"
need=()
for t in debootstrap:debootstrap sgdisk:gdisk mkfs.vfat:dosfstools \
	mkfs.ext4:e2fsprogs grub-mkstandalone:grub-common rsync:rsync \
	mcopy:mtools; do
	command -v "${t%%:*}" >/dev/null || need+=("${t#*:}")
done
[ -d /usr/lib/grub/x86_64-efi ] || need+=(grub-efi-amd64-bin)
if [ ${#need[@]} -gt 0 ]; then
	DEBIAN_FRONTEND=noninteractive apt-get install -y "${need[@]}"
fi

# ------------------------------------------------------------- fresh start
log "Preparing $WORKDIR"
mkdir -p "$WORKDIR" "$CACHE" "$(dirname "$OUTPUT")"
# release anything a killed earlier run left behind
cleanup_stale() {
	{ findmnt -rn -o TARGET | grep -E "^${MNT}(/|$)" || true; } | sort -r |
		while read -r m; do umount "$m" || umount -l "$m"; done
	{ losetup -j "$TMP_IMAGE" -O NAME -n 2>/dev/null || true; } |
		while read -r l; do losetup -d "$l"; done
}
cleanup_stale
rm -rf "$MNT" "$TMP_IMAGE"
mkdir -p "$MNT"

DKMS_VERSION=$(sed -n '1s/^[^(]*(\([^)]*\)).*/\1/p' "$REPO/debian/changelog")
DKMS_VERSION="${DKMS_VERSION%%-*}"
DKMS_NAME=vca2-vcass-node
[ -n "$DKMS_VERSION" ] || die "cannot read version from debian/changelog"
grep -q "PACKAGE_VERSION=\"$DKMS_VERSION\"" "$REPO/debian/vca2-vcass-node.dkms.conf" ||
	die "debian/changelog version $DKMS_VERSION does not match dkms.conf"

# ------------------------------------------------------------- disk image
log "Creating ${IMAGE_SIZE} sparse image"
truncate -s "$IMAGE_SIZE" "$TMP_IMAGE"
sgdisk --zap-all "$TMP_IMAGE" >/dev/null
sgdisk \
	-n "1:2048:+${ESP_SIZE_MIB}M" -t 1:ef00 -c 1:"EFI System" \
	-n 2:0:0 -t 2:8300 -c 2:"Linux filesystem" \
	"$TMP_IMAGE" >/dev/null
sgdisk -p "$TMP_IMAGE"

LOOP=$(losetup --find --show --partscan "$TMP_IMAGE")
udevadm settle || true
for i in 1 2 3 4 5; do
	[ -b "${LOOP}p1" ] && [ -b "${LOOP}p2" ] && break
	sleep 1
done
[ -b "${LOOP}p2" ] || die "partitions of $LOOP did not appear"

mkfs.vfat -F 32 -n VCA-ESP "${LOOP}p1" >/dev/null
mkfs.ext4 -q -L vca-root "${LOOP}p2"

mount "${LOOP}p2" "$MNT"
mkdir -p "$MNT/boot/efi"
mount "${LOOP}p1" "$MNT/boot/efi"

# --------------------------------------------------------------- debootstrap
log "debootstrap $SUITE"
debootstrap --arch=amd64 --variant=minbase \
	--components=main,non-free-firmware \
	--include=systemd-sysv,apt-utils,locales \
	--cache-dir="$CACHE" \
	"$SUITE" "$MNT" "$MIRROR"

mount -t proc proc "$MNT/proc"
mount -t sysfs sysfs "$MNT/sys"
mount --bind /dev "$MNT/dev"
mount -t devpts -o newinstance,ptmxmode=0666 devpts "$MNT/dev/pts"
mount -t tmpfs tmpfs "$MNT/run"

# no daemons may start inside the chroot
cat > "$MNT/usr/sbin/policy-rc.d" <<'EOF'
#!/bin/sh
exit 101
EOF
chmod 0755 "$MNT/usr/sbin/policy-rc.d"

rm -f "$MNT/etc/apt/sources.list"
cat > "$MNT/etc/apt/sources.list.d/debian.sources" <<EOF
Types: deb
URIs: $MIRROR
Suites: $SUITE $SUITE-updates
Components: main non-free-firmware
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg

Types: deb
URIs: $SECURITY_MIRROR
Suites: $SUITE-security
Components: main non-free-firmware
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg
EOF

# Configuration that must exist before the kernel/initramfs packages are
# installed --------------------------------------------------------------
echo "$NODE_HOSTNAME" > "$MNT/etc/hostname"
cat > "$MNT/etc/hosts" <<EOF
127.0.0.1	localhost
127.0.1.1	$NODE_HOSTNAME
::1		localhost ip6-localhost ip6-loopback
EOF

# Same device names as Intel's image (the node has exactly one disk).
cat > "$MNT/etc/fstab" <<'EOF'
# <device>		<dir>		<type>	<options>			<dump>	<fsck>
/dev/vcablk0p2		/		ext4	defaults,noatime,errors=remount-ro	0	1
/dev/vcablk0p1		/boot/efi	vfat	defaults,noatime,umask=0077,nofail	0	2
EOF

mkdir -p "$MNT/etc/initramfs-tools/conf.d"
# MODULES=dep would size the initramfs for the build machine; keep "most".
cat > "$MNT/etc/initramfs-tools/conf.d/vca-node.conf" <<'EOF'
MODULES=most
COMPRESS=zstd
EOF
{
	echo "# VCA2 node: transport and BlockIO modules, loaded in this order by"
	echo "# the initramfs before the root filesystem /dev/vcablk0p2 is mounted."
	echo "# (written by build-node-image.sh)"
	printf '%s\n' "${INITRAMFS_MODULES[@]}"
} > "$MNT/etc/initramfs-tools/modules"

# Keep the ESP copy of the newest kernel + initramfs in sync on every kernel
# install or update-initramfs, so in-node kernel upgrades keep booting.
cat > "$MNT/usr/local/sbin/vca-esp-sync" <<'EOF'
#!/bin/sh
# Copy the newest installed kernel and its initramfs to the ESP as
# /vmlinuz and /initrd.img (referenced by /grub.cfg on the ESP).  The
# previous pair is kept as *.old when there is room.
set -e
ESP=/boot/efi
mountpoint -q "$ESP" || { echo "vca-esp-sync: $ESP not mounted, skipped" >&2; exit 0; }
KVER=""
for v in $(linux-version list | linux-version sort --reverse); do
	if [ -f "/boot/vmlinuz-$v" ] && [ -f "/boot/initrd.img-$v" ]; then
		KVER="$v"; break
	fi
done
[ -n "$KVER" ] || { echo "vca-esp-sync: no kernel with initramfs found" >&2; exit 0; }
if [ -f "$ESP/vmlinuz" ] && [ "$(cat "$ESP/kernel-version" 2>/dev/null)" != "$KVER" ]; then
	need=$(du -k -c "/boot/vmlinuz-$KVER" "/boot/initrd.img-$KVER" | tail -1 | cut -f1)
	cur=$(du -k -c "$ESP/vmlinuz" "$ESP/initrd.img" | tail -1 | cut -f1)
	free=$(df -k --output=avail "$ESP" | tail -1)
	rm -f "$ESP/vmlinuz.old" "$ESP/initrd.img.old"
	if [ $((free - need - 1024)) -gt "$cur" ]; then
		mv "$ESP/vmlinuz" "$ESP/vmlinuz.old"
		mv "$ESP/initrd.img" "$ESP/initrd.img.old"
	fi
fi
cp "/boot/vmlinuz-$KVER" "$ESP/vmlinuz.new"
cp "/boot/initrd.img-$KVER" "$ESP/initrd.img.new"
sync
mv "$ESP/vmlinuz.new" "$ESP/vmlinuz"
mv "$ESP/initrd.img.new" "$ESP/initrd.img"
echo "$KVER" > "$ESP/kernel-version"
sync
echo "vca-esp-sync: ESP now boots $KVER"
EOF
chmod 0755 "$MNT/usr/local/sbin/vca-esp-sync"
mkdir -p "$MNT/etc/kernel/postinst.d" "$MNT/etc/kernel/postrm.d" \
	"$MNT/etc/initramfs/post-update.d"
for d in etc/kernel/postinst.d etc/kernel/postrm.d; do
	printf '#!/bin/sh\nexec /usr/local/sbin/vca-esp-sync\n' > "$MNT/$d/zz-vca-esp-sync"
	chmod 0755 "$MNT/$d/zz-vca-esp-sync"
done
printf '#!/bin/sh\nexec /usr/local/sbin/vca-esp-sync\n' > "$MNT/etc/initramfs/post-update.d/vca-esp-sync"
chmod 0755 "$MNT/etc/initramfs/post-update.d/vca-esp-sync"

# ------------------------------------------------------------ packages
log "Installing packages"
in_chroot apt-get update
in_chroot apt-get install -y --no-install-recommends "${EXTRA_PACKAGES[@]}"

KVERS=$(ls "$MNT/lib/modules")
[ "$(echo "$KVERS" | wc -l)" = 1 ] || die "expected exactly one kernel, got: $KVERS"
KVER="$KVERS"
log "Image kernel: $KVER"
# GuC/HuC firmware for the node GPU (Skylake GT4e), needed by enable_guc=2.
for fw in skl_guc skl_huc; do
	compgen -G "$MNT/lib/firmware/i915/${fw}_*" >/dev/null ||
		die "i915 firmware ${fw}_* missing from the image"
done

# ------------------------------------------- node DKMS package (vca2-vcass-node)
# Same file layout as debian/rules installs for vca2-vcass-node-modules-dkms.
log "Installing $DKMS_NAME $DKMS_VERSION from $REPO ($(git -C "$REPO" describe --always --dirty 2>/dev/null || echo unknown)) and building it with DKMS"
SRC="$MNT/usr/src/$DKMS_NAME-$DKMS_VERSION"
mkdir -p "$SRC"
rsync -a --delete \
	--exclude='*.o' --exclude='*.ko' --exclude='*.ko.unsigned' \
	--exclude='*.mod' --exclude='*.mod.c' --exclude='.*.cmd' --exclude='.*.d' \
	--exclude='.tmp_versions' --exclude='modules.order' --exclude='Module.symvers' \
	"$REPO/modules/" "$SRC/"
install -m 0644 "$REPO/debian/vca2-vcass-node.dkms.conf" "$SRC/dkms.conf"
install -D -m 0644 "$REPO/debian/vca2-node-modprobe.conf" "$MNT/etc/modprobe.d/vca2-node.conf"
install -D -m 0644 "$REPO/debian/vca2-node.modules-load" "$MNT/etc/modules-load.d/vca2-node.conf"
install -D -m 0755 "$REPO/modules/scripts/vca_agent.sh" "$MNT/usr/sbin/vca_agent.sh"
install -D -m 0755 "$REPO/modules/scripts/vca_elog.py" "$MNT/usr/sbin/vca_elog.py"
install -D -m 0644 "$REPO/modules/scripts/vca_agent.service" "$MNT/lib/systemd/system/vca_agent.service"
install -D -m 0755 "$REPO/debian/vca2-node-initramfs-hook" "$MNT/usr/share/initramfs-tools/hooks/vca2-vcass-node"
install -D -m 0644 "$REPO/modules/COPYING" "$MNT/usr/share/doc/vca2-vcass-node-modules-dkms/COPYING"
# Node package does not ship the network bring-up pieces of Intel's image;
# take them from the same source tree (identical to Intel's image):
#   /etc/vca_config, /sbin/vca_eth_cfg.sh and the udev rule that
#   vca_setup.sh card would write.
install -D -m 0644 "$REPO/modules/scripts/vca_config" "$MNT/etc/vca_config"
install -D -m 0755 "$REPO/modules/scripts/vca_eth_cfg.sh" "$MNT/usr/sbin/vca_eth_cfg.sh"
# Debian 13 is merged-/usr, so /sbin/vca_eth_cfg.sh is the same file.
echo 'SUBSYSTEM=="net", ACTION=="add", KERNEL=="eth*", RUN+="/sbin/vca_eth_cfg.sh $name"' \
	> "$MNT/etc/udev/rules.d/97-eth_up.rules"

if [[ "$(in_chroot dkms status -m "$DKMS_NAME" -v "$DKMS_VERSION")" != *"$DKMS_NAME"* ]]; then
	in_chroot dkms add -m "$DKMS_NAME" -v "$DKMS_VERSION"
fi
if ! in_chroot dkms build -m "$DKMS_NAME" -v "$DKMS_VERSION" -k "$KVER"; then
	cat "$MNT/var/lib/dkms/$DKMS_NAME/$DKMS_VERSION/build/make.log" >&2 || true
	die "DKMS build failed"
fi
in_chroot dkms install -m "$DKMS_NAME" -v "$DKMS_VERSION" -k "$KVER" --force
in_chroot depmod -a "$KVER"
for m in "${REQUIRED_MODULES[@]}"; do
	[[ "$(in_chroot modinfo -k "$KVER" -n "$m")" == */updates/dkms/* ]] ||
		die "module $m is not installed from DKMS for $KVER"
done

# ------------------------------------------------- system configuration
log "System configuration"
# Safety net for the one race in Intel's design: if eth0 appeared before
# the host had written net_config, the udev rule ran an empty script.
# Re-run net_config once it is non-empty, only if eth0 still has no IPv4.
cat > "$MNT/usr/local/sbin/vca-net-retry" <<'EOF'
#!/bin/bash
CFG=/sys/class/vca/vca/net_config
for i in $(seq 1 120); do
	if [ -e /sys/class/net/eth0 ] && ip -4 addr show dev eth0 | grep -q 'inet '; then
		exit 0
	fi
	if [ -e /sys/class/net/eth0 ] && [ -s "$CFG" ] && grep -q 'eth0' "$CFG" 2>/dev/null; then
		echo "vca-net-retry: eth0 has no IPv4 address, running $CFG"
		bash /sbin/vca_eth_cfg.sh eth0
		sleep 5
		ip -4 addr show dev eth0 | grep -q 'inet ' && exit 0
	fi
	sleep 2
done
echo "vca-net-retry: eth0 still unconfigured" >&2
exit 0
EOF
chmod 0755 "$MNT/usr/local/sbin/vca-net-retry"
cat > "$MNT/etc/systemd/system/vca-net-retry.service" <<'EOF'
[Unit]
Description=VCA: re-run host net_config if eth0 came up without an address
After=systemd-udev-settle.service systemd-udevd.service vca_agent.service

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/vca-net-retry
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF

cat > "$MNT/etc/network/interfaces" <<'EOF'
# eth0 (VCA virtio-net to the host) is configured by the host-provided
# script /sys/class/vca/vca/net_config, run from
# /etc/udev/rules.d/97-eth_up.rules.  Do not add it here.
source-directory /etc/network/interfaces.d

auto lo
iface lo inet loopback
EOF

# root: key only
install -d -m 0700 "$MNT/root/.ssh"
install -m 0600 "$SSH_PUBKEY" "$MNT/root/.ssh/authorized_keys"
in_chroot passwd -l root
mkdir -p "$MNT/etc/ssh/sshd_config.d"
cat > "$MNT/etc/ssh/sshd_config.d/vca-node.conf" <<'EOF'
PermitRootLogin prohibit-password
PasswordAuthentication no
KbdInteractiveAuthentication no
EOF
# per-node SSH host keys: generated on first boot, not shared by all copies
rm -f "$MNT"/etc/ssh/ssh_host_*
mkdir -p "$MNT/etc/systemd/system/ssh.service.d"
cat > "$MNT/etc/systemd/system/ssh.service.d/hostkeys.conf" <<'EOF'
[Service]
# Debian's unit runs "sshd -t" first, which fails while there are no host
# keys; reset the list so key generation comes before the config test.
ExecStartPre=
ExecStartPre=/usr/bin/ssh-keygen -A
ExecStartPre=/usr/sbin/sshd -t
EOF

# unique machine-id per node, created on first boot
: > "$MNT/etc/machine-id"
rm -f "$MNT/var/lib/dbus/machine-id"

echo "Etc/UTC" > "$MNT/etc/timezone"
ln -sf /usr/share/zoneinfo/Etc/UTC "$MNT/etc/localtime"
sed -i 's/^# *\(en_US.UTF-8 UTF-8\)/\1/' "$MNT/etc/locale.gen"
in_chroot locale-gen >/dev/null
echo 'LANG=C.UTF-8' > "$MNT/etc/default/locale"

mkdir -p "$MNT/var/log/journal"   # persistent journal for post-mortems

in_chroot systemctl enable serial-getty@ttyS0.service
in_chroot systemctl enable vca_agent.service
in_chroot systemctl enable vca-net-retry.service
in_chroot systemctl enable ssh.service

# ------------------------------------------------------------- initramfs
log "Generating initramfs for $KVER"
in_chroot update-initramfs -u -k "$KVER"
# (capture the listing first: "lsinitramfs | grep -q" trips pipefail)
INITRD_LIST=$(in_chroot lsinitramfs "/boot/initrd.img-$KVER")
for m in "${REQUIRED_MODULES[@]}"; do
	grep -q "/$m\.ko" <<<"$INITRD_LIST" || die "initramfs lacks $m"
done
grep -qx 'conf/modules' <<<"$INITRD_LIST" || die "initramfs lacks conf/modules"
# If i915 is loaded from the initramfs, its GuC/HuC firmware must be there too.
if grep -q '/i915\.ko' <<<"$INITRD_LIST"; then
	for fw in skl_guc skl_huc; do
		grep -q "i915/${fw}_" <<<"$INITRD_LIST" || die "initramfs has i915 but lacks ${fw}_*"
	done
fi

# ------------------------------------------------------------------ ESP
log "ESP: kernel, initramfs, GRUB"
in_chroot /usr/local/sbin/vca-esp-sync
[ "$(cat "$MNT/boot/efi/kernel-version")" = "$KVER" ] || die "ESP sync failed"

cat > "$MNT/boot/efi/grub.cfg" <<EOF
# VCA2 node, Debian 13 persistent BlockIO image (build-node-image.sh).
# Kernel/initramfs on this ESP are kept current by /usr/local/sbin/vca-esp-sync.
insmod all_video
#serial --speed=115200 --unit=0 --word=8 --parity=no --stop=1
terminal_input console
terminal_output console
set timeout=0
set default=0
set menu_color_normal=white/black
set menu_color_highlight=black/light-gray

menuentry "Debian 13 VCA node (persistent blockIO)" {
	linux /vmlinuz $KERNEL_CMDLINE
	initrd /initrd.img
}

if [ -f /vmlinuz.old ]; then
menuentry "Debian 13 VCA node (previous kernel)" {
	linux /vmlinuz.old $KERNEL_CMDLINE
	initrd /initrd.img.old
}
fi
EOF
echo 'fs0:\EFI\BOOT\BOOTX64.EFI' > "$MNT/boot/efi/startup.nsh"

# Embedded config of the standalone GRUB: use the partition GRUB was loaded
# from, fall back to searching for /grub.cfg, then read /grub.cfg.
GRUBTMP=$(mktemp -d)
cat > "$GRUBTMP/grub.cfg" <<'EOF'
if [ -n "$cmdpath" ]; then
	regexp --set=1:root '^\(([^)]*)\)' "$cmdpath"
fi
if [ ! -f /grub.cfg ]; then
	search --no-floppy --file --set=root /grub.cfg
fi
set prefix=($root)/
configfile /grub.cfg
EOF
mkdir -p "$MNT/boot/efi/EFI/BOOT"
grub-mkstandalone -O x86_64-efi \
	--modules="part_gpt part_msdos fat ext2 linux normal configfile search search_fs_file search_fs_uuid search_label regexp test echo cat ls all_video efi_gop efi_uga video_bochs video_cirrus gfxterm terminal serial efinet chain reboot halt" \
	--locales="" --themes="" --fonts="" \
	-o "$MNT/boot/efi/EFI/BOOT/BOOTX64.EFI" \
	"boot/grub/grub.cfg=$GRUBTMP/grub.cfg"
rm -rf "$GRUBTMP"

# ---------------------------------------------------------------- finish
log "Cleaning up the root filesystem"
in_chroot apt-get clean
rm -f "$MNT/usr/sbin/policy-rc.d"
rm -rf "$MNT"/var/lib/apt/lists/* "$MNT"/tmp/* "$MNT"/var/tmp/*
find "$MNT/var/log" -type f -name '*.log' -exec truncate -s 0 {} +

# record build info inside the image
cat > "$MNT/etc/vca-node-image" <<EOF
built=$(date -u +%Y-%m-%dT%H:%M:%SZ)
builder=build-node-image.sh
suite=$SUITE
kernel=$KVER
dkms=$DKMS_NAME/$DKMS_VERSION
driver_commit=$(git -C "$REPO" rev-parse HEAD 2>/dev/null || echo unknown)$(git -C "$REPO" diff --quiet HEAD -- modules 2>/dev/null || echo +dirty)
cmdline=$KERNEL_CMDLINE
EOF
cp "$MNT/etc/vca-node-image" "$MNT/boot/efi/vca-node-image.txt"

in_chroot dkms status
kill_chroot_procs
for m in run dev/pts dev sys proc boot/efi; do umount "$MNT/$m"; done
umount "$MNT"
fsck.vfat -n "${LOOP}p1"
e2fsck -f -n "${LOOP}p2"
losetup -d "$LOOP"; LOOP=""

mv -f "$TMP_IMAGE" "$OUTPUT"
(cd "$(dirname "$OUTPUT")" && sha256sum "$(basename "$OUTPUT")" > "$(basename "$OUTPUT").sha256")
log "Done: $OUTPUT ($(du -h --apparent-size "$OUTPUT" | cut -f1) apparent, $(du -h "$OUTPUT" | cut -f1) allocated), kernel $KVER"
cat "$OUTPUT.sha256"
