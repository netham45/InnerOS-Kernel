#!/bin/bash
# fixtures/desktop/hot-guest.sh SUBCOMMAND... - guest side of the G-H1 hot-plug gate (scripts/core-desktop.py, docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 5.5), run INSIDE the Ubuntu guest.
# Every load program runs under a wrapper that records its pid, its output and its exit status with the time it ended, so the gate can tell WHEN and HOW (rc 135 = SIGBUS, 134 = SIGABRT,
# 137 = SIGKILL, ...) each one ended without keeping an ssh session open.
#   prep                      create $H (mode 1777) and clear every record
#   spawn NAME CMD...         start CMD detached under the wrapper: $H/NAME.pid, NAME.out, NAME.exit (`rc=N t=EPOCH`, written when it ends)
#   status                    HOT_NOW t=..., one HOT_PROC line per spawned program (alive, rc, age = seconds since it ended), HOT_DSTATE (USER tasks in state D: pid:comm:wchan), HOT_DESKTOP
#   out NAME                  the program's output (last 4000 bytes)
#   stop-loads                kill every spawned program (wrapper and children)
#   snd-clean | snd-go | snd-go2   the handshake files of `snd_probe hot` (/tmp/snd.go, /tmp/snd.go2)
#   drop-caches               sync; echo 3 > /proc/sys/vm/drop_caches (the measurements start from a clean page cache)
#   pretouch                  touch (almost) all free guest RAM once and release it (HOT_PRETOUCH_RESERVE_MB, default 150, stays free): HOT_PRETOUCH mb=N rc=R
#   control-start             a control process (a sleeping Linux process in its own session): HOT_CONTROL pid=N start=S
#   control-check PID START   HOT_CONTROL alive=0|1 start_ok=0|1
#   pid1                      HOT_PID1 comm=... start=S (field 22 of /proc/1/stat)
# Environment: HOT_DIR (default /tmp/hot).
set -u
H=${HOT_DIR:-/tmp/hot}
ME=$(id -u)

cmd_prep() {
  rm -rf "$H"
  mkdir -p "$H"
  chmod 1777 "$H"
}

cmd_spawn() {
  local name=${1:?spawn NAME CMD...}
  shift
  rm -f "$H/$name".pid "$H/$name".out "$H/$name".exit
  nohup bash -c 'f=$1; shift; echo $$ > "$f.pid"; "$@" > "$f.out" 2>&1 < /dev/null; rc=$?; echo "rc=$rc t=$(date +%s.%N)" > "$f.exit"' _ "$H/$name" "$@" > /dev/null 2>&1 < /dev/null &
  sleep 0.3
  echo "HOT_SPAWN name=$name pid=$(cat "$H/$name.pid" 2>/dev/null)"
}

cmd_status() {
  local f name pid rc t now alive age
  now=$(date +%s.%N)
  echo "HOT_NOW t=$now"
  for f in "$H"/*.pid; do
    [ -e "$f" ] || continue
    name=$(basename "$f" .pid)
    pid=$(cat "$f")
    rc=; age=; alive=1
    if [ -f "$H/$name.exit" ]; then
      alive=0
      rc=$(sed -n 's/^rc=\([0-9]*\) .*/\1/p' "$H/$name.exit")
      t=$(sed -n 's/.* t=\(.*\)$/\1/p' "$H/$name.exit")
      age=$(awk -v n="$now" -v t="$t" 'BEGIN { printf "%.2f", n - t }')
    elif ! kill -0 "$pid" 2> /dev/null; then
      alive=0
      rc=gone
    fi
    echo "HOT_PROC name=$name pid=$pid alive=$alive rc=$rc age=$age"
  done
  dstate
  echo "HOT_DESKTOP weston=$(pgrep -u "$ME" -x weston | tr '\n' ',') kwin=$(pgrep -u "$ME" -x kwin_wayland | tr '\n' ',') plasmashell=$(pgrep -u "$ME" -x plasmashell | tr '\n' ',')"
}

