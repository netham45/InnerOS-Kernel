#!/bin/bash
# workloads.sh NAME[,NAME...] [OUTDIR]   (NAME: plasma-x11 | kde-apps | chrome | bwrap | mpv | stk | flatpak | vkcube | glxgears | glmark2 | plasma-wayland | all | loop-plasma (5 Plasma sessions back to back) | concurrent (plasma-x11, vkcube, glxgears, glmark2 at the same time, four Xvfb servers))
# Graphics stress workloads, identical natively (chroot into the same image in the Linux control VM) and on LKL (the image is the guest's root).  Run as the user `gfx`
# (`runuser -u gfx -- workloads.sh ...`, as root inside the guest).  Every workload writes OUTDIR/NAME/{*.log,*.png,result.txt}; the last line of result.txt is
# `NAME: ok` or `NAME: FAIL <reason>`, and the exit status is 0 only for ok.  Every wait polls its condition with a deadline (bounded 0.5 s polls, no fixed delays).
set -u
[ -f /tmp/gfx-env ] && . /tmp/gfx-env      # tunables (SETTLE, STK_SECONDS, VK_FRAMES, GLMARK_ARGS ...) pushed by the runner from $GFX_ENV
export PATH=$PATH:/usr/games
OUT=${2:-/tmp/gfx-out}
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/tmp/xdg-$(id -u)}
mkdir -p -m700 "$XDG_RUNTIME_DIR"
export LIBGL_ALWAYS_SOFTWARE=1 MESA_GLTHREAD=false NO_AT_BRIDGE=1
PIDS=()
cleanup() { for p in "${PIDS[@]}"; do kill -- -"$p" 2>/dev/null; kill "$p" 2>/dev/null; done; PIDS=(); }      # session leaders are started with setsid: kill their whole process group
trap cleanup EXIT

# until DEADLINE_S COMMAND...: poll COMMAND every 0.5 s (a bounded wait, not a fixed delay).
until_ok() { local end=$((SECONDS + $1)); shift; while ! "$@" >/dev/null 2>&1; do [ $SECONDS -ge $end ] && return 1; sleep 0.5; done; return 0; }
finish() { local name=$1; shift; if [ "$#" -eq 0 ]; then echo "$name: ok" | tee -a "$D/result.txt"; return 0; fi; echo "$name: FAIL $*" | tee -a "$D/result.txt"; return 1; }
start_x() {  # start_x DISPLAY_NUMBER WIDTHxHEIGHT
  setsid Xvfb ":$1" -screen 0 "${2}x24" +extension GLX +extension RANDR +extension RENDER +extension MIT-SHM -noreset -ac >"$D/xvfb.log" 2>&1 &
  PIDS+=($!); export DISPLAY=":$1"
  until_ok 30 xdpyinfo
}
shot() { import -display "$DISPLAY" -window root "$1" 2>>"$D/shot.log" && [ -s "$1" ]; }
has_window() { xwininfo -root -tree | grep -Eq '^ +[1-9][0-9]* childr?e?n?:?'; }   # vkcube's window has no WM_NAME (no window manager): look for any child of the root
colors() { identify -format %k "$1" 2>/dev/null; }

