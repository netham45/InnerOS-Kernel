#!/bin/bash
# fixtures/steam/run-guest.sh PORT KIND TAG : stage the recipe into the guest reachable at kvmhost:127.0.0.1:PORT, run it, fetch a SMALL receipt set to
# artifacts/steam/TAG/ (guest.log, wine/steam logs, a few screenshots, summaries).  Large data (Wine tarball, Steam packages) stays on the guests.
# env: STEAM_ARGS LOGIN_WAIT SKIP_APT FAULT_WATCH WINEDEBUG (passed through)   WINE11_TGZ (default /tmp/wine/stage/wine-wow64.tgz, stock unpatched)
set -u
PORT=$1; KIND=$2; TAG=$3; HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
K=${KVM_KMOD_KEY:-$HOME/lkl-freebsd/vm/id_ed25519}; A=$ROOT/artifacts/steam/$TAG; mkdir -p "$A"
SSHO="-i $K -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ServerAliveInterval=30"
GS() { ssh -J kvmhost -p $PORT $SSHO ubuntu@127.0.0.1 "$@"; }
for i in $(seq 1 60); do GS true 2>/dev/null && break; sleep 5; done
scp -q -J kvmhost -P $PORT $SSHO "$HERE/guest.sh" ubuntu@127.0.0.1:/tmp/steam-guest.sh
[ "$KIND" = w11 ] && { sha256sum "${WINE11_TGZ:-/tmp/wine/stage/wine-wow64.tgz}" | cut -c1-64 > "$A/wine-tarball.sha256"; scp -q -J kvmhost -P $PORT $SSHO "${WINE11_TGZ:-/tmp/wine/stage/wine-wow64.tgz}" ubuntu@127.0.0.1:/tmp/wine-wow64.tgz; }
T0=$(date +%s)
GS "WINEKIND=$KIND STEAM_ARGS='${STEAM_ARGS:-}' LOGIN_WAIT=${LOGIN_WAIT:-2400} SKIP_APT=${SKIP_APT:-0} FAULT_WATCH=${FAULT_WATCH:-0} STRACE_FT=${STRACE_FT:-0} RUNTIME_TMPFS_MB=${RUNTIME_TMPFS_MB:-} COMPETITOR=${COMPETITOR:-0} TRACE_MM=${TRACE_MM:-0} TRACE_NET=${TRACE_NET:-0} WS_WATCH=${WS_WATCH:-0} SIG_COUNT=${SIG_COUNT:-0} SIGSTAT=${SIGSTAT:-0} WS_SBPF=${WS_SBPF:-0} HOSTRING=${HOSTRING:-0} TRACE_MM_STACK=${TRACE_MM_STACK:-0} TRACE_EIA=${TRACE_EIA:-0} WINEDEBUG_EXTRA=${WINEDEBUG_EXTRA:-} PW_TRACE=${PW_TRACE:-0} PIN_SERVER=${PIN_SERVER:-} PIN_CLIENT=${PIN_CLIENT:-} WINEDEBUG=${WINEDEBUG:-err+all,fixme-all} bash /tmp/steam-guest.sh < /dev/null" > "$A/run.out" 2>&1; RC=$?
echo "guest recipe rc=$RC elapsed=$(( $(date +%s) - T0 ))s" | tee -a "$A/run.out" > "$A/rc.txt"
GS 'cd /tmp/steam-out 2>/dev/null && { ls shot-*.png 2>/dev/null | awk "NR%6==1" > keep.txt; ls login.png final.png 2>/dev/null >> keep.txt; tail -c 3000000 wine.log > wine.tail.log; tar czf /tmp/steam-receipt.tgz --files-from=keep.txt guest.log wine.tail.log wine-err-summary.txt wine-version.txt setup.sha256 steam-size.txt ps.txt windows.txt dmesg-faults.txt xvfb.log wineboot.log install.log steam-logs login-settled.png procmem.txt ftruncate.strace mm.strace net.strace.gz sigcount.txt sigstat.log pw_trace.txt eia.strace eia.info eia-threads.txt threads-all.txt net.strace.gz mm-pool-stacks.txt ring-45.txt.gz ring-75.txt.gz ring-105.txt.gz ring-150.txt.gz wineserver-sbpf.strace wsfail ps-log.txt shmfull fault-* 2>/dev/null; ls -l /tmp/steam-receipt.tgz; }' >> "$A/run.out" 2>&1
scp -q -J kvmhost -P $PORT $SSHO ubuntu@127.0.0.1:/tmp/steam-receipt.tgz "$A/" 2>/dev/null && (cd "$A" && tar xzf steam-receipt.tgz && rm -f steam-receipt.tgz)
tail -3 "$A/run.out"; exit $RC
