#!/bin/bash
# heaven.sh heaven [OUTDIR]   Unigine Heaven 4.0 (Linux build, OpenGL) built-in benchmark on software GL, run as the user `gfx` natively and on LKL (same image).
# Expects Unigine_Heaven-4.0 under /home/gfx (the official Unigine_Heaven-4.0.run, extracted with `--target /home/gfx/Unigine_Heaven-4.0 --noexec`).
# Tunables (via /tmp/gfx-env): HEAVEN_RUNS (3), HEAVEN_QUALITY (QUALITY_MEDIUM), HEAVEN_TESS (TESSELLATION_DISABLED), HEAVEN_W/H (1280/720), HEAVEN_SHOTS (seconds after the
# benchmark starts at which a screenshot is taken, "30 90 150 210"), HEAVEN_LOAD_DEADLINE (900 s), HEAVEN_RUN_DEADLINE (1500 s).
# HEAVEN_DENSE=N: also a half-size screenshot every N seconds into runN/dense/ (frame-level comparison by best match, heaven-diff.py --dense).
# Every run: fresh Xvfb, fresh heaven process; the benchmark is started by F9 once heaven.world is loaded; the engine prints "Benchmark results: Time/Frames/FPS/Min FPS/Max FPS/Score"
# on stdout (its frame time is clamped to 1 s, so below 1 fps FPS saturates near 1.05: `wall_fps` = Frames / wall seconds of the benchmark is the throughput that does not saturate; `cpu_s` = CPU seconds (utime+stime, all threads) the engine used by then (incl. loading) and `frames_per_cpu_s` is independent of host contention).  OUT/heaven/runN/{heaven.out,result.txt,shot-T.png,end.png}; OUT/heaven/summary.txt has one line per run; the last line of OUT/heaven/result.txt is `heaven: ok` or `heaven: FAIL ...`.
set -u
[ -f /tmp/gfx-env ] && . /tmp/gfx-env
export PATH=$PATH:/usr/games
OUT=${2:-/tmp/gfx-out}
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/tmp/xdg-$(id -u)}
mkdir -p -m700 "$XDG_RUNTIME_DIR"
export LIBGL_ALWAYS_SOFTWARE=1 MESA_GLTHREAD=false NO_AT_BRIDGE=1
PIDS=()
cleanup() { for p in "${PIDS[@]}"; do kill -- -"$p" 2>/dev/null; kill "$p" 2>/dev/null; done; PIDS=(); }
trap cleanup EXIT
until_ok() { local end=$((SECONDS + $1)); shift; while ! "$@" >/dev/null 2>&1; do [ $SECONDS -ge $end ] && return 1; sleep 0.5; done; return 0; }