w_plasma_x11() {
  D=$OUT/plasma-x11; mkdir -p "$D"; : > "$D/result.txt"
  start_x 90 1280x800 || { finish plasma-x11 "Xvfb did not come up"; return; }
  ( export KDE_FULL_SESSION=true XDG_CURRENT_DESKTOP=KDE XDG_SESSION_TYPE=x11 XDG_SESSION_DESKTOP=KDE
    exec setsid dbus-run-session -- startplasma-x11 ) >"$D/session.log" 2>&1 &
  PIDS+=($!)
  until_ok 240 pgrep -u "$(id -u)" -x plasmashell || { ps -eo pid,ppid,etimes,stat,comm > "$D/ps.txt"; finish plasma-x11 "plasmashell never started"; return; }
  until_ok 60 pgrep -u "$(id -u)" -x kwin_x11 || { ps -eo pid,ppid,etimes,stat,comm > "$D/ps.txt"; finish plasma-x11 "kwin_x11 never started"; return; }
  local p1 k1; p1=$(pgrep -u "$(id -u)" -x plasmashell | head -1); k1=$(pgrep -u "$(id -u)" -x kwin_x11 | head -1)
  # a usable desktop: the shell survives a settling period without being restarted (no crash loop) and nothing crashed (drkonqi is only started by a crash)
  local end=$((SECONDS + ${SETTLE:-45})); while [ $SECONDS -lt $end ]; do pgrep -x drkonqi >/dev/null && break; sleep 1; done
  local p2 k2; p2=$(pgrep -u "$(id -u)" -x plasmashell | head -1); k2=$(pgrep -u "$(id -u)" -x kwin_x11 | head -1)
  ps -eo pid,ppid,etimes,stat,rss,comm --sort=start_time > "$D/ps.txt"
  shot "$D/desktop.png"; local n; n=$(colors "$D/desktop.png"); echo "screenshot colors: ${n:-0}" >> "$D/result.txt"
  pgrep -x drkonqi >/dev/null && { finish plasma-x11 "a process crashed (drkonqi ran)"; return; }
  [ -n "$p2" ] && [ "$p1" = "$p2" ] && [ -n "$k2" ] && [ "$k1" = "$k2" ] || { finish plasma-x11 "plasmashell/kwin restarted or died ($p1->$p2, $k1->$k2)"; return; }
  [ "${n:-0}" -ge 200 ] || { finish plasma-x11 "desktop screenshot is blank (colors ${n:-0})"; return; }
  finish plasma-x11
}

w_vkcube() {
  D=$OUT/vkcube; mkdir -p "$D"; : > "$D/result.txt"
  start_x 91 800x600 || { finish vkcube "Xvfb did not come up"; return; }
  vulkaninfo --summary > "$D/vulkaninfo-summary.txt" 2>&1
  grep -qi llvmpipe "$D/vulkaninfo-summary.txt" || { finish vkcube "vulkaninfo --summary does not list llvmpipe"; return; }
  # 1) a long run for the screenshot: the cube must be on screen (window found by polling), then it is stopped
  vkcube --c 1000000 --present_mode 0 --suppress_popups --width 400 --height 400 >"$D/vkcube-shot.log" 2>&1 &
  local pid=$!; PIDS+=($pid)
  until_ok 90 has_window || { finish vkcube "vkcube window never appeared (vkcube-shot.log)"; return; }
  sleep 2; shot "$D/cube.png"; local n; n=$(colors "$D/cube.png"); echo "screenshot colors: ${n:-0}" >> "$D/result.txt"
  kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
  # 2) the frame-count proof: 2000 frames, exit status 0
  local t0=$SECONDS
  vkcube --c ${VK_FRAMES:-2000} --present_mode 0 --suppress_popups --width 400 --height 400 >"$D/vkcube.log" 2>&1; local rc=$?
  echo "vkcube rc=$rc seconds=$((SECONDS - t0)) frames_requested=${VK_FRAMES:-2000}" >> "$D/result.txt"
  [ "$rc" -eq 0 ] || { finish vkcube "vkcube exited $rc"; return; }
  grep -qi "error\|fail" "$D/vkcube.log" && { finish vkcube "errors in vkcube.log"; return; }
  [ "${n:-0}" -ge 50 ] || { finish vkcube "cube screenshot is blank (colors ${n:-0})"; return; }
  finish vkcube
}

w_glxgears() {
  D=$OUT/glxgears; mkdir -p "$D"; : > "$D/result.txt"
  start_x 92 600x400 || { finish glxgears "Xvfb did not come up"; return; }
  glxinfo -B > "$D/glxinfo.txt" 2>&1; grep -qi llvmpipe "$D/glxinfo.txt" || { finish glxgears "GL renderer is not llvmpipe"; return; }
  timeout 12 glxgears > "$D/glxgears.log" 2>&1; local rc=$?
  [ "$rc" -eq 124 ] || { finish glxgears "glxgears exited $rc (expected to run until the timeout)"; return; }
  [ "$(grep -c 'frames in' "$D/glxgears.log")" -ge 1 ] || { finish glxgears "no fps line"; return; }
  finish glxgears
}

