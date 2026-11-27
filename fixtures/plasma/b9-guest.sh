#!/bin/bash
# fixtures/plasma/b9-guest.sh SUBCOMMAND... - B9 guest side (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 5.6), run INSIDE the Ubuntu 24.04 guest as the session user by scripts/core-b9.py
# (XDG_RUNTIME_DIR and DBUS_SESSION_BUS_ADDRESS of the user's session in the environment).  Every subcommand prints "B9_<NAME> key=value ..." lines the gate parses.
#   prep               user configuration the unattended session needs: no screen locker / splash / indexer / wallet prompt
#   nested             the nested KWin's Wayland socket name (the one wayland-* socket in $XDG_RUNTIME_DIR)
#   procs              B9_PROC <name> pids=... for the session's processes (kwin_wayland plasmashell Xwayland krunner konsole dolphin kded5 kglobalaccel5)
#   versions           plasmashell / kwin_wayland versions and the packages that matter
#   kwin-info          KWin's supportInformation (compositing type, renderer strings), first 60 lines + the lines the gate parses
#   crashes            crash lines about plasmashell / kwin in /tmp/session.log, the user journal, the system journal of the user's UID and the kernel log
#   gpu                B9_GPU index=<n> name=<deviceName> of the first Vulkan device whose name contains B9_GPU_FILTER (Venus), as vulkaninfo numbers it (-1: none)
#   vkcube FRAMES LIMIT  vkcube on the nested KWin's socket on the Venus device: B9_VKCUBE rc=... and vkcube's own "Selected GPU" line
#   gl                 es2gears_wayland (then glxgears on Xwayland) for 7 s: B9_GL frames=... renderer=...  (a diagnostic: never gating)
#   clip               wl-copy in the nested session, wl-paste read back: B9_CLIP ok|FAIL (then the same through Klipper, a diagnostic)
#   launch NAME CMD... a fallback: start CMD as a transient user unit (named b9-launch-NAME-*) with the nested session's environment
#   load-start SECONDS vkcube (batches of 600 frames), es2gears_wayland and a pw-play loop as transient user units for SECONDS
#   load-status        counters of the load units: B9_LOAD ...
#   load-stop          stop the load units, print B9_LOAD_RESULT ...
#   mem                memory figures: free -m, the biggest processes, OOM lines of the kernel log
# Environment: B9_DIR (default $HOME/b9), B9_LOAD_DIR (/tmp/b9-load), B9_GPU_FILTER (Venus).
set -u
B9_DIR=${B9_DIR:-$HOME/b9}
RT=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
export XDG_RUNTIME_DIR=$RT
L=${B9_LOAD_DIR:-/tmp/b9-load}
GPU_FILTER=${B9_GPU_FILTER:-Venus}
ME=$(id -u)

nested_display() {
  local f
  for f in "$RT"/wayland-*; do
    case $f in *.lock) continue ;; esac
    if [ -S "$f" ]; then basename "$f"; return 0; fi
  done
  return 1
}

gpu_index() {
  vulkaninfo --summary 2>&1 | awk -v f="$GPU_FILTER" '/^GPU[0-9]+:/ { g = substr($1, 4) + 0 } /deviceName/ && index($0, f) { print g; found = 1; exit } END { if (!found) print -1 }'
}

cube_command() {
  if command -v vkcube-wayland >/dev/null 2>&1; then echo "vkcube-wayland"; else echo "vkcube --wsi wayland"; fi
}

cmd_prep() {
  mkdir -p "$HOME/.config" "$L"
  printf '[Daemon]\nAutolock=false\nLockOnResume=false\nTimeout=0\n' > "$HOME/.config/kscreenlockerrc"
  printf '[KSplash]\nEngine=none\nTheme=None\n' > "$HOME/.config/ksplashrc"
  printf '[Basic Settings]\nIndexing-Enabled=false\n' > "$HOME/.config/baloofilerc"
  printf '[Wallet]\nEnabled=false\n' > "$HOME/.config/kwalletrc"
  echo "B9_PREP ok home=$HOME"
}

cmd_nested() {
  local d
  d=$(nested_display) && echo "B9_NESTED display=$d" && return 0
  echo "B9_NESTED display= (no wayland-* socket in $RT: $(ls "$RT" 2>&1 | tr '\n' ' '))"
  return 1
}

