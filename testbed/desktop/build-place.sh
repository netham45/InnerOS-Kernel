#!/bin/bash
# build-place.sh COMMAND...: runs a build in one of kvmhost's three build places (/root/lanes/build.lock, build.2.lock, build.3.lock), as soon as
# one is empty and 6 GiB are free, first come first served.  It gets 2 GiB, four CPUs (use 4 jobs), and only CPU time that no session wants.
# A core build takes what an earlier one compiled from ccache, wherever its sources are.
# Installed on kvmhost as /root/lanes/build.
export CORE_COMPILER_CACHE=${CORE_COMPILER_CACHE-ccache} CCACHE_BASEDIR=${CCACHE_BASEDIR-/root} CCACHE_NOHASHDIR=${CCACHE_NOHASHDIR-true}
place() {
    while :; do
        for lock in /root/lanes/build{,.2,.3}.lock; do
            exec 9>> "$lock"
            flock -n 9 && return
        done
        sleep 2
    done
}
exec 7>> /root/lanes/build.turn.lock
flock 7
place
exec 7>&-
# one at a time looks at the free memory, and gives the one before it time to take its share
exec 8>> /root/lanes/build.memory.lock
flock 8
while [ "$(awk '/MemAvailable/ { print $2 }' /proc/meminfo)" -lt $((6 << 20)) ]; do sleep 5; done
(sleep 10) 9>&- &
exec 8>&-
systemctl set-property --runtime build.slice CPUWeight=10
exec systemd-run --scope -q --slice=build.slice -p MemoryMax=2G -p CPUQuota=400% nice -n 10 "$@"
