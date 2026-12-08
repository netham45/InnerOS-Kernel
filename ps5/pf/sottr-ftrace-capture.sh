#!/bin/bash
# Guest capture, run as root. GAME_PID=idle traces this shell for the 10-second
# capability check; GAME_PID=early follows game/queue thread names spawned
# after attachment, without guessing the render thread from the splash screen.
# Usage: bash sottr-ftrace-capture.sh OUTPUT_DIR [SECONDS=190] [GAME_PID=auto|idle|early] [RENDER_TID=auto]
set -euo pipefail
out=${1:?OUTPUT_DIR required}; seconds=${2:-190}; game=${3:-auto}; render=${4:-auto}
mkdir -p "$out"
trace=/sys/kernel/tracing
[ -e "$trace/events/sched/sched_switch/enable" ] || trace=/sys/kernel/debug/tracing
[ -e "$trace/events/sched/sched_switch/enable" ] || { echo 'no sched_switch tracepoint' >&2; exit 1; }
dynamic=0
if [ "$game" = idle ]; then
  game=$$
  render=$$
elif [ "$game" = early ]; then
  dynamic=1
  game=$(pgrep -n -x SOTTR.exe || true)
  [ -n "$game" ] || { echo 'SOTTR.exe not running; early trace not armed' >&2; exit 2; }
  render=$game
elif [ "$game" = auto ]; then
  game=$(pgrep -n -x SOTTR.exe || true)
  [ -n "$game" ] || { echo 'SOTTR.exe not running; trace not armed' >&2; exit 2; }
fi
[ -d "/proc/$game/task" ] || { echo "missing process $game" >&2; exit 1; }
# The render TID is the hottest game-named SOTTR.exe TID over a one-second menu interval.
# Explicit override is preferred when TID is already identified from the live task sampler.
if [ "$render" = auto ]; then
  baseline="$out/cpu-baseline.tsv"; : > "$baseline"
  for d in /proc/"$game"/task/*; do
    [ -f "$d/stat" ] || continue
    [ "$(cat "$d/comm" 2>/dev/null)" = SOTTR.exe ] || continue
    stat=$(cat "$d/stat" 2>/dev/null) || continue
    rest=${stat##*) }; set -- $rest
    # $1 is state=stat field 3; $12/$13 are utime/stime (fields 14/15).
    echo "${d##*/} $(( ${12} + ${13} ))" >> "$baseline"
  done
  sleep 1
  best=-1; best_tid=
  while read -r tid ticks; do
    [ -f "/proc/$game/task/$tid/stat" ] || continue
    stat=$(cat "/proc/$game/task/$tid/stat" 2>/dev/null) || continue
    rest=${stat##*) }; set -- $rest
    delta=$(( ${12} + ${13} - ticks ))
    if [ "$delta" -gt "$best" ]; then best=$delta; best_tid=$tid; fi
  done < "$baseline"
  render=${best_tid:?no SOTTR.exe render TID found}
fi
queues=()
for d in /proc/"$game"/task/*; do
  [ -f "$d/comm" ] || continue
  if [ "$(cat "$d/comm" 2>/dev/null)" = vkd3d_queue ]; then queues+=("${d##*/}"); fi
done
tids=("$render" "${queues[@]}")
for tid in "${tids[@]}"; do [ -d "/proc/$game/task/$tid" ] || { echo "TID $tid vanished" >&2; exit 1; }; done
if [ "$dynamic" -eq 1 ]; then
  printf 'game=%s\nrender=dynamic\nqueues=dynamic\n' "$game" > "$out/identity.txt"
else
  printf 'game=%s\nrender=%s\nqueues=%s\n' "$game" "$render" "${queues[*]}" > "$out/identity.txt"
fi
for tid in "${tids[@]}"; do printf '%s\t%s\n' "$tid" "$(cat "/proc/$game/task/$tid/comm")" >> "$out/tids.tsv"; done
printf '%s\n' "$(date -u '+%Y-%m-%dT%H:%M:%S.%NZ')" > "$out/start.utc"
instance=; reader=; sleeper=
trace_started=0
cleanup() {
  [ -n "$instance" ] || return 0
  trap '' INT TERM
  echo 0 > "$instance/tracing_on" || :
  if [ -n "$sleeper" ]; then kill "$sleeper" 2>/dev/null || :; wait "$sleeper" 2>/dev/null || :; fi
  if [ -n "$reader" ]; then kill "$reader" 2>/dev/null || :; wait "$reader" 2>/dev/null || :; fi
  if (( trace_started )); then
    date -u '+%Y-%m-%dT%H:%M:%S.%NZ' > "$out/trace-end.utc" || :
    cat "$instance/per_cpu/cpu0/stats" > "$out/trace-cpu0-stats.txt" 2>/dev/null || :
  fi
  rmdir -- "$instance"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
# Never reconfigure or clear the system-wide tracer, even for the idle check.
instance=$(mktemp -d -- "$trace/instances/inneros-sottr.XXXXXXXX") ||
  { echo 'Could not create a private tracefs instance; refusing to use the global tracer' >&2; exit 1; }
trace=$instance
[ -r "$trace/trace_clock" ] && cat "$trace/trace_clock" > "$out/clocks.available" || true
# Bounded kernel buffer; streaming trace_pipe keeps consumed data on disk.
echo 0 > "$trace/tracing_on"
echo 4096 > "$trace/buffer_size_kb"
if grep -qw mono "$trace/trace_clock"; then echo mono > "$trace/trace_clock"; fi
if [ "$dynamic" -eq 1 ]; then
  # Event fields are target task names; these filters also include TIDs born
  # after this script starts. The analyzer discovers their numeric TIDs later.
  switch_filter='prev_comm == "SOTTR.exe" || next_comm == "SOTTR.exe" || prev_comm == "vkd3d_queue" || next_comm == "vkd3d_queue"'
  wake_filter='comm == "SOTTR.exe" || comm == "vkd3d_queue"'
  echo 'dynamic=comm:SOTTR.exe,vkd3d_queue' > "$out/dynamic-filter.txt"
else
  switch_filter=; wake_filter=
  for tid in "${tids[@]}"; do
    [ -z "$switch_filter" ] || switch_filter+=' || '
    switch_filter+="prev_pid == $tid || next_pid == $tid"
    [ -z "$wake_filter" ] || wake_filter+=' || '
    wake_filter+="pid == $tid"
  done
fi
for ev in sched/sched_switch sched/sched_wakeup; do
  [ -e "$trace/events/$ev/enable" ] || { echo "Missing tracepoint $ev" >&2; exit 1; }
  if [[ "$ev" = sched/sched_switch ]]; then filter=$switch_filter; else filter=$wake_filter; fi
  echo "$filter" > "$trace/events/$ev/filter" || { echo "Cannot filter $ev" >&2; exit 1; }
  echo 1 > "$trace/events/$ev/enable"
done
cat "$trace/trace_pipe" > "$out/trace.txt" & reader=$!
echo 1 > "$trace/tracing_on"
for control in tracing_on events/sched/sched_switch/enable events/sched/sched_wakeup/enable; do
  [[ $(< "$trace/$control") == 1 ]] || { echo "Trace control $control did not enable" >&2; exit 1; }
done
trace_started=1
printf '%s\n' "$(date -u '+%Y-%m-%dT%H:%M:%S.%NZ')" > "$out/trace-start.utc"
sleep "$seconds" & sleeper=$!
wait "$sleeper"
sleeper=
echo "Trace captured for TIDs ${tids[*]}: $out/trace.txt"
