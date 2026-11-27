#!/bin/bash
# fixtures/steam/guest.sh - the Steam-under-Wine recipe, run INSIDE the guest (the native Ubuntu 24.04 control VM and the LKL guest use the
# identical script, so every LKL difference is a real one).  Stock unmodified Wine and stock Ubuntu packages only.
#
#   WINEKIND=apt9  the Ubuntu 24.04 wine 9.0 package (wine64 + wine32:i386, the old two-loader WoW64)
#   WINEKIND=w11   the stock wine-11.0 new-WoW64 build, tarball /tmp/wine-wow64.tgz extracted to /opt/wine-wow64
#   STEAM_ARGS     extra steam.exe arguments.  Natively (Ubuntu wine 9, 3072 MiB) the default CEF run crashes steamwebhelper.exe; "-no-cef-sandbox -cef-disable-gpu
#                  -cef-disable-gpu-compositing" reaches the login window in ~4.5 min (artifacts/steam/native-apt9-flags-s1)
#   OUT            result dir (default /tmp/steam-out)    LOGIN_WAIT  seconds to wait for the login window (default 2400)
#   SETUP          path of SteamSetup.exe (default /tmp/SteamSetup.exe; downloaded from the official CDN when absent)
#   SKIP_APT=1     packages already installed (a re-run on the same guest)
#
# Steps: packages -> Xvfb :77 -> wineboot prefix -> SteamSetup.exe /S -> steam.exe (self-update over the network, steamwebhelper/CEF) ->
# poll until the LOGIN window is up (OCR of the screen finds "Sign in"/"Account name"; screenshots every SHOT_EVERY s) -> collect logs.
# Prints "STEAM_RESULT login=yes|likely|no ..." (yes = OCR read "Sign in"/"Account name"; likely = the CEF Steam UI loaded and rendered - view login.png) and exits 0 for yes/likely.
set -u
WINEKIND=${WINEKIND:-apt9}; OUT=${OUT:-/tmp/steam-out}; LOGIN_WAIT=${LOGIN_WAIT:-2400}; SHOT_EVERY=${SHOT_EVERY:-30}
SETUP=${SETUP:-/tmp/SteamSetup.exe}; STEAM_ARGS=${STEAM_ARGS:-}
URL=https://cdn.cloudflare.steamstatic.com/client/installer/SteamSetup.exe
rm -rf "$OUT"; mkdir -p "$OUT"; exec > >(tee -a "$OUT/guest.log") 2>&1
t0=$(date +%s); el() { echo $(( $(date +%s) - t0 )); }
echo "== steam recipe kind=$WINEKIND args='$STEAM_ARGS' $(date -u +%FT%TZ) kernel=$(uname -r) mem=$(free -m | awk '/Mem:/{print $2}')MB cpus=$(nproc)"

if [ "${SKIP_APT:-0}" != 1 ]; then
  export DEBIAN_FRONTEND=noninteractive
  aptq() { sudo -E apt-get install -y "$@" > "${OUT:-/tmp}/apt-install.log" 2>&1; local rc=$?; tail -2 "${OUT:-/tmp}/apt-install.log"; [ $rc = 0 ] || { echo "APT_INSTALL_FAILED rc=$rc"; exit 4; }; }   # a pipe into tail would hide apt's exit status
  PK="xvfb xauth x11-utils xdotool imagemagick tesseract-ocr curl ca-certificates cabextract winbind strace fonts-liberation libgl1 libgl1-mesa-dri mesa-vulkan-drivers libvulkan1"
  if [ "$WINEKIND" = apt9 ]; then
    sudo dpkg --add-architecture i386; sudo -E apt-get update -qq
    aptq $PK wine wine64 wine32:i386 libwine libwine:i386
  else
    sudo -E apt-get update -qq; aptq $PK
    sudo mkdir -p /opt && sudo tar xzf /tmp/wine-wow64.tgz -C /opt
  fi
  echo "packages done $(el)s"
fi
if [ "$WINEKIND" = apt9 ]; then WINE=wine; else WINE=/opt/wine-wow64/bin/wine; export PATH=/opt/wine-wow64/bin:$PATH; fi
$WINE --version | tee "$OUT/wine-version.txt"

