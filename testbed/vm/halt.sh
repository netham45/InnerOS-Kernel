#!/bin/sh
# FreeBSD slot VM, as root: orderly end of one guest boot, then the core, the module, gpud and the sampler.
#   halt.sh SIDE RUN [keep-root]
# Saves the core's counters (core-snapshot.json, gpu-stats.txt) first. keep-root keeps RUN/root.ext4 (the golden image).
set -u
side=$1 run=$2 keep=${3:-}
ctl=/home/builder/tb/$side/lkl-freebsd/tools/lklctl/lklctl
server=/var/run/tb
pid1_exited() { "$ctl" snapshot core 2>/dev/null | grep -q '"proc_pid1_exits":[1-9]'; }
if kldstat -q -m lkl_loader; then
    "$ctl" snapshot core > "$run/core-snapshot.json" 2>&1
    "$ctl" gpu stats > "$run/gpu-stats.txt" 2>&1
    "$ctl" state > "$run/core-state-before-halt.txt" 2>&1
    orderly=requested
    if ! pid1_exited; then
        "$ctl" spawn /usr/bin/systemctl poweroff >> "$run/halt.log" 2>&1
        for n in $(seq 1 90); do pid1_exited && { orderly=pid1-exited; break; }; sleep 2; done
    else
        orderly=pid1-exited
    fi
    echo "ORDERLY_POWEROFF=$orderly" >> "$run/halt.log"
    "$ctl" halt >> "$run/halt.log" 2>&1; echo "HALT=$?" >> "$run/halt.log"
    sleep 2
    [ -f "$server/follower.pid" ] && kill "$(cat "$server/follower.pid")" 2>/dev/null
    sleep 1
    "$ctl" reset >> "$run/halt.log" 2>&1; echo "RESET=$?" >> "$run/halt.log"
    kldunload lkl_loader; echo "UNLOAD=$?" >> "$run/halt.log"
fi
for name in sampler gpud follower; do
    [ -f "$server/$name.pid" ] && kill "$(cat "$server/$name.pid")" 2>/dev/null
done
sleep 1
pkill -f gpud-host
rm -f "$run/swap.img" "$run/cidata.img"
[ "$keep" = keep-root ] || rm -f "$run/root.ext4"
cat "$run/halt.log"
