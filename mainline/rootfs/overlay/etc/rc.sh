#!/bin/sh
# Boot sequence: base mounts, syslogd, then /etc/rc.d/S* in order (plain scripts, argument "start").
mount -t proc proc /proc
mount -t sysfs sysfs /sys
grep -q debugfs /proc/filesystems && mount -t debugfs debugfs /sys/kernel/debug
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/pts
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /tmp
mount -t tmpfs tmpfs /run
hostname us48
# /config = awto-cfg (1 MiB jffs2, #199). No marker after mount (blank, old scratch, or mount fails) -> erase + remount.
mkdir -p /config
M=$(grep '"awto-cfg"' /proc/mtd | cut -d: -f1)
if [ -n "$M" ]; then
	mount -t jffs2 $M /config 2>/dev/null
	if [ ! -e /config/.awto-cfg ]; then
		umount /config 2>/dev/null
		echo "rc: formatting /config ($M)" > /dev/kmsg
		flash_eraseall -j -q /dev/$M && mount -t jffs2 $M /config && touch /config/.awto-cfg
	fi
fi
grep -q ' /config jffs2' /proc/mounts || echo "rc: /config not mounted, settings will not persist" > /dev/kmsg
# SP805 armed by awto-uboot (~46 s): the kernel driver feeds it (WATCHDOG_HANDLE_BOOT_ENABLED) until something opens /dev/watchdog
syslogd -O /tmp/messages -s 256 -R 192.168.25.11:514 -L	# no SysV IPC, so no logread; before rc.d so their logger lines land
# -R: house log receiver on lizard (awto-terminal#165); -L keeps the local copy
for s in /etc/rc.d/S*; do
	[ -x "$s" ] && "$s" start
done