# a reused guest accumulates Wine prefixes (1-3 GB each) and Steam fails with "needs 250MB of free disk space": drop every other prefix and require 4 GB free
for p in $HOME/.wine $HOME/.wine-*; do [ "$p" = "$HOME/.wine-steam-$WINEKIND" ] || rm -rf "$p"; done
free_mb=$(df -m --output=avail / | tail -1); [ "${free_mb:-0}" -ge 4096 ] || { echo "STEAM_RESULT login=no reason=guest-disk-full free_mb=$free_mb"; exit 3; }
export DISPLAY=:77 WINEPREFIX=$HOME/.wine-steam-$WINEKIND WINEDLLOVERRIDES="mscoree,mshtml=" WINEDEBUG=${WINEDEBUG:-err+all,fixme-all}${WINEDEBUG_EXTRA:+,$WINEDEBUG_EXTRA}
rm -rf "$WINEPREFIX"
Xvfb :77 -screen 0 1280x1024x24 -nolisten tcp > "$OUT/xvfb.log" 2>&1 & XPID=$!
for i in $(seq 1 50); do [ -S /tmp/.X11-unix/X77 ] && break; sleep 0.2; done
cleanup() { $WINE_SERVER -k >/dev/null 2>&1; kill $XPID 2>/dev/null; }
WINE_SERVER=wineserver; [ "$WINEKIND" = w11 ] && WINE_SERVER=/opt/wine-wow64/bin/wineserver
trap cleanup EXIT

s=$(date +%s); timeout 900 $WINE wineboot --init > "$OUT/wineboot.log" 2>&1 < /dev/null; echo "wineboot rc=$? $(( $(date +%s)-s ))s"
$WINE_SERVER -w 2>/dev/null
[ -s "$SETUP" ] || curl -fsSL -o "$SETUP" "$URL"; ls -l "$SETUP"; sha256sum "$SETUP" | cut -c1-64 | tee "$OUT/setup.sha256"
s=$(date +%s); timeout 600 $WINE "$SETUP" /S > "$OUT/install.log" 2>&1 < /dev/null; echo "SteamSetup /S rc=$? $(( $(date +%s)-s ))s"
$WINE_SERVER -w 2>/dev/null
STEAMDIR="$WINEPREFIX/drive_c/Program Files (x86)/Steam"
[ -f "$STEAMDIR/Steam.exe" ] || [ -f "$STEAMDIR/steam.exe" ] || { echo "STEAM_RESULT login=no reason=install-failed elapsed=$(el)s"; exit 2; }

cd "$STEAMDIR"
[ -n "${RUNTIME_TMPFS_MB:-}" ] && sudo mount -o remount,size=${RUNTIME_TMPFS_MB}m /run/user/$(id -u) && echo "remounted /run/user tmpfs to ${RUNTIME_TMPFS_MB}m"
# PIN_SERVER=N: start the persistent wineserver pinned to host CPU N before Steam (wine clients then connect to it); PIN_CLIENT=N: pin the wine client process tree to CPU N.
[ -n "${PIN_SERVER:-}" ] && { taskset -c $PIN_SERVER wineserver -p; sleep 2; echo "wineserver pinned to CPU $PIN_SERVER: $(taskset -p $(ps -eo pid,comm | awk "\$2==\"wineserver64\" {print \$1; exit}") 2>&1)"; }
PINC=""; [ -n "${PIN_CLIENT:-}" ] && PINC="taskset -c $PIN_CLIENT"
# WS_SBPF=1: run the persistent wineserver in the foreground under `strace -f --seccomp-bpf` (only the listed syscalls stop the tracee, everything else runs untraced) -> $OUT/wineserver-sbpf.strace
if [ "${WS_SBPF:-0}" = 1 ]; then
  strace -f --seccomp-bpf -tt -T -y -s 48 -e trace=socket,bind,listen,accept,accept4,connect,shutdown,getsockname,getpeername,setsockopt,recvfrom,sendto -o "$OUT/wineserver-sbpf.strace" wineserver -f -p > "$OUT/wineserver-sbpf.log" 2>&1 & WSSB=$!
  sleep 3; echo "wineserver under seccomp-bpf strace: $(ps -eo pid,comm | awk '$2=="wineserver64" {print $1; exit}')"