# Tasks in state D that are USER tasks (a kernel thread has no command line; the LKL core's own threads legitimately sleep in D), as pid:comm:wchan
dstate() {
  local pid ppid stat wchan comm out=
  while read -r pid ppid stat wchan comm; do
    case $stat in D*) ;; *) continue ;; esac
    [ "$pid" -le 2 ] && continue
    [ "$ppid" = 2 ] && continue
    [ -s "/proc/$pid/cmdline" ] || continue
    case $comm in lkl-*|host*|idle_host*) continue ;; esac
    out="$out$pid:$comm:$wchan "
  done < <(ps -eo pid=,ppid=,stat=,wchan:32=,comm=)
  echo "HOT_DSTATE $out"
}

cmd_out() {
  tail -c 4000 "$H/${1:?out NAME}.out" 2> /dev/null
}

cmd_stop_loads() {
  local f pid
  for f in "$H"/*.pid; do
    [ -e "$f" ] || continue
    pid=$(cat "$f")
    pkill -KILL -P "$pid" 2> /dev/null
    kill -KILL "$pid" 2> /dev/null
  done
  sudo -n pkill -KILL -x snd_probe 2> /dev/null
  pkill -u "$ME" -KILL -x vkcube 2> /dev/null
  pkill -u "$ME" -KILL -x vk_compute 2> /dev/null
  pkill -u "$ME" -KILL -x wl_keymap_shm 2> /dev/null
  pkill -u "$ME" -KILL -f es2gears 2> /dev/null
  true
}

# Touch (almost) all of the guest's free RAM once and release it: the core backs guest RAM lazily from FreeBSD wired memory, so the FreeBSD side's v_wire_count follows the guest's high-water mark of
# touched pages; after this the per-cycle counters are not a measurement of the guest's first use of its memory
cmd_pretouch() {
  local avail_kb n_mb rc
  avail_kb=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
  n_mb=$(( avail_kb / 1024 - ${HOT_PRETOUCH_RESERVE_MB:-150} ))
  if [ "$n_mb" -le 64 ]; then
    echo "HOT_PRETOUCH mb=0 rc=1 avail_kb=$avail_kb"
    return 1
  fi
  python3 -c 'import sys; n = int(sys.argv[1]) << 20; b = bytearray(n); b[::4096] = b"\1" * (n // 4096); print(sum(b[::4096 * 256]))' "$n_mb" > /dev/null
  rc=$?
  echo "HOT_PRETOUCH mb=$n_mb rc=$rc avail_kb=$avail_kb"
  return $rc
}

cmd_control_start() {
  local pid
  setsid nohup sleep 2000000 < /dev/null > /dev/null 2>&1 &
  pid=$!
  sleep 0.3
  echo "HOT_CONTROL pid=$pid start=$(awk '{ print $22 }' "/proc/$pid/stat" 2> /dev/null)"
}

cmd_control_check() {
  local pid=${1:?control-check PID START} start=${2:?START} now alive=0 ok=0
  if kill -0 "$pid" 2> /dev/null; then
    alive=1
    now=$(awk '{ print $22 }' "/proc/$pid/stat" 2> /dev/null)
    [ "$now" = "$start" ] && ok=1
  fi
  echo "HOT_CONTROL alive=$alive start_ok=$ok"
}

sub=${1:-}
shift || true
case $sub in
  prep) cmd_prep ;;
  spawn) cmd_spawn "$@" ;;
  status) cmd_status ;;
  out) cmd_out "$@" ;;
  stop-loads) cmd_stop_loads ;;
  snd-clean) rm -f /tmp/snd.go /tmp/snd.go2 ;;
  snd-go) touch /tmp/snd.go ;;
  snd-go2) touch /tmp/snd.go2 ;;
  control-start) cmd_control_start ;;
  control-check) cmd_control_check "$@" ;;
  pretouch) cmd_pretouch ;;
  drop-caches) sudo -n sh -c 'sync; echo 3 > /proc/sys/vm/drop_caches' ;;
  pid1) echo "HOT_PID1 comm=$(cat /proc/1/comm) start=$(awk '{ print $22 }' /proc/1/stat)" ;;
  *) echo "usage: $0 prep|spawn NAME CMD...|status|out NAME|stop-loads|snd-clean|snd-go|snd-go2|drop-caches|pretouch|control-start|control-check PID START|pid1" >&2; exit 2 ;;
esac
