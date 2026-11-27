#!/bin/sh
# Each case returns 0 only when its observed Linux behavior matches the expectation.
set -u
case "$1" in
 fork_exec_wait)
  (sh -c 'exit 255'); [ "$?" -eq 255 ] || exit 1
  (sh -c 'sh -c "exit 73"; test "$?" -eq 73') || exit 1
  (sleep 0.01 & p=$!; wait "$p") || exit 1
  (sh -c 'sleep .01 & wait') || exit 1
  "${BAT_HELPER:-/bat/bin/linux_cases}" fork_process || exit 1
  ;;
 pipes)
  d=${BAT_TMP:-/tmp}/bat-pipes; mkdir -p "$d" || exit 1
  dd if=/dev/zero bs=1024 count=1024 2>/dev/null | md5sum > "$d/check" || exit 1
  echo 'b6d81b360a5672d80c27430f39153e2c  -' | cmp -s - "$d/check" || exit 1
  mkfifo "$d/fifo" || exit 1
  (printf 'fifo-data' > "$d/fifo") & p=$!
  x=$(cat "$d/fifo"); wait "$p" || exit 1; [ "$x" = fifo-data ] || exit 1
  rm -rf "$d"
  ;;
 file_io)
  d=${BAT_IO:-${BAT_TMP:-/tmp}/bat-io}; mkdir -p "$d" || exit 1
  dd if=/dev/zero of="$d/large" bs=1024 count=8192 2>/dev/null || exit 1
  [ "$(wc -c < "$d/large")" -eq 8388608 ] || exit 1
  before=$(sha256sum "$d/large" | awk '{print $1}')
  cp "$d/large" "$d/copy" && [ "$before" = "$(sha256sum "$d/copy" | awk '{print $1}')" ] || exit 1
  mv "$d/copy" "$d/renamed" && ln "$d/renamed" "$d/hard" && ln -s renamed "$d/soft" || exit 1
  [ "$(cat "$d/soft" | wc -c)" -eq 8388608 ] || exit 1
  i=1; while [ "$i" -le 500 ]; do : > "$d/e$i" || exit 1; i=$((i + 1)); done
  [ "$(find "$d" -name 'e*' | wc -l)" -eq 500 ] || exit 1
  sync; [ "$before" = "$(sha256sum "$d/hard" | awk '{print $1}')" ] || exit 1
  rm -rf "$d"
  ;;
 file_remount)
  proof=/bat/remount-proof
  printf 'ext4-readback\n' > "$proof" || exit 1
  sync
  mount -o remount,ro / || exit 1
  result=0
  [ "$(cat "$proof")" = ext4-readback ] || result=1
  mount -o remount,rw / || exit 1
  [ "$(cat "$proof")" = ext4-readback ] || result=1
  rm -f "$proof"
  exit "$result"
  ;;
 proc_sys)
  for p in /proc/self/maps /proc/self/status /proc/self/cmdline /proc/self/stat /proc/self/fd /proc/meminfo /proc/cpuinfo /proc/uptime /proc/version /proc/mounts /proc/sys/kernel /sys; do
   [ -r "$p" ] || exit 1
  done
  [ -c /dev/null ] && [ -c /dev/zero ] && [ -c /dev/urandom ] || exit 1
  (sleep 2) & child=$!
  [ -r "/proc/$child/status" ] && [ -r "/proc/$child/stat" ] || { kill "$child"; wait "$child" || :; exit 1; }
  kill "$child" && { wait "$child" || :; } || exit 1
  [ -d /sys/block ] && [ -w "${BAT_KMSG:-/dev/kmsg}" ] || exit 1
  ;;
 time)
  a=$(date +%s); sleep 1; b=$(date +%s); [ "$b" -ge "$a" ] && [ "$b" -le "$((a + 5))" ] || exit 1
  ;;
 misc)
  [ -n "$(uname -s)" ] && [ -n "$(id -u)" ] && [ "$(dd if=/dev/urandom bs=16 count=1 2>/dev/null | wc -c)" -eq 16 ] || exit 1
  ;;
 *) echo "unknown shell test: $1" >&2; exit 2;;
esac
