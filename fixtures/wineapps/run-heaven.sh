#!/bin/bash
# fixtures/wineapps/run-heaven.sh PORT TAG [modes...] : stage heaven-bench.sh into the guest at kvmhost:127.0.0.1:PORT, run it, fetch artifacts/wineapps/TAG/ (receipt + screenshots).
set -u -o pipefail
PORT=$1; TAG=$2; shift 2; HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
K=${KVM_KMOD_KEY:-$HOME/lkl-freebsd/vm/id_ed25519}; A=$ROOT/artifacts/wineapps/$TAG; mkdir -p "$A"
SSHO="-i $K -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ServerAliveInterval=30"
GS() { ssh -J kvmhost -p $PORT $SSHO ubuntu@127.0.0.1 "$@"; }
for i in $(seq 1 60); do GS true 2>/dev/null && break; sleep 5; done
GS 'mkdir -p /tmp/wineapps'
scp -q -J kvmhost -P $PORT $SSHO "$HERE/heaven-bench.sh" ubuntu@127.0.0.1:/tmp/wineapps/
GS '[ -d /opt/wine-wow64 ] || [ -s /tmp/wine-wow64.tgz ]' 2>/dev/null || scp -q -J kvmhost -P $PORT $SSHO "${WINE11_TGZ:-/tmp/wine/stage/wine-wow64.tgz}" ubuntu@127.0.0.1:/tmp/wine-wow64.tgz
T0=$(date +%s)
GS "SKIP_APT=${SKIP_APT:-0} RUNS=${RUNS:-3} BENCH_TIMEOUT=${BENCH_TIMEOUT:-2400} bash /tmp/wineapps/heaven-bench.sh $* < /dev/null" > "$A/run.out" 2>&1; RC=$?
echo "heaven rc=$RC elapsed=$(( $(date +%s) - T0 ))s" | tee "$A/rc.txt"
GS 'cd /tmp/heaven-out && tar czf /tmp/heaven-receipt.tgz heaven.log *.png *.out *.txt 2>/dev/null; ls -l /tmp/heaven-receipt.tgz' >> "$A/run.out" 2>&1
scp -q -J kvmhost -P $PORT $SSHO ubuntu@127.0.0.1:/tmp/heaven-receipt.tgz "$A/" 2>/dev/null && (cd "$A" && tar xzf heaven-receipt.tgz 2>/dev/null; rm -f heaven-receipt.tgz)
grep -a "HEAVEN_RESULT\|HEAVEN_DONE" "$A/run.out" | tail -14; exit $RC