cmd_procs() {
  local n
  for n in kwin_wayland plasmashell Xwayland krunner konsole ptyxis dolphin kded5 kded6 kglobalaccel5 kglobalacceld; do
    echo "B9_PROC $n pids=$(pgrep -u "$ME" -x "$n" | tr '\n' ',')"
  done
}

cmd_versions() {
  local n
  for n in plasmashell kwin_wayland konsole ptyxis dolphin; do
    # Fedora's plasmashell 6.7 segfaults on `--version` under QT_QPA_PLATFORM=offscreen (a probe artefact: the kernel log line would then fail b9-no-crash-lines): its version is the package's
    if [ "$n" = plasmashell ] && command -v rpm >/dev/null 2>&1; then echo "B9_VER $n=$(rpm -q --qf '%{VERSION}' plasma-workspace 2>&1) (rpm)"; continue; fi
    if [ "$n" = plasmashell ] && command -v pacman >/dev/null 2>&1; then echo "B9_VER $n=$(pacman -Q plasma-workspace 2>&1 | head -1) (pacman; SteamOS's plasmashell also segfaults on --version)"; continue; fi
    echo "B9_VER $n=$(QT_QPA_PLATFORM=offscreen timeout 20 "$n" --version 2>&1 | head -1)"
  done
  if command -v dpkg-query >/dev/null 2>&1; then
    dpkg-query -W -f='B9_PKG ${Package}=${Version}\n' plasma-desktop plasma-workspace plasma-workspace-wayland kwin-wayland kwin-common konsole dolphin mesa-vulkan-drivers libgl1-mesa-dri libvulkan1 vulkan-tools wl-clipboard qtwayland5 qt6-wayland pipewire wireplumber 2>&1
  elif command -v rpm >/dev/null 2>&1; then
    rpm -q --qf 'B9_PKG %{NAME}=%{VERSION}-%{RELEASE}\n' plasma-desktop plasma-workspace plasma-workspace-wayland kwin konsole dolphin mesa-vulkan-drivers mesa-dri-drivers vulkan-tools wl-clipboard qt6-qtwayland pipewire wireplumber 2>&1
  elif command -v pacman >/dev/null 2>&1; then
    pacman -Q plasma-desktop plasma-workspace kwin konsole dolphin vulkan-virtio mesa vulkan-tools wl-clipboard qt6-wayland pipewire wireplumber 2>&1 | sed 's/^/B9_PKG /; s/ /=/2'
  fi
}

qdbus_cmd() {
  local q
  for q in /usr/lib/qt5/bin/qdbus /usr/lib/x86_64-linux-gnu/qt5/bin/qdbus /usr/lib/qt6/bin/qdbus /usr/lib/x86_64-linux-gnu/qt6/bin/qdbus /usr/lib64/qt6/bin/qdbus "$(command -v qdbus6 2>/dev/null)" "$(command -v qdbus 2>/dev/null)"; do
    [ -n "$q" ] && [ -x "$q" ] && { echo "$q"; return 0; }
  done
  return 1
}

cmd_kwin_info() {
  local q out
  if q=$(qdbus_cmd); then
    out=$("$q" org.kde.KWin /KWin supportInformation 2>&1)
  else
    out=$(gdbus call --session --dest org.kde.KWin --object-path /KWin --method org.kde.KWin.supportInformation 2>&1 | sed 's/\\n/\n/g')
  fi
  echo "$out" | head -60
  echo "B9_KWIN compositing=$(echo "$out" | sed -n 's/^Compositing Type: *//p' | head -1)"
  echo "B9_KWIN platform=$(echo "$out" | sed -n 's/^Platform: *//p' | head -1)"
  echo "B9_KWIN renderer=$(echo "$out" | sed -n 's/^OpenGL renderer string: *//p' | head -1)"
  echo "B9_KWIN version=$(echo "$out" | sed -n 's/^KWin version: *//p' | head -1)"
  echo "B9_KWIN backend=$(echo "$out" | sed -n 's/^Backend: *//p' | head -1)"
}

