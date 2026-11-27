#!/bin/sh
# Only installed in the separate benchmark guest; leave the user's root image alone.
set -eu
if ! id ps5bench >/dev/null 2>&1; then
    useradd -M -u 2000 -d /home/ps5bench -s /bin/bash -G audio,render,video ps5bench
fi
install -d -m 0755 -o ps5bench -g ps5bench /home/ps5bench
if [ ! -f /home/ps5bench/.profile ]; then
    cp -a /etc/skel/. /home/ps5bench/
fi
install -d -m 0700 -o ps5bench -g ps5bench /home/ps5bench/.config
install -d -m 0700 -o ps5bench -g ps5bench /home/ps5bench/.config/autostart
install -m 0644 -o ps5bench -g ps5bench \
    /opt/ps5wl-benchmark/ps5wl-bench-graphics.desktop \
    /home/ps5bench/.config/autostart/ps5wl-bench-graphics.desktop
touch /home/ps5bench/ps5wl-graphics.log
chown -R ps5bench:ps5bench /home/ps5bench
runuser -u ps5bench -- test -w /home/ps5bench/.config
runuser -u ps5bench -- test -w /home/ps5bench/.config/autostart
printf 'bench_load unix_s=%s action=user_setup result=ok user=ps5bench uid=%s\n' \
    "$(date +%s)" "$(id -u ps5bench)"