w_glmark2() {
  D=$OUT/glmark2; mkdir -p "$D"; : > "$D/result.txt"
  start_x 93 600x400 || { finish glmark2 "Xvfb did not come up"; return; }
  timeout ${GLMARK_TIMEOUT:-180} glmark2 ${GLMARK_ARGS:--s 400x300 -b build:duration=2.0 -b texture:duration=2.0 -b shading:duration=2.0} > "$D/glmark2.log" 2>&1; local rc=$?
  [ "$rc" -eq 0 ] || { finish glmark2 "glmark2 exited $rc"; return; }
  grep -q "glmark2 Score" "$D/glmark2.log" || { finish glmark2 "no score"; return; }
  finish glmark2
}

# Bonus: a Plasma Wayland session on kwin_wayland's virtual output.
w_plasma_wayland() {
  D=$OUT/plasma-wayland; mkdir -p "$D"; : > "$D/result.txt"
  # one session bus whose address the screenshot tool shares with the session (dbus-run-session would hide it)
  export DBUS_SESSION_BUS_ADDRESS="unix:path=$XDG_RUNTIME_DIR/bus-$$"
  setsid dbus-daemon --session --address="$DBUS_SESSION_BUS_ADDRESS" --nofork --nopidfile >"$D/dbus.log" 2>&1 &
  PIDS+=($!)
  until_ok 30 test -S "${DBUS_SESSION_BUS_ADDRESS#unix:path=}" || { finish plasma-wayland "no session bus"; return; }
  ( export XDG_CURRENT_DESKTOP=KDE XDG_SESSION_TYPE=wayland KDE_FULL_SESSION=true
    exec setsid kwin_wayland --virtual --width 1280 --height 800 --socket wayland-0 --no-lockscreen --exit-with-session plasmashell ) >"$D/session.log" 2>&1 &
  PIDS+=($!)
  until_ok 120 test -S "$XDG_RUNTIME_DIR/wayland-0" || { finish plasma-wayland "no wayland socket"; return; }
  until_ok 240 pgrep -u "$(id -u)" -x plasmashell || { finish plasma-wayland "plasmashell never started"; return; }
  local p1 k1; p1=$(pgrep -u "$(id -u)" -x plasmashell | head -1); k1=$(pgrep -u "$(id -u)" -x kwin_wayland | head -1)
  local end=$((SECONDS + ${SETTLE:-45})); while [ $SECONDS -lt $end ]; do pgrep -x drkonqi >/dev/null && break; sleep 1; done
  ps -eo pid,ppid,etimes,stat,rss,comm --sort=start_time > "$D/ps.txt"
  # best-effort screenshot only: the virtual output's plasma desktop is black natively too (even with the screenshot tool working), so it is not a pass criterion
  QT_QPA_PLATFORM=wayland WAYLAND_DISPLAY=wayland-0 timeout 60 spectacle -b -n -f -o "$D/desktop.png" >"$D/spectacle.log" 2>&1
  pgrep -x drkonqi >/dev/null && { finish plasma-wayland "a process crashed (drkonqi ran)"; return; }
  [ -n "$p1" ] && [ "$(pgrep -u "$(id -u)" -x plasmashell | head -1)" = "$p1" ] || { finish plasma-wayland "plasmashell restarted or died"; return; }
  [ -n "$k1" ] && [ "$(pgrep -u "$(id -u)" -x kwin_wayland | head -1)" = "$k1" ] || { finish plasma-wayland "kwin_wayland restarted or died"; return; }
  finish plasma-wayland
}