cmd_crashes() {
  local pat='segfault|core dumped|crashed|KCrash|crashing' who='plasmashell|kwin_wayland|kwin_wayl|kwin'
  local a b c d
  a=$(grep -Ei "$pat" /tmp/session.log 2>/dev/null | grep -Ei "$who" | head -10)
  b=$(journalctl --user --no-pager 2>/dev/null | grep -Ei "$pat" | grep -Ei "$who" | head -10)
  c=$(sudo -n journalctl "_UID=$ME" --no-pager 2>/dev/null | grep -Ei "$pat" | grep -Ei "$who" | head -10)
  d=$(sudo -n journalctl -k --no-pager 2>/dev/null | grep -Ei 'segfault' | grep -Ei "$who" | head -10)
  echo "B9_CRASH session_log=$(printf %s "$a" | grep -c .) user_journal=$(printf %s "$b" | grep -c .) system_journal_uid=$(printf %s "$c" | grep -c .) kernel_segfault=$(printf %s "$d" | grep -c .)"
  printf '%s\n' "$a" "$b" "$c" "$d" | grep . | head -12
}

cmd_gpu() {
  local idx
  idx=$(gpu_index)
  vulkaninfo --summary 2>&1 | grep -i "GPU[0-9]\|deviceName\|driverName\|apiVersion" | head -24
  if [ "$idx" -ge 0 ] 2>/dev/null; then
    echo "B9_GPU index=$idx name=$(vulkaninfo --summary 2>&1 | awk -v n="$idx" '/^GPU[0-9]+:/ { g = substr($1, 4) + 0 } g == n && /deviceName/ { sub(/^[^=]*= */, ""); print; exit }')"
    return 0
  fi
  echo "B9_GPU index=-1 name=none matched \"$GPU_FILTER\""
  return 1
}

cmd_vkcube() {
  local frames=${1:-600} limit=${2:-600} disp idx cube rc
  mkdir -p "$L"
  disp=$(nested_display) || { echo "B9_VKCUBE rc=-1 (no nested wayland socket in $RT)"; return 1; }
  idx=$(gpu_index)
  case $idx in ''|-*) idx=0 ;; esac
  cube=$(cube_command)
  WAYLAND_DISPLAY=$disp timeout "$limit" $cube --gpu_number "${idx:-0}" --c "$frames" >"$L/vkcube.log" 2>&1
  rc=$?
  echo "B9_VKCUBE rc=$rc display=$disp gpu_index=${idx:-?} frames=$frames cmd=\"$cube\""
  grep -i 'selected gpu\|using gpu\|venus\|llvmpipe' "$L/vkcube.log" | head -4 | sed 's/^/B9_VKCUBE_GPU /'
  tail -4 "$L/vkcube.log"
  [ "$rc" = 0 ]
}

cmd_gl() {
  local disp out n bin x
  disp=$(nested_display) || { echo "B9_GL frames=-1 (no nested wayland socket)"; return 0; }
  for bin in es2gears_wayland es2gears_wayland.x86_64-linux-gnu; do command -v "$bin" >/dev/null 2>&1 && break; bin=; done
  if [ -n "$bin" ]; then
    out=$(WAYLAND_DISPLAY=$disp LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe timeout 7 "$bin" 2>&1 < /dev/null)
    n=$(echo "$out" | sed -n 's/^\([0-9]*\) frames in.*/\1/p' | awk '{s += $1} END {print s + 0}')
    echo "B9_GL binary=$bin frames=$n renderer=$(echo "$out" | grep -i -m1 'GL_RENDERER' | cut -c1-120)"
    echo "$out" | tail -3
  else
    echo "B9_GL binary= frames=-1 (no es2gears_wayland installed)"
  fi
  x=$(ls /tmp/.X11-unix 2>/dev/null | sed -n 's/^X\([0-9]*\)$/\1/p' | head -1)
  if [ -n "$x" ] && command -v glxgears >/dev/null 2>&1; then
    out=$(DISPLAY=":$x" LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe timeout 7 glxgears -info 2>&1 < /dev/null)
    n=$(echo "$out" | sed -n 's/^\([0-9]*\) frames in.*/\1/p' | awk '{s += $1} END {print s + 0}')
    echo "B9_GLX display=:$x frames=$n renderer=$(echo "$out" | grep -i -m1 'GL_RENDERER' | cut -c1-120)"
  else
    echo "B9_GLX display= frames=-1 (no Xwayland socket in /tmp/.X11-unix or no glxgears)"
  fi
}

