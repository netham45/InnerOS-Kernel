#!/bin/bash
# fixtures/wineapps/run-apps.sh PORT TAG [targets...] : stage guest-apps.sh + the d3d sources into the guest at kvmhost:127.0.0.1:PORT, run it, fetch artifacts/wineapps/TAG/.
set -u
PORT=$1; TAG=$2; shift 2; HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
K=${KVM_KMOD_KEY:-$HOME/lkl-freebsd/vm/id_ed25519}; A=$ROOT/artifacts/wineapps/$TAG; mkdir -p "$A"
SSHO="-i $K -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ServerAliveInterval=30"
GS() { ssh -J kvmhost -p $PORT $SSHO ubuntu@127.0.0.1 "$@"; }
for i in $(seq 1 60); do GS true 2>/dev/null && break; sleep 5; done
GS 'mkdir -p /tmp/wineapps'
scp -q -J kvmhost -P $PORT $SSHO "$HERE/guest-apps.sh" "$HERE/d3d9_test.c" "$HERE/d3d11_test.c" "$HERE/d3d12_test.c" "$HERE/winforms_test.cs" "$HERE/tcptable_test.c" ubuntu@127.0.0.1:/tmp/wineapps/
[ -f /tmp/wine-wow64.tgz.staged ] || true
[ "${WINEKIND:-w11}" = apt9 ] || GS '[ -s /tmp/wine-wow64.tgz ]' 2>/dev/null || scp -q -J kvmhost -P $PORT $SSHO "${WINE11_TGZ:-/tmp/wine/stage/wine-wow64.tgz}" ubuntu@127.0.0.1:/tmp/wine-wow64.tgz
T0=$(date +%s)
GS "SKIP_APT=${SKIP_APT:-0} WINEKIND=${WINEKIND:-w11} bash /tmp/wineapps/guest-apps.sh $* < /dev/null" > "$A/run.out" 2>&1; RC=$?
echo "apps rc=$RC elapsed=$(( $(date +%s) - T0 ))s" | tee "$A/rc.txt"
GS 'cd /tmp/apps-out && tar czf /tmp/apps-receipt.tgz apps.log *.png *.out *.txt *.json *.err wine-version.txt 2>/dev/null; ls -l /tmp/apps-receipt.tgz' >> "$A/run.out" 2>&1
scp -q -J kvmhost -P $PORT $SSHO ubuntu@127.0.0.1:/tmp/apps-receipt.tgz "$A/" 2>/dev/null && (cd "$A" && tar xzf apps-receipt.tgz && rm -f apps-receipt.tgz)
grep -a "APPS_RESULT\|APPS_DONE" "$A/run.out" | tail -12; exit $RC