# --- stage 2 workloads -------------------------------------------------------------------------------------------------------------------------------------
w_chrome() {   # Google Chrome WITH its sandbox (no --no-sandbox): GPU process on SwiftShader/llvmpipe, a WebGL page, renderer IPC; seccomp filters on the children
  D=$OUT/chrome; mkdir -p "$D"; : > "$D/result.txt"
  start_x 94 1024x768 || { finish chrome "Xvfb did not come up"; return; }
  cp /tmp/gfx-webgl.html "$D/webgl.html"
  google-chrome-stable --user-data-dir="$D/profile" --no-first-run --no-default-browser-check --disable-dev-shm-usage --use-gl=angle --use-angle=swiftshader --enable-unsafe-swiftshader \
    --window-size=800,600 --enable-logging=stderr --v=0 "file://$D/webgl.html" >"$D/chrome.log" 2>&1 &
  local cp=$!; PIDS+=($cp)
  until_ok 120 sh -c "xdotool search --name '^WEBGL_(OK|FAIL)' >/dev/null" || { finish chrome "WebGL page never reported (no WEBGL_ title)"; return; }
  local title; title=$(xdotool search --name '^WEBGL_(OK|FAIL)' | head -1 | xargs -I{} xdotool getwindowname {})
  echo "page title: $title" >> "$D/result.txt"
  { for p in $(pgrep -u "$(id -u)" -f 'chrome'); do printf '%s %s Seccomp=%s NoNewPrivs=%s\n' "$p" "$(tr '\0' ' ' < /proc/$p/cmdline | cut -c1-140)" "$(awk '/^Seccomp:/{print $2}' /proc/$p/status)" "$(awk '/^NoNewPrivs:/{print $2}' /proc/$p/status)"; done; } > "$D/procs.txt"
  shot "$D/chrome.png"
  grep -q -- '--no-sandbox' "$D/procs.txt" && { finish chrome "sandbox disabled (--no-sandbox in a process)"; return; }
  case $title in WEBGL_OK*) ;; *) finish chrome "WebGL failed: $title"; return;; esac
  grep -E -- '--type=(renderer|gpu-process)' "$D/procs.txt" | grep -qE 'Seccomp=2' || { finish chrome "no sandboxed child with a seccomp filter (see procs.txt)"; return; }
  grep -E -- '--type=gpu-process' "$D/procs.txt" | grep -q . || { finish chrome "no GPU process"; return; }
  finish chrome
}

w_bwrap() {   # bubblewrap: user/pid/ipc/uts namespaces, a GL client inside through the X socket, nested bwrap
  D=$OUT/bwrap; mkdir -p "$D"; : > "$D/result.txt"
  start_x 95 600x400 || { finish bwrap "Xvfb did not come up"; return; }
  bwrap --unshare-all --share-net --ro-bind / / --dev /dev --proc /proc --tmpfs /tmp --bind /tmp/.X11-unix /tmp/.X11-unix --setenv DISPLAY "$DISPLAY" --die-with-parent \
    sh -c 'echo pid=$$; id -u; readlink /proc/self/ns/user /proc/self/ns/pid /proc/self/ns/ipc /proc/self/ns/uts; timeout 6 glxgears >/tmp/gl.log 2>&1; echo glxgears_rc=$?; grep -c "frames in" /tmp/gl.log' > "$D/inside.txt" 2>&1
  echo "bwrap rc=$?" >> "$D/result.txt"
  grep -Eq '^pid=[1-3]$' "$D/inside.txt" || { finish bwrap "not in a fresh pid namespace (inside.txt)"; return; }
  grep -q 'glxgears_rc=124' "$D/inside.txt" || { finish bwrap "GL client in the sandbox did not run (inside.txt)"; return; }
  bwrap --unshare-user --unshare-pid --ro-bind / / --proc /proc --dev /dev sh -c 'bwrap --unshare-pid --ro-bind / / --proc /proc --dev /dev echo nested_ok' > "$D/nested.txt" 2>&1
  grep -q nested_ok "$D/nested.txt" || { finish bwrap "nested bwrap failed: $(head -c 200 "$D/nested.txt")"; return; }
  finish bwrap
}

w_mpv() {   # software video decode (H.264 made by mpv's own encoder), audio to the null sink, X11 output
  D=$OUT/mpv; mkdir -p "$D"; : > "$D/result.txt"
  start_x 96 1280x720 || { finish mpv "Xvfb did not come up"; return; }
  mpv --no-config --really-quiet 'av://lavfi:testsrc2=size=1280x720:rate=30' --length=20 --ovc=libx264 --ovcopts=preset=veryfast,crf=28 --o="$D/t.mp4" >"$D/encode.log" 2>&1
  [ -s "$D/t.mp4" ] || { finish mpv "encoding the test video failed (encode.log)"; return; }
  mpv --no-config --hwdec=no --vo=x11 --ao=null --no-audio-display --msg-level=all=info --fs "$D/t.mp4" >"$D/play.log" 2>&1; local rc=$?
  echo "mpv rc=$rc" >> "$D/result.txt"; grep -a -E "Dropped|dropped" "$D/play.log" | tail -2 >> "$D/result.txt"
  [ "$rc" -eq 0 ] || { finish mpv "mpv exited $rc (play.log)"; return; }
  grep -aqi "h264" "$D/play.log" || { finish mpv "no h264 line in play.log"; return; }
  finish mpv
}