fi
# HOSTRING=1: blob with the host-socket event ring (/proc/net/lkl_host_socket_trace): reset at launch, gzip dumps at +45/+75/+105/+150 s into $OUT/ring-<t>.txt.gz (the ring keeps the last 32768 events)
if [ "${HOSTRING:-0}" = 1 ] && [ -e /proc/net/lkl_host_socket_trace ]; then
  echo 1 | sudo tee /proc/net/lkl_host_socket_trace_reset >/dev/null
  ( for t in 45 75 105 150; do sleep $(( t - ${prev:-0} )); prev=$t; sudo cat /proc/net/lkl_host_socket_trace | gzip -1 > "$OUT/ring-$t.txt.gz"; done ) & RGPID=$!
fi
# TRACE_EIA=1: attach strace (-tt -T, this ONE thread only) to Steam's `EarlyIPCAccept` thread in steamwebhelper as soon as it appears (it creates one 25 MiB section per accepted IPC connection) -> $OUT/eia.strace; also names every thread at that moment into $OUT/eia-threads.txt
if [ "${TRACE_EIA:-0}" = 1 ]; then
  ( for i in $(seq 1 1500); do t=$(grep -l '^EarlyIPCAccept' /proc/[0-9]*/task/[0-9]*/comm 2>/dev/null | head -1); if [ -n "$t" ]; then tid=$(echo "$t" | cut -d/ -f5); pid=$(echo "$t" | cut -d/ -f3); ps -eLo pid,tid,comm > "$OUT/eia-threads.txt"; echo "EarlyIPCAccept tid=$tid pid=$pid found after $i polls" > "$OUT/eia.info"; sudo timeout 60 strace -tt -T -s 80 -y -p $tid -o "$OUT/eia.strace" >/dev/null 2>&1; break; fi; sleep 0.2; done ) & EIAPID=$!
fi
# PW_TRACE=1: blobs with the short-write tracer: enable and clear /proc/lkl_pw_trace at launch (dumped into $OUT/pw_trace.txt at collection)
[ "${PW_TRACE:-0}" = 1 ] && [ -e /proc/lkl_pw_trace ] && { echo reset | sudo tee /proc/lkl_pw_trace >/dev/null; echo 1 | sudo tee /proc/lkl_pw_trace >/dev/null; }
# SIG_COUNT=1: from 120 s after launch count the signals wineserver sends (tgkill/kill/tkill = SIGUSR1 thread suspend / system APC delivery) for 90 s -> $OUT/sigcount.txt
if [ "${SIG_COUNT:-0}" = 1 ]; then
  ( sleep 120; wsp=$(ps -eo pid,comm | awk '$2=="wineserver64" {print $1; exit}'); [ -n "$wsp" ] && sudo timeout 90 strace -c -f -p $wsp -e trace=tgkill,kill,tkill -o $OUT/sigcount.txt >/dev/null 2>&1 ) & SCPID=$!
fi
# SIGSTAT=1: LKL core signal-latency counters (/proc/lkl_sigstat, root; blobs with the counters only): enable+clear at launch, snapshot every 10 s into $OUT/sigstat.log
if [ "${SIGSTAT:-0}" = 1 ] && [ -e /proc/lkl_sigstat ]; then
  echo 1 | sudo tee /proc/lkl_sigstat >/dev/null
  ( while :; do { echo "== $(date +%T) t=$(( $(date +%s) - ${T0:-0} ))"; sudo cat /proc/lkl_sigstat; } >> "$OUT/sigstat.log" 2>&1; sleep 10; done ) & SSPID=$!