paste_display() {      # nested (the desktop's own compositor) or direct (the OUTER compositor over the bridge socket)
  case ${1:-nested} in
    direct) echo "${B9_BRIDGE_SOCKET:-/run/lkl-bridge/wayland-0}" ;;
    *) nested_display ;;
  esac
}

cmd_paste_get() {
  local disp mode=${1:-nested}
  disp=$(paste_display "$mode") || { echo "B9_PASTE FAIL no $mode wayland socket"; return 1; }
  mkdir -p "$L"
  WAYLAND_DISPLAY=$disp timeout 90 wl-paste --no-newline >"$L/paste.out" 2>"$L/paste.err" </dev/null
  echo "B9_PASTE get mode=$mode rc=$? bytes=$(stat -c %s "$L/paste.out" 2>/dev/null || echo 0) sha=$(sha256sum <"$L/paste.out" | cut -d' ' -f1) err=[$(head -c 200 "$L/paste.err" | tr '\n' ' ')]"
}

cmd_paste_set() {
  local disp n=${1:?paste-set BYTES} mode=${2:-nested}
  disp=$(paste_display "$mode") || { echo "B9_PASTE FAIL no $mode wayland socket"; return 1; }
  mkdir -p "$L"
  head -c "$((n * 3 / 4 + 16))" /dev/urandom | base64 -w 0 | head -c "$n" >"$L/paste.src"
  WAYLAND_DISPLAY=$disp timeout 30 wl-copy <"$L/paste.src" >"$L/paste-copy.log" 2>&1
  echo "B9_PASTE set mode=$mode rc=$? bytes=$(stat -c %s "$L/paste.src") sha=$(sha256sum <"$L/paste.src" | cut -d' ' -f1) log=[$(head -c 200 "$L/paste-copy.log" | tr '\n' ' ')]"
}

cmd_clip() {
  local disp text got rc q
  disp=$(nested_display) || { echo "B9_CLIP FAIL no nested wayland socket"; return 1; }
  mkdir -p "$L"
  text="LKLB9CLIP$$"
  WAYLAND_DISPLAY=$disp timeout 20 wl-copy "$text" >"$L/wl-copy.log" 2>&1 </dev/null
  echo "B9_CLIP copy rc=$? text=$text log=[$(head -c 300 "$L/wl-copy.log" | tr '\n' ' ')]"
  sleep 1
  got=$(WAYLAND_DISPLAY=$disp timeout 20 wl-paste --no-newline 2>&1)
  rc=$?
  echo "B9_CLIP paste rc=$rc got=[$got]"
  pkill -u "$ME" -x wl-copy 2>/dev/null
  if [ "$got" = "$text" ]; then
    echo "B9_CLIP ok"
    rc=0
  else
    echo "B9_CLIP FAIL"
    rc=1
  fi
  # diagnostic: the clipboard owned by Klipper (a Qt client of the nested KWin) read by a plain Wayland client
  if q=$(qdbus_cmd); then
    "$q" org.kde.klipper /klipper org.kde.klipper.klipper.setClipboardContents "${text}K" >/dev/null 2>&1
    sleep 1
    got=$(WAYLAND_DISPLAY=$disp timeout 20 wl-paste --no-newline 2>&1)
    echo "B9_CLIP2 klipper_to_wl_paste=[$got] ok=$([ "$got" = "${text}K" ] && echo 1 || echo 0)"
  else
    echo "B9_CLIP2 no qdbus"
  fi
  return $rc
}

cmd_launch() {
  local disp name=${1:?launch NAME COMMAND...} rc
  shift
  disp=$(nested_display) || { echo "B9_LAUNCH FAIL no nested wayland socket"; return 1; }
  systemd-run --user --collect "--unit=b9-launch-$name-$RANDOM" --setenv=WAYLAND_DISPLAY="$disp" --setenv=XDG_SESSION_TYPE=wayland --setenv=XDG_CURRENT_DESKTOP=KDE \
    --setenv=KDE_FULL_SESSION=true --setenv=QT_QPA_PLATFORM=wayland "$@" 2>&1
  rc=$?
  echo "B9_LAUNCH rc=$rc name=$name display=$disp"
  return $rc
}