w_stk() {   # SuperTuxKart demo on llvmpipe (GL), STK_SECONDS (default 300)
  D=$OUT/stk; mkdir -p "$D"; : > "$D/result.txt"
  start_x 97 800x600 || { finish stk "Xvfb did not come up"; return; }
  local secs=${STK_SECONDS:-300}
  timeout $((secs + 120)) supertuxkart --no-start-screen --screensize=800x600 --demo-mode=$secs --log=1 >"$D/stk.log" 2>&1 &
  local sp=$!; PIDS+=($sp)
  until_ok 240 sh -c "xwininfo -root -tree | grep -q SuperTuxKart" || { finish stk "no SuperTuxKart window (stk.log)"; return; }
  sleep 20; shot "$D/stk-1.png"; local n; n=$(colors "$D/stk-1.png"); echo "screenshot colors: ${n:-0}" >> "$D/result.txt"
  wait "$sp"; local rc=$?
  echo "stk rc=$rc" >> "$D/result.txt"
  { [ "$rc" -eq 0 ] || [ "$rc" -eq 124 ]; } || { finish stk "supertuxkart exited $rc (stk.log)"; return; }
  [ "${n:-0}" -ge 500 ] || { finish stk "screenshot is blank (colors ${n:-0})"; return; }
  finish stk
}

w_flatpak() {   # Flatpak (bubblewrap + the app seccomp filter + OSTree checkout under /usr): the runtime org.freedesktop.Platform//23.08 was installed into the image (user installation)
  D=$OUT/flatpak; mkdir -p "$D"; : > "$D/result.txt"
  export HOME=/home/gfx
  flatpak --user list > "$D/list.txt" 2>&1
  grep -q org.freedesktop.Platform "$D/list.txt" || { finish flatpak "runtime not installed in the image (list.txt)"; return; }
  timeout 120 dbus-run-session -- flatpak run --user --command=sh org.freedesktop.Platform//23.08 -c '
    echo pid=$$; id -u; readlink /proc/self/ns/pid /proc/self/ns/mnt /proc/self/ns/user
    grep -E "^(Seccomp|NoNewPrivs):" /proc/self/status
    touch /usr/x 2>&1 | head -1; echo usr_ro_rc=$?
    ls /usr/lib/x86_64-linux-gnu/GL >/dev/null 2>&1 && echo gl_ext_present
    for i in 1 2 3 4 5; do echo loop$i > /tmp/l$i; done; cat /tmp/l5
    echo flatpak_inside_done' > "$D/inside.txt" 2>&1
  echo "flatpak rc=$?" >> "$D/result.txt"
  grep -q flatpak_inside_done "$D/inside.txt" || { finish flatpak "the sandbox command did not run (inside.txt)"; return; }
  grep -q '^Seccomp:.2' "$D/inside.txt" || { finish flatpak "no seccomp filter inside the sandbox (inside.txt)"; return; }
  grep -Eq '^pid=[0-9]+$' "$D/inside.txt" || { finish flatpak "no pid line"; return; }
  finish flatpak
}

