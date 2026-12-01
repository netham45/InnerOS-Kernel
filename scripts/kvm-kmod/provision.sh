#!/bin/sh
# Only the disposable QEMU guest invokes this script, as root.
set -eu
[ "$(uname -s)" = FreeBSD ]
[ "$(id -u)" = 0 ]
: "${TIER:?}" "${HTTP_PORT:?}" "${SSH_PUBLIC_KEY:?}"
sysrc sshd_enable=YES
sysrc linux_enable=NO
sysrc growfs_enable=YES
sysrc -f /boot/loader.conf console=comconsole
sysrc -f /boot/loader.conf comconsole_speed=115200
sysrc -f /boot/loader.conf boot_serial=YES
printf '\ndebug.debugger_on_panic="0"\nkern.panic_reboot_wait_time="2"\n' >> /boot/loader.conf
sysrc dumpdev=/dev/vtbd1
sysrc dumpdir=/var/crash
sysrc savecore_enable=YES
sysrc savecore_flags=-z
printf '\ndebug.debugger_on_panic=0\nkern.panic_reboot_wait_time=2\n' >> /etc/sysctl.conf
sysctl debug.debugger_on_panic=0
sysctl kern.panic_reboot_wait_time=2
mkdir -p /var/crash
chmod 700 /var/crash
dumpon /dev/vtbd1
pw usershow builder >/dev/null 2>&1 || pw useradd builder -m -s /bin/sh
for home in /root /home/builder; do
    mkdir -p "$home/.ssh"
    printf '%s\n' "$SSH_PUBLIC_KEY" > "$home/.ssh/authorized_keys"
    chmod 700 "$home/.ssh"
    chmod 600 "$home/.ssh/authorized_keys"
done
chown -R builder:builder /home/builder/.ssh
printf '\nPort 2200\nPermitRootLogin prohibit-password\nPasswordAuthentication no\nKbdInteractiveAuthentication no\n' >> /etc/ssh/sshd_config
ssh-keygen -A
service sshd restart
mkdir -p /home/builder/lkl-kernel
chown builder:builder /home/builder/lkl-kernel
if [ ! -f /usr/src/sys/conf/kmod.mk ]; then
    fetch -o /tmp/src.txz "http://10.0.2.2:$HTTP_PORT/$TIER-src.txz"
    tar -xJf /tmp/src.txz -C / usr/src/sys
    rm /tmp/src.txz
fi
if ! command -v rsync >/dev/null; then
    fetch -o /tmp/rsync.tar.gz "http://10.0.2.2:$HTTP_PORT/rsync-3.1.3.tar.gz"
    tar -xf /tmp/rsync.tar.gz -C /tmp
    cd /tmp/rsync-3.1.3
    ./configure --disable-iconv
    touch proto.h proto.h-tstamp
    make -j2
    make install
    cd /
    rm -rf /tmp/rsync-3.1.3 /tmp/rsync.tar.gz
fi
if [ "$TIER" = 14 ] && ! command -v mke2fs >/dev/null; then
    env ASSUME_ALWAYS_YES=yes pkg bootstrap -y
    env ASSUME_ALWAYS_YES=yes pkg install -y e2fsprogs
fi
if { [ "$TIER" = 11 ] || [ "$TIER" = 11.0 ]; } && ! command -v mke2fs >/dev/null; then
    # EOL package repositories may no longer publish this ABI.
    if env ASSUME_ALWAYS_YES=yes FETCH_TIMEOUT=30 pkg bootstrap -y &&
        env ASSUME_ALWAYS_YES=yes FETCH_TIMEOUT=30 pkg install -y e2fsprogs; then
        command -v mke2fs
    else
        echo "e2fsprogs unavailable from the FreeBSD $TIER package repository" >&2
    fi
fi
cc --version
if [ "$TIER" = 11.0 ]; then
    freebsd-version -ku
    uname -a
    sysctl kern.osreldate
else
    freebsd-version -kru
fi
test -f /usr/src/sys/conf/kmod.mk
sync
