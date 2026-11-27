#!/bin/sh
# VM-only: invoked over the disposable FreeBSD serial console as root.
set -eu
[ "$(uname -s)" = FreeBSD ] || { echo 'FreeBSD VM required' >&2; exit 1; }
[ "$(id -u)" -eq 0 ] || { echo 'VM root required' >&2; exit 1; }
: "${SSH_PUBLIC_KEY:?provide the disposable VM public key}"
sysrc -f /boot/loader.conf console=comconsole
sysrc -f /boot/loader.conf comconsole_speed=115200
sysrc -f /boot/loader.conf boot_serial=YES
sed -i '' '/^ttyu0[[:space:]]/c\
ttyu0 "/usr/libexec/getty std.115200" vt100 on secure
' /etc/ttys
sysrc sshd_enable=YES
sysrc linux_enable=NO
mkdir -p /root/.ssh
chmod 700 /root/.ssh
printf '%s\n' "$SSH_PUBLIC_KEY" > /root/.ssh/authorized_keys
chmod 600 /root/.ssh/authorized_keys
# Root keys are for provisioning only; builds run as the unprivileged builder.
if ! pw usershow builder >/dev/null 2>&1; then
    pw useradd builder -m -s /bin/sh
fi
mkdir -p /home/builder/.ssh
printf '%s\n' "$SSH_PUBLIC_KEY" > /home/builder/.ssh/authorized_keys
chmod 700 /home/builder/.ssh
chmod 600 /home/builder/.ssh/authorized_keys
chown -R builder:builder /home/builder/.ssh
# Key-only authentication; no external interface is forwarded by the host.
sed -i '' '/^PermitRootLogin /d; /^PasswordAuthentication /d; /^KbdInteractiveAuthentication /d' /etc/ssh/sshd_config
printf '\nPermitRootLogin prohibit-password\nPasswordAuthentication no\nKbdInteractiveAuthentication no\n' >> /etc/ssh/sshd_config
ssh-keygen -A
service sshd restart
printf 'FREEBSD_SERIAL_OK\n'
freebsd-version -kru
uname -a
getconf PAGESIZE
df -h /
kldstat
if kldstat -n linux >/dev/null 2>&1 || kldstat -n linux64 >/dev/null 2>&1; then
    echo 'Linuxulator unexpectedly loaded' >&2
    exit 1
fi
[ "$(sysrc -n linux_enable)" = NO ]
# Reject explicit Linuxulator boot-module activation as well.
if /usr/bin/grep -E '^[[:space:]]*linux(64)?_load=["\x27]?YES' /boot/loader.conf; then
    echo 'Linuxulator enabled in loader.conf' >&2
    exit 1
fi
# Source synchronization needs rsync before the first dependency-script upload.
export ASSUME_ALWAYS_YES=yes
pkg bootstrap -y
pkg install -y rsync