HV=/home/gfx/Unigine_Heaven-4.0
D=$OUT/heaven; mkdir -p "$D"; : > "$D/result.txt"; : > "$D/summary.txt"
W=${HEAVEN_W:-1280}; H=${HEAVEN_H:-720}
fail=0
for run in $(seq 1 "${HEAVEN_RUNS:-3}"); do
  R=$D/run$run; mkdir -p "$R"
  cleanup
  setsid Xvfb :95 -screen 0 "${W}x${H}x24" +extension GLX +extension RANDR +extension RENDER +extension MIT-SHM -noreset -ac >"$R/xvfb.log" 2>&1 &
  PIDS+=($!); export DISPLAY=:95
  until_ok 30 xdpyinfo || { echo "run$run: FAIL Xvfb did not come up" | tee -a "$D/result.txt"; fail=1; continue; }
  glxinfo -B > "$R/glxinfo.txt" 2>&1
  ( cd "$HV/bin" && export LD_LIBRARY_PATH=./x64:${LD_LIBRARY_PATH:-} &&
    exec setsid stdbuf -oL -eL ./heaven_x64 -project_name Heaven -data_path ../ -engine_config ../data/heaven_4.0.cfg -system_script heaven/unigine.cpp -sound_app null \
      -video_app opengl -video_multisample 0 -video_fullscreen 0 -video_mode -1 -video_width "$W" -video_height "$H" \
      -extern_define "RELEASE,${HEAVEN_QUALITY:-QUALITY_MEDIUM},${HEAVEN_TESS:-TESSELLATION_DISABLED}" ) >"$R/heaven.out" 2>&1 &
  HP=$!; PIDS+=($HP)
  t0=$SECONDS
  until_ok "${HEAVEN_LOAD_DEADLINE:-900}" grep -q 'heaven/heaven.world' "$R/heaven.out" || { echo "run$run: FAIL world never loaded (see run$run/heaven.out)" | tee -a "$D/result.txt"; fail=1; continue; }
  load_s=$((SECONDS - t0))
  sleep 3
  xdotool key F9; tb=$SECONDS
  cat "/proc/$HP/stat" > "$R/stat-start.txt" 2>&1; cat /proc/stat | head -1 > "$R/cpu-start.txt"
  until_ok 60 grep -q 'Benchmark running' "$R/heaven.out" || { echo "run$run: FAIL F9 did not start the benchmark" | tee -a "$D/result.txt"; fail=1; continue; }
  shots=(${HEAVEN_SHOTS:-30 90 150 210})
  end=$((SECONDS + ${HEAVEN_RUN_DEADLINE:-1500})); si=0; dn=1; done_ok=0
  while [ $SECONDS -lt $end ]; do
    if grep -q '^Score:' "$R/heaven.out"; then done_ok=1; break; fi
    kill -0 "$HP" 2>/dev/null || break
    if [ -n "${HEAVEN_DENSE:-}" ] && [ $((SECONDS - tb)) -ge $((dn * HEAVEN_DENSE)) ]; then mkdir -p "$R/dense"; import -display "$DISPLAY" -window root -resize 50% "$R/dense/t$(printf %04d $((SECONDS - tb))).png" 2>>"$R/shot.log"; dn=$((dn + 1)); fi
    if [ $si -lt ${#shots[@]} ] && [ $((SECONDS - tb)) -ge "${shots[$si]}" ]; then import -display "$DISPLAY" -window root "$R/shot-${shots[$si]}.png" 2>>"$R/shot.log"; si=$((si + 1)); fi
    sleep 0.5
  done
  bench_s=$((SECONDS - tb))
  import -display "$DISPLAY" -window root "$R/end.png" 2>>"$R/shot.log"
  # cost profile of the engine process (all threads): CPU times, context switches, page faults; the benchmark-start counters are subtracted by the reader (heaven-diff.py prints both)
  { echo "pid=$HP"; for t in /proc/$HP/task/*; do echo "tid=${t##*/} $(cat $t/stat | cut -d' ' -f2,14-17,10,12 ) $(grep -E '^(voluntary|nonvoluntary)_ctxt' $t/status | tr '\n' ' ')"; done; grep -E 'ctxt|VmHWM|Threads' /proc/$HP/status; cat /proc/loadavg; } > "$R/proc.txt" 2>&1
  cat /proc/stat | head -1 > "$R/cpu-end.txt"; cat "/proc/$HP/stat" > "$R/stat-end.txt" 2>&1
  cpu_s=$(cat /proc/$HP/task/*/stat 2>/dev/null | awk '{u+=$14; s+=$15} END{printf "%.1f", (u+s)/100}')
  alive=$(kill -0 "$HP" 2>/dev/null && echo yes || echo no)
  if [ $done_ok = 1 ]; then
    f() { sed -n "s/^$1:[[:space:]]*//p" "$R/heaven.out" | tail -1; }
    echo "run$run load_s=$load_s bench_s=$bench_s time=$(f Time) frames=$(f Frames) fps=$(f FPS) min_fps=$(f 'Min FPS') max_fps=$(f 'Max FPS') score=$(f Score) cpu_s=$cpu_s frames_per_cpu_s=$(awk -v n="$(f Frames)" -v c="$cpu_s" 'BEGIN{printf "%.4f", c>0 ? n/c : 0}') wall_fps=$(awk -v n="$(f Frames)" -v s="$bench_s" 'BEGIN{printf "%.3f", n/s}')" | tee -a "$D/summary.txt" | tee -a "$D/result.txt"
  else
    echo "run$run: FAIL no benchmark result (alive=$alive bench_s=$bench_s)" | tee -a "$D/result.txt"; fail=1
  fi
  ps -eo pid,ppid,etimes,stat,rss,comm --sort=start_time > "$R/ps.txt"
  grep -qiE "segmentation|abort|core dumped|GL error|Error:" "$R/heaven.out" && { echo "run$run: engine log has errors (run$run/heaven.out)" >> "$D/result.txt"; }
done
[ $fail = 0 ] && echo "heaven: ok" | tee -a "$D/result.txt" || echo "heaven: FAIL (see lines above)" | tee -a "$D/result.txt"
exit $fail
