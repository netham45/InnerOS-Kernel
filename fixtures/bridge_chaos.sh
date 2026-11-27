#!/bin/sh
# bridge_chaos.sh - FreeBSD-side server killer for the socket bridge tests (runs on the VM as root).
#
#   bridge_chaos.sh PEER DIR NAME SECONDS [DOWN_MIN_MS DOWN_MAX_MS UP_MIN_MS UP_MAX_MS]
#
# Starts PEER (fixtures/bridge_peer) in the background, lets it serve for a random time, SIGKILLs it (leaving the stale socket file, like a crashed
# compositor), waits a random time with NO server, starts a new one, ... for SECONDS.  Prints one JSON line with the cycle count.  The
# last server is left stopped and its socket unlinked.
peer=$1; dir=$2; name=$3; secs=$4
dmin=${5:-100}; dmax=${6:-400}; umin=${7:-300}; umax=${8:-900}
end=$(( $(date +%s) + secs ))
cycles=0
ms() { echo "scale=3; $1 / 1000" | bc; }
rnd() { jot -r 1 "$1" "$2"; }
while [ "$(date +%s)" -lt "$end" ]; do
    "$peer" "$dir" "$name" </dev/null >/dev/null 2>&1 &
    pid=$!
    sleep "$(ms "$(rnd "$umin" "$umax")")"
    kill -9 "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
    cycles=$((cycles + 1))
    sleep "$(ms "$(rnd "$dmin" "$dmax")")"
done
rm -f "$dir/$name"
echo "{\"fixture\":\"bridge_chaos\",\"cycles\":$cycles}"