w_kde_apps() {   # Plasma X11 session with Konsole (shell loop), Dolphin (20000 files), Kate (a file), System Settings, driven with xdotool
  D=$OUT/kde-apps; mkdir -p "$D"; : > "$D/result.txt"
  start_x 90 1280x800 || { finish kde-apps "Xvfb did not come up"; return; }
  rm -rf /tmp/bigdir /tmp/konsole-loop.txt; mkdir -p /tmp/bigdir
  ( cd /tmp/bigdir && seq 1 20000 | xargs -P4 -n500 sh -c 'for i in "$@"; do : > f$i.txt; done' _ )
  echo hello kate > /tmp/kate-file.txt
  ( export KDE_FULL_SESSION=true XDG_CURRENT_DESKTOP=KDE XDG_SESSION_TYPE=x11 XDG_SESSION_DESKTOP=KDE
    exec setsid dbus-run-session -- bash -c '
      startplasma-x11 &
      for i in $(seq 1 240); do pgrep -x plasmashell >/dev/null && break; sleep 1; done; sleep 15
      konsole -e bash -c "i=0; while true; do i=\$((i+1)); echo tick\$i > /tmp/konsole-loop.txt; ls /tmp >/dev/null; sleep 1; done" &
      dolphin /tmp/bigdir &
      kate /tmp/kate-file.txt &
      systemsettings &
      wait' ) >"$D/session.log" 2>&1 &
  PIDS+=($!)
  until_ok 400 sh -c 'pgrep -x konsole && pgrep -x dolphin && pgrep -x kate && pgrep -x systemsettings' || { ps -eo pid,etimes,stat,rss,comm > "$D/ps.txt"; finish kde-apps "an app did not start (see ps.txt)"; return; }
  local end=$((SECONDS + ${SETTLE:-90}))
  while [ $SECONDS -lt $end ]; do
    xdotool search --class konsole | head -1 | xargs -r -I{} xdotool key --window {} Return
    xdotool search --class dolphin | head -1 | xargs -r -I{} xdotool key --window {} ctrl+a
    xdotool search --class kate | head -1 | xargs -r -I{} xdotool key --window {} ctrl+End
    pgrep -x drkonqi >/dev/null && break; sleep 2
  done
  ps -eo pid,ppid,etimes,stat,rss,comm --sort=start_time > "$D/ps.txt"; shot "$D/apps.png"
  local n; n=$(colors "$D/apps.png"); echo "screenshot colors: ${n:-0}" >> "$D/result.txt"
  pgrep -x drkonqi >/dev/null && { finish kde-apps "an app crashed (drkonqi ran)"; return; }
  local t1 t2; t1=$(cat /tmp/konsole-loop.txt 2>/dev/null); sleep 3; t2=$(cat /tmp/konsole-loop.txt 2>/dev/null)
  [ -n "$t1" ] && [ "$t1" != "$t2" ] || { finish kde-apps "the Konsole shell loop is not running ($t1 / $t2)"; return; }
  for a in konsole dolphin kate systemsettings plasmashell; do pgrep -u "$(id -u)" -x $a >/dev/null || { finish kde-apps "$a died"; return; }; done
  finish kde-apps
}

rc=0
list=$1; [ "$list" = all ] && list=vkcube,glxgears,glmark2,plasma-x11
if [ "$list" = loop-plasma ]; then
  for i in 1 2 3 4 5; do OUT=$2/loop$i; "$0" plasma-x11 "$OUT" || rc=1; done; exit $rc
fi
if [ "$list" = soak ]; then      # ~10 minutes: Plasma idles/animates while vkcube renders 200000 frames and the FULL glmark2 suite runs
  SETTLE=600 "$0" plasma-x11 "$OUT/plasma-x11" & p1=$!; VK_FRAMES=200000 "$0" vkcube "$OUT/vkcube" & p2=$!
  GLMARK_ARGS='-s 640x480' GLMARK_TIMEOUT=900 "$0" glmark2 "$OUT/glmark2" & p3=$!
  for p in $p1 $p2 $p3; do wait "$p" || rc=1; done; exit $rc
fi
if [ "$list" = concurrent ]; then
  pids=(); for w in plasma-x11 vkcube glxgears glmark2; do "$0" $w "$OUT/$w" & pids+=($!); done
  for p in "${pids[@]}"; do wait "$p" || rc=1; done; exit $rc
fi
for w in ${list//,/ }; do
  cleanup
  case $w in
    plasma-x11) w_plasma_x11 ;; vkcube) w_vkcube ;; glxgears) w_glxgears ;; glmark2) w_glmark2 ;; plasma-wayland) w_plasma_wayland ;; chrome) w_chrome ;; bwrap) w_bwrap ;; mpv) w_mpv ;; stk) w_stk ;; kde-apps) w_kde_apps ;; flatpak) w_flatpak ;;
    *) echo "unknown workload $w" >&2; rc=2 ;;
  esac || rc=1
done
exit $rc