cmd_load_start() {
  local secs=${1:?load-start SECONDS} disp idx cube common
  disp=$(nested_display) || { echo "B9_LOAD FAIL no nested wayland socket"; return 1; }
  idx=$(gpu_index)
  case $idx in ''|-*) idx=0 ;; esac
  cube=$(cube_command)
  rm -rf "$L"
  mkdir -p "$L"
  # the load applications must never take the keyboard focus from the Konsole that receives the typed lines: a KWin rule (acceptfocus=false, focus stealing prevention extreme) for their app ids
  local kwc
  kwc=$(command -v kwriteconfig6 2>/dev/null || command -v kwriteconfig5 2>/dev/null)
  if [ -n "$kwc" ]; then
    "$kwc" --file kwinrulesrc --group 1 --key Description "b9 load applications never take focus"
    "$kwc" --file kwinrulesrc --group 1 --key wmclass ".*(vkcube|gears).*"
    "$kwc" --file kwinrulesrc --group 1 --key wmclasscomplete false
    "$kwc" --file kwinrulesrc --group 1 --key wmclassmatch 3
    "$kwc" --file kwinrulesrc --group 1 --key acceptfocus false
    "$kwc" --file kwinrulesrc --group 1 --key acceptfocusrule 2
    "$kwc" --file kwinrulesrc --group 1 --key fsplevel 4
    "$kwc" --file kwinrulesrc --group 1 --key fsplevelrule 2
    # stock SteamOS/Bazzite desktops autostart the Steam client, whose sign-in window maps late and would take the focus: same rule for it (steam, steamwebhelper)
    "$kwc" --file kwinrulesrc --group 2 --key Description "b9 load: the Steam client never takes focus"
    "$kwc" --file kwinrulesrc --group 2 --key wmclass ".*steam.*"
    "$kwc" --file kwinrulesrc --group 2 --key wmclasscomplete false
    "$kwc" --file kwinrulesrc --group 2 --key wmclassmatch 3
    "$kwc" --file kwinrulesrc --group 2 --key acceptfocus false
    "$kwc" --file kwinrulesrc --group 2 --key acceptfocusrule 2
    "$kwc" --file kwinrulesrc --group 2 --key fsplevel 4
    "$kwc" --file kwinrulesrc --group 2 --key fsplevelrule 2
    "$kwc" --file kwinrulesrc --group General --key count 2
    "$kwc" --file kwinrulesrc --group General --key rules 1,2
    for qd in qdbus6 qdbus-qt6 qdbus qdbus-qt5; do command -v $qd >/dev/null 2>&1 && { $qd org.kde.KWin /KWin reconfigure >/dev/null 2>&1; break; }; done
  fi
  systemctl --user reset-failed 'b9-load-*' 2>/dev/null
  common=(--user --collect -p "RuntimeMaxSec=$((secs + 900))" --setenv=WAYLAND_DISPLAY="$disp" --setenv=XDG_SESSION_TYPE=wayland --setenv=QT_QPA_PLATFORM=wayland)
  systemd-run "${common[@]}" --unit=b9-load-vkcube /bin/bash -c "while :; do timeout 300 $cube --gpu_number ${idx:-0} --c 600 >>$L/vkcube.log 2>&1; echo rc=\$? >>$L/vkcube.rc; sleep 1; done" 2>&1
  gears=
  for gears in es2gears_wayland es2gears_wayland.x86_64-linux-gnu; do command -v "$gears" >/dev/null 2>&1 && break; gears=; done
  systemd-run "${common[@]}" --unit=b9-load-gears /bin/bash -c "exec env LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe ${gears:-es2gears_wayland} >$L/gears.log 2>&1" 2>&1
  systemd-run "${common[@]}" --unit=b9-load-audio /bin/bash -c "while :; do timeout 60 pw-play /tmp/tone.wav >>$L/audio.log 2>&1; echo rc=\$? >>$L/audio.rc; sleep 4; done" 2>&1
  sleep 3
  echo "B9_LOAD started seconds=$secs display=$disp gpu_index=${idx:-?} cube=\"$cube\" $(cmd_load_units)"
}