fi
COMP=""; if [ "${COMPETITOR:-0}" = 1 ]; then ( while :; do :; done ) & COMP=$!; echo "cpu competitor pid $COMP"; fi
# WS_WATCH=1: when the CEF UI logs "failed to reach open state" (websocket handshake to the Steam client stalled), snapshot the socket state and attach strace to
# wineserver + steam.exe for 30 s (covers the next retry) into $OUT/wsfail/
if [ "${WS_WATCH:-0}" = 1 ]; then
  ( while :; do if grep -qa "failed to reach open state" "$STEAMDIR/logs/webhelper_js.txt" 2>/dev/null; then d=$OUT/wsfail; mkdir -p $d
        ss -tanpe > $d/ss-tanpe.txt 2>&1; cat /proc/net/tcp > $d/proc-net-tcp.txt; date +%T.%N > $d/time.txt; [ -e /proc/net/lkl_host_socket_trace ] && sudo cat /proc/net/lkl_host_socket_trace | gzip -1 > $d/hostring.txt.gz; cp "$STEAMDIR/logs/webhelper_js.txt" $d/; wsp=$(ps -eo pid,args | awk '/wineserver64/ && !/awk/ {print $1; exit}'); for l in /proc/$wsp/fd/*; do case "$(readlink $l)" in *eventpoll*) cat /proc/$wsp/fdinfo/$(basename $l) > $d/epoll-fdinfo-$(basename $l).txt;; esac; done; for e in $(ss -tanpe | awk -v w=$wsp '$1!="UNCONN" && $0 ~ "pid="w {print}' | grep -o "fd=[0-9]*" | cut -d= -f2); do cat /proc/$wsp/fdinfo/$e > $d/fdinfo-sock-$e.txt 2>/dev/null; done; cp "$STEAMDIR/logs/transport_steamui.txt" $d/ 2>/dev/null
        ws=$(ps -eo pid,args | awk '/wineserver64/ && !/awk/ {print $1; exit}'); st=$(ps -eo pid,args | awk '/steam\.exe/ && !/awk/ {print $1; exit}')
        for p in $ws $st; do cat /proc/$p/status > $d/status-$p.txt; for t in /proc/$p/task/*; do echo "$(basename $t) $(cat $t/comm) $(cat $t/wchan 2>/dev/null) $(awk '{print $3}' $t/stat)"; done > $d/threads-$p.txt; done
        [ -n "$ws" ] && sudo timeout 40 strace -f -tt -s 64 -y -e trace=network,epoll_ctl,epoll_wait,epoll_pwait,poll,ppoll,close,shutdown -p $ws -o $d/wineserver.strace >/dev/null 2>&1 &
        [ -n "$st" ] && sudo timeout 40 strace -f -tt -s 64 -y -e trace=network,poll,ppoll,epoll_wait,epoll_pwait -p $st -o $d/steam.strace >/dev/null 2>&1 &
        sleep 45; ss -tanpe > $d/ss-tanpe.after.txt 2>&1; break; fi; sleep 2; done ) & WSWPID=$!
fi
STR=""
if [ "${TRACE_MM:-0}" = 1 ]; then
  STR="strace -f -qq --seccomp-bpf -y -tt -s 0 -e trace=mmap,munmap,mremap,ftruncate,fallocate,madvise,unlink,unlinkat,openat,memfd_create -o /tmp/mm.strace.raw"
  # TRACE_MM_STACK=1: also unwind the user stack (strace -k) at every traced call; the 25 MiB tmpmap mmaps' stacks are extracted into $OUT/mm-pool-stacks.txt
  [ "${TRACE_MM_STACK:-0}" = 1 ] && STR="strace -k -f -qq --seccomp-bpf -y -tt -s 0 -e trace=mmap,ftruncate -o /tmp/mm.strace.raw"
  ( while :; do echo "== $(date +%T.%N)" >> $OUT/ps-log.txt; ps -eo pid,args | grep -E "steam|Cr[A-Z]|wineserver" | grep -v grep >> $OUT/ps-log.txt; sleep 5; done ) & PSLPID=$!
fi
if [ "${TRACE_NET:-0}" = 1 ]; then
  STR="strace -f -qq --seccomp-bpf -y -tt -s 96 -e trace=network,epoll_ctl,epoll_create1,close,dup,dup2,dup3,fcntl,ioctl,read,write -o /tmp/net.strace.raw"
fi
[ "${STRACE_FT:-0}" = 1 ] && STR="strace -f -qq -e trace=ftruncate,fallocate -s 0 -o $OUT/ftruncate.strace"
( $PINC $STR $WINE "C:\\Program Files (x86)\\Steam\\steam.exe" $STEAM_ARGS > "$OUT/wine.log" 2>&1 < /dev/null ) & WPID=$!
echo "steam launched pid=$WPID at $(el)s"
login=no; n=0; last=0; gone=0; likely=0
# FAULT_WATCH=1: when wine.log gains an "Unhandled page fault/exception", snapshot maps/status/wchan of every steam/winedbg process (the faulting process stays frozen
# in its exception handler until the debugger returns) into $OUT/fault-N/.
if [ "${FAULT_WATCH:-0}" = 1 ]; then
  ( seen=0; while :; do c=$(grep -ac "Unhandled" "$OUT/wine.log" 2>/dev/null); if [ "${c:-0}" -gt "$seen" ]; then seen=$c; d=$OUT/fault-$seen; mkdir -p $d; grep -a "Unhandled" "$OUT/wine.log" > $d/msgs.txt
      ps -eLo pid,tid,stat,wchan:20,args > $d/ps-threads.txt 2>&1
      for p in $(ps -eo pid,args | awk '/steamwebhelper|steam\.exe|winedbg|wineserver/ && !/awk/ {print $1}'); do cat /proc/$p/maps > $d/maps-$p.txt 2>&1; cat /proc/$p/status > $d/status-$p.txt 2>&1; done; fi; u=$(df -m --output=used /run/user/$(id -u) 2>/dev/null | tail -1 | tr -d " "); if [ "${u:-0}" -gt 200 ] && [ -z "${shm_done:-}" ]; then shm_done=1; d=$OUT/shmfull; mkdir -p $d; df -m /run/user/$(id -u) > $d/df.txt; top -H -b -n1 -w 200 2>/dev/null | head -40 > $d/top.txt
      for p in $(ps -eo pid,args | awk '/steamwebhelper|Cr[A-Z]|steam\.exe/ && !/awk/ {print $1}'); do cp /proc/$p/smaps $d/smaps-$p.txt 2>/dev/null; cat /proc/$p/status > $d/status-$p.txt 2>/dev/null; for t in /proc/$p/task/*; do echo "$(basename $t) $(cat $t/comm 2>/dev/null) $(cat $t/wchan 2>/dev/null) $(awk '{print $3}' $t/stat 2>/dev/null)" ; done > $d/threads-$p.txt 2>/dev/null; done; fi
      # content sample of the 25 MiB tmpmap pools (first 96 B at 4 offsets + printable-string census) of every process that maps them: what is Chromium/Wine putting in them?
      if [ -n "${shm_done:-}" ] && [ -z "${pool_done:-}" ]; then pool_done=1; for p in $(ps -eo pid,args | awk '/CrBrowserMain|CrGpuMain|steam\.exe/ && !/awk/ {print $1}'); do sudo python3 -c '
import re,sys
pid=int(sys.argv[1]); out=[]
try:
    maps=open("/proc/%d/smaps"%pid).read().split("\n"); mem=open("/proc/%d/mem"%pid,"rb",0)
except Exception as e:
    print("cannot open:",e); sys.exit(0)
n=0
for i,l in enumerate(maps):
    m=re.match(r"([0-9a-f]+)-([0-9a-f]+) rw-s .*tmpmap",l)
    if not m: continue
    a,b=int(m.group(1),16),int(m.group(2),16)
    if not (25000*1024 <= b-a <= 27000*1024): continue
    n+=1
    try: blk=__import__("os").stat("/proc/%d/map_files/%x-%x"%(pid,a,b)).st_blocks*512//1024
    except Exception as e: blk=-1
    nz=0; tot=0
    for pg in range(0,(b-a)//4096,25):                 # every 25th page: how many are non-zero?
        try: mem.seek(a+pg*4096); d=mem.read(4096)
        except Exception: continue
        tot+=1; nz+= (d.count(0)!=len(d))
    print("pool %x-%x file_allocated=%d kB (st_blocks) sampled_pages=%d nonzero=%d"%(a,b,blk,tot,nz))
    if n>6: continue
    for off in (0,4096,1<<20,12<<20,(b-a)-8192):
        try:
            mem.seek(a+off); d=mem.read(96)
        except Exception as e: d=b"ERR"+str(e).encode()
        print("pool %x+%x: %s"%(a,off,d.hex()), "|", re.sub(rb"[^ -~]",b".",d).decode())
print("pools=%d"%n)
' $p > $d/pooldump-$p.txt 2>&1; done; fi
      sleep 1; done ) & FWPID=$!
fi
deadline=$(( $(date +%s) + LOGIN_WAIT ))
while [ "$(date +%s)" -lt "$deadline" ]; do
  sleep 10
  now=$(date +%s)
  if [ $(( now - last )) -ge "$SHOT_EVERY" ]; then
    last=$now; n=$((n+1)); f=$(printf "$OUT/shot-%03d.png" $n)
    import -display :77 -window root "$f" 2>/dev/null
    cols=$(identify -format %k "$f" 2>/dev/null || echo 0)
    txt=$(tesseract "$f" - 2>/dev/null | tr '\n' ' ' | tr -s ' ' | cut -c1-160)
    wins=$(xdotool search --onlyvisible --name . 2>/dev/null | wc -l)
    procs=$(ps -eo comm | grep -ci "steam")
    echo "[$(el)s] shot=$n colors=$cols visible_windows=$wins steam_procs=$procs run_user_tmpfs_used_mb=$(df -m --output=used /run/user/1000 2>/dev/null | tail -1 | tr -d " ") memfree_mb=$(awk "/MemAvailable/{print int(\$2/1024)}" /proc/meminfo) ocr: $txt"
    if echo "$txt" | grep -qiE "sign in|account name|password"; then login=yes; cp "$f" "$OUT/login.png"; break; fi
    # The login UI's text may not render (no web fonts yet), so OCR can miss a perfectly good login window: the webhelper log shows the first CEF page
    # (the Steam UI shared JS context) loaded, a window is visible and the screen is rendered (> 600 colors) for 4 consecutive shots = login=likely (judge login.png).
    if grep -qa "SP Shared JS Context: STARTUP LoadStart" "$STEAMDIR/logs/webhelper.txt" 2>/dev/null && [ "${wins:-0}" -ge 1 ] && [ "${cols:-0}" -gt 600 ]; then likely=$((likely+1)); else likely=0; fi
    if [ "$likely" -ge 4 ]; then
      # settle: crash dialogs / transport errors from the webhelper appear 30-90 s after the first paint (seen on LKL apt Wine 9); screenshot again afterwards
      sleep ${SETTLE:-90}; import -display :77 -window root "$OUT/login-settled.png" 2>/dev/null
      login=likely; cp "$OUT/login-settled.png" "$OUT/login.png" 2>/dev/null || cp "$f" "$OUT/login.png"; break
    fi
  fi
  # steam.exe is a bootstrapper: it updates, exits and re-launches the real client detached, so the launcher PID ending is NOT the end.  Stop only when no
  # steam/wine process is left for 6 consecutive polls (60 s).
  # Bootstrapper stall (seen natively and on LKL): "Update complete, launching Steam..." in bootstrap_log but the client never starts (no webhelper.txt) 300 s later.
  if grep -qa "Update complete, launching Steam" "$STEAMDIR/logs/bootstrap_log.txt" 2>/dev/null; then
    [ -n "${relaunch_t:-}" ] || relaunch_t=$(date +%s)
    if [ ! -f "$STEAMDIR/logs/webhelper.txt" ] && [ $(( $(date +%s) - relaunch_t )) -gt 300 ]; then echo "[$(el)s] bootstrap stall: client never relaunched"; stall=1; break; fi
  fi
  if ps -eo comm | grep -qiE "steam|wineserver|wine64|wine-preloader|winedevice"; then gone=0; else gone=$((gone+1)); fi
  if [ "${gone:-0}" -ge 6 ]; then echo "[$(el)s] no steam/wine process left"; break; fi
done
import -display :77 -window root "$OUT/final.png" 2>/dev/null
# per-process shared-memory footprint (Wine section files live in /run/user/UID/wine/.../tmpmap-*): RssShmem vs the sum of tmpmap mapping sizes, and tmpfs use
{ df -m /run/user/$(id -u) /dev/shm | cat; for p in $(ps -eo pid,args | awk '/steam\.exe|steamwebhelper|Cr[A-Z]/ && !/awk/ {print $1}'); do
    [ -r /proc/$p/maps ] && echo "pid $p $(grep -E '^Name' /proc/$p/status | tr -d '\t') $(grep -E 'RssShmem' /proc/$p/status | tr -d '\t') tmpmap_total_kb=$(python3 -c "import sys;t=0
for l in open('/proc/$p/maps'):
    if 'tmpmap' in l:
        x,y=l.split()[0].split('-'); t+=int(y,16)-int(x,16)
print(t>>10)")"; done; } > "$OUT/procmem.txt" 2>&1
echo "== collect"
mkdir -p "$OUT/steam-logs"; cp "$STEAMDIR"/logs/*.txt "$OUT/steam-logs/" 2>/dev/null
[ -e /proc/lkl_pw_trace ] && sudo cat /proc/lkl_pw_trace > "$OUT/pw_trace.txt" 2>&1; ps -eo pid,ppid,etime,stat,rss,args > "$OUT/ps.txt"; ps -eLo pid,tid,comm > "$OUT/threads-all.txt"
{ xdotool search --onlyvisible --name . 2>/dev/null | while read w; do echo "$w '$(xdotool getwindowname $w)' $(xdotool getwindowgeometry $w | tr '\n' ' ')"; done; } > "$OUT/windows.txt"
sudo dmesg 2>/dev/null | grep -aE "segfault|general protection|Out of memory|oom" | tail -20 > "$OUT/dmesg-faults.txt"
grep -a "err:" "$OUT/wine.log" | sort | uniq -c | sort -rn | head -40 > "$OUT/wine-err-summary.txt"
du -sh "$STEAMDIR" 2>/dev/null | tee "$OUT/steam-size.txt"
# a Wine crash report in wine.log means the "UI" can be a crash dialog (seen: steamwebhelper.exe page faults): never count it as a login
if [ "$login" = likely ] && grep -qa "Unhandled" "$OUT/wine.log" 2>/dev/null; then login=no; crash=1; fi
if [ "$login" = likely ] && grep -qa "Connection rejected" "$STEAMDIR/logs/transport_steamui.txt" 2>/dev/null; then login=no; crash=2; fi
if [ "$login" = likely ] && { grep -qa "Transport Error" "$OUT/windows.txt" 2>/dev/null || grep -qa "ReportTransportFailure" "$STEAMDIR/logs/transport_steamui.txt" 2>/dev/null || grep -qa "failed to reach open state" "$STEAMDIR/logs/webhelper_js.txt" 2>/dev/null; }; then login=no; crash=3; fi
[ -n "${COMP:-}" ] && kill $COMP 2>/dev/null
[ -n "${PSLPID:-}" ] && kill $PSLPID 2>/dev/null
[ -n "${SSPID:-}" ] && kill $SSPID 2>/dev/null
[ -n "${RGPID:-}" ] && kill $RGPID 2>/dev/null
[ -n "${WSSB:-}" ] && kill $WSSB 2>/dev/null
[ -n "${SCPID:-}" ] && wait $SCPID 2>/dev/null
[ -n "${WSWPID:-}" ] && kill $WSWPID 2>/dev/null
[ -f /tmp/net.strace.raw ] && { gzip -c /tmp/net.strace.raw > "$OUT/net.strace.gz"; ls -l /tmp/net.strace.raw "$OUT/net.strace.gz"; rm -f /tmp/net.strace.raw; }
[ -f /tmp/mm.strace.raw ] && [ "${TRACE_MM_STACK:-0}" = 1 ] && { awk '/^[0-9]+ [0-9:.]+ /{keep = ($0 ~ /, 26218496, /)} keep {print}' /tmp/mm.strace.raw | head -c 4000000 > "$OUT/mm-pool-stacks.txt"; wc -l "$OUT/mm-pool-stacks.txt"; }
[ -f /tmp/mm.strace.raw ] && { grep -a "tmpmap\|ftruncate\|fallocate\|MADV_\|unlink" /tmp/mm.strace.raw > "$OUT/mm.strace"; wc -l /tmp/mm.strace.raw "$OUT/mm.strace"; rm -f /tmp/mm.strace.raw; }
[ -n "${FWPID:-}" ] && kill $FWPID 2>/dev/null
echo "STEAM_RESULT login=$login kind=$WINEKIND elapsed=$(el)s shots=$n${stall:+ reason=bootstrap-stall}${crash:+ reason=$([ "$crash" = 1 ] && echo wine-crash || { [ "$crash" = 3 ] && echo ws-handshake-failed || echo transport-rejected; })}"
[ "$login" = yes ] || [ "$login" = likely ]