cmd_load_units() {
  local u
  for u in vkcube gears audio; do
    echo -n "$u=$(systemctl --user is-active "b9-load-$u" 2>&1 | head -1) "
  done
}

count_lines() {
  local f=$1 pat=$2
  [ -f "$f" ] || { echo 0; return; }
  grep -c -- "$pat" "$f" 2>/dev/null || true
}

count_not() {
  local f=$1 pat=$2
  [ -f "$f" ] || { echo 0; return; }
  grep -vc -- "$pat" "$f" 2>/dev/null
  true
}

cmd_load_status() {
  echo "B9_LOAD units: $(cmd_load_units)"
  echo "B9_LOAD gears_log: $(head -c 300 "$L/gears.log" 2>/dev/null | tr '\n' ' ')"; echo "B9_LOAD vkcube_batches_ok=$(count_lines "$L/vkcube.rc" '^rc=0$') vkcube_batches_bad=$(count_not "$L/vkcube.rc" '^rc=0$') audio_ok=$(count_lines "$L/audio.rc" '^rc=0$') audio_bad=$(count_not "$L/audio.rc" '^rc=0$') gears_log_bytes=$(stat -c %s "$L/gears.log" 2>/dev/null || echo 0)"
  echo "B9_LOAD typed_lines=$(count_lines /tmp/b9-load-typed 'LKLB9')"
}

cmd_load_stop() {
  local n bad
  cmd_load_status
  systemctl --user stop b9-load-vkcube b9-load-gears b9-load-audio 2>&1
  pkill -u "$ME" -x vkcube 2>/dev/null
  pkill -u "$ME" -x pw-play 2>/dev/null
  pkill -u "$ME" -f es2gears 2>/dev/null
  n=$(sed -n 's/^\([0-9]*\) frames in.*/\1/p' "$L/gears.log" 2>/dev/null | awk '{s += $1} END {print s + 0}')
  bad=$(count_not "$L/vkcube.rc" '^rc=0$')
  echo "B9_LOAD_RESULT vkcube_ok=$(count_lines "$L/vkcube.rc" '^rc=0$') vkcube_bad=$bad audio_ok=$(count_lines "$L/audio.rc" '^rc=0$') audio_bad=$(count_not "$L/audio.rc" '^rc=0$') gears_frames=$n"
  tail -3 "$L/vkcube.rc" 2>/dev/null | sed 's/^/B9_LOAD_VKRC /'
  # every failed batch (not rc=0) with the tail of the cube's log: what a rare bad batch was
  grep -n -v '^rc=0$' "$L/vkcube.rc" 2>/dev/null | head -5 | sed 's/^/B9_LOAD_VKBAD /'
  grep -a -i -E 'error|fail|lost|timeout|abort|segv|killed' "$L/vkcube.log" 2>/dev/null | tail -6 | cut -c1-200 | sed 's/^/B9_LOAD_VKLOG /'
}

cmd_mem() {
  free -m
  ps -eo pid,rss,comm --sort=-rss | head -8
  echo "B9_MEM oom_lines=$(sudo -n journalctl -k --no-pager 2>/dev/null | grep -ci 'out of memory\|oom-kill\|Killed process')"
}

sub=${1:-}
shift || true
case $sub in
  prep) cmd_prep ;;
  nested) cmd_nested ;;
  procs) cmd_procs ;;
  versions) cmd_versions ;;
  kwin-info) cmd_kwin_info ;;
  crashes) cmd_crashes ;;
  gpu) cmd_gpu ;;
  vkcube) cmd_vkcube "$@" ;;
  gl) cmd_gl ;;
  clip) cmd_clip ;;
  paste-get) cmd_paste_get "$@" ;;
  paste-set) cmd_paste_set "$@" ;;
  launch) cmd_launch "$@" ;;
  load-start) cmd_load_start "$@" ;;
  load-status) cmd_load_status ;;
  load-stop) cmd_load_stop ;;
  mem) cmd_mem ;;
  *) echo "usage: $0 prep|nested|procs|versions|kwin-info|crashes|gpu|vkcube FRAMES LIMIT|gl|clip|launch NAME ARGS|load-start SECONDS|load-status|load-stop|mem" >&2; exit 2 ;;
esac
