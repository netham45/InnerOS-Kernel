#!/usr/bin/env bash
# Run from this checkout; the runner and all captures run on kvmhost.
# Native PF capture is mandatory: use manager/frontend/core with PF enabled.
# On kvmhost use --on-kvmhost to run directly in this checkout.
# Usage: sottr-bench-run.sh [--detach] [--dry-run|--at-display] [--managed ELF SHA256|--poweroff] [--trace] [--guestpc] [--require-high-donation] [--manual-game]
# --at-display           Resume on Display & Graphics without menu navigation.
# --managed ELF SHA256   Verify the ELF on kvmhost, launch, boot, then shut down.
# --poweroff             Power off and confirm manager idle after a score or manual stop.
# --trace                Use the checked-in continuous scheduler tracer and analyzer.
# --detach               Return immediately; the kvmhost job writes result.json.
# --guestpc              Wait up to 30s at the menu for a native sample matching SOTTR.exe.
# --require-high-donation  Managed only: validate three high 1 GiB extents and capture read-only prelaunch state.
# --manual-game          Managed high-donation capture without Steam/game input; the user plays.
#                        Stop via `touch "$OUT/manual-stop"` on kvmhost to fetch symbols and power off.
# --capture-session      Managed manual capture: no game automation; stop with manual-stop,
#                        then request the manager's clean /api/shutdown.
#                        GUEST_INSTALL and GUEST_USER select the installed guest (default kubuntu).
# OUT=/absolute/path     New capture directory on kvmhost (default: state/sottr/runs).
# BOOT_TIMEOUT=120       Seconds allowed for Kubuntu Plasma to become reachable.
# START_TIMEOUT=180      Seconds allowed from Steam launch to benchmark start.
# SCORE_TIMEOUT=480      Additional scheduler trace budget; score waits while the game is alive.
# CAPTURE_CMD='command'  Optional foreground Bash command on the guest, started
#                        on the fresh log marker and sent TERM at benchmark end.
#                        SOTTR_CAPTURE_DIR is a private guest output directory.
# CAPTURE_READY_FILE=filename  Instead arm capture before R and wait for this
#                        nonempty file in SOTTR_CAPTURE_DIR (e.g. trace-start.utc).
#                        Guest CAPTURE_CMD can use `sudo -A` if required.
# TRACE_SCRIPT, TRACE_ANALYZER  Override --trace with absolute files on kvmhost.
#                        TRACE_SCRIPT publishes trace-start.utc once both scheduler
#                        events are armed and continuously streams trace.txt there.
# MANAGER_LOGIN          Private kvmhost login JSON used when the cookie expires.
# GUEST_ASKPASS          kvmhost executable (default: ~/.config/sottr/guest-askpass.sh).
# MANAGER_COOKIE         kvmhost cookie (default: ~/.config/sottr/manager.cookies).
# PS5_HOST=192.168.3.211, SSHPORT=22  PS5 address and Kubuntu SSH port.
set -euo pipefail

log() { printf '[%(%FT%TZ)T] %s\n' -1 "$*" >&2; }
# Guest wall time can be reset by NTP after boot; all elapsed times use uptime.
monoclock() { local uptime; read -r uptime _ < /proc/uptime; tick=${uptime%.*}; }
export TZ=UTC LC_ALL=C

usage() { sed -n '2,/^set /{ /^# /s/^# //p; }' "$0"; }

# Borrow only the active Plasma session's display and bus variables.
guest_session() {
    local plasma variable
    plasma=$(pgrep -n -u "$UID" -x plasmashell) || { echo 'Plasma session is not running' >&2; return 1; }
    unset DISPLAY XAUTHORITY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS XDG_RUNTIME_DIR
    while IFS= read -r -d '' variable; do
        case "$variable" in
            DISPLAY=*|XAUTHORITY=*|WAYLAND_DISPLAY=*|DBUS_SESSION_BUS_ADDRESS=*|XDG_RUNTIME_DIR=*)
                export "$variable" ;;
        esac
    done < <(sudo -A cat "/proc/$plasma/environ")
    [[ -n ${DISPLAY:-} ]] || { echo 'Plasma did not provide DISPLAY' >&2; return 1; }
    export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$UID}
    export DBUS_SESSION_BUS_ADDRESS=${DBUS_SESSION_BUS_ADDRESS:-unix:path=$XDG_RUNTIME_DIR/bus}
    "$@"
}

# This function is staged over SSH and runs inside the guest's Plasma session.
guest_main() {
    set -Eeuo pipefail
    shopt -s nullglob
    local root=$1 start_timeout=$2 score_timeout=$3 CAPTURE_CMD=$4 capture_ready_file=$5 at_display=$6 guestpc_gate=$7
    export SUDO_ASKPASS=$root/askpass
    export SOTTR_CAPTURE_LIMIT=$((start_timeout + score_timeout))
    local artifacts=$root/artifacts step=guest-preflight capture_pid= kwin_plugin= sample_pid=
    local game_log="$HOME/.local/share/Steam/steamapps/compatdata/750920/pfx/drive_c/users/steamuser/Documents/Shadow of the Tomb Raider/Shadow of the Tomb Raider.log"
    local offset=0 prior_header='' deadline mode='' kind xid score='' fps='' started='' stopped='' dep uptime
    local tick overall_start stage_start stage_active=0
    monoclock
    overall_start=$tick stage_start=$tick
    local X11=$root/x11.py

    stage() {
        monoclock
        if (( stage_active )); then log "DONE $step duration=$((tick - stage_start))s"; fi
        step=$1
        stage_start=$tick
        stage_active=1
        log "$step"
    }
    fail() { log "$*"; exit 1; }
    shot() {
        rm -f -- "$artifacts/$1.png"
        timeout 10 spectacle -b -n -f -o "$artifacts/$1.png" >>"$artifacts/spectacle.log" 2>&1 &&
            [[ -s "$artifacts/$1.png" ]]
    }
    stop_job() {
        [[ -n "$1" ]] || return 0
        kill -TERM "$1" 2>/dev/null || :
        wait "$1" 2>/dev/null || :
    }
    capture_start() {
        stage capture-start
        export SOTTR_CAPTURE_DIR=/var/tmp/${root##*/}-capture
        mkdir -p -- "$SOTTR_CAPTURE_DIR" || return 1
        if [[ -n "$capture_ready_file" ]]; then rm -f -- "$SOTTR_CAPTURE_DIR/$capture_ready_file" || return 1; fi
        setsid --wait bash -c "$CAPTURE_CMD" </dev/null > "$artifacts/capture.log" 2>&1 &
        capture_pid=$!
        log "Capture PID $capture_pid; output: $SOTTR_CAPTURE_DIR"
        if [[ -n ${SOTTR_TRACE_SCRIPT:-} ]]; then
            python3 "$root/sample-threads.py" "$SOTTR_GAME_PID" "$SOTTR_CAPTURE_DIR" \
                "$artifacts/benchmark-start.uptime" >"$artifacts/thread-sampler.log" 2>&1 &
            sample_pid=$!
        fi
        if [[ -n "$capture_ready_file" ]]; then
            local until
            monoclock; until=$((tick + 15))
            while [[ ! -f "$SOTTR_CAPTURE_DIR/$capture_ready_file" || ! -s "$SOTTR_CAPTURE_DIR/$capture_ready_file" ]]; do
                kill -0 "$capture_pid" 2>/dev/null || return 1
                monoclock
                (( tick < until )) || return 1
                sleep 0.2
            done
            kill -0 "$capture_pid" 2>/dev/null || return 1
            if [[ -n ${SOTTR_TRACE_SCRIPT:-} ]]; then
                sync "$SOTTR_CAPTURE_DIR/$capture_ready_file" || return 1
                local before bytes
                before=$(stat -c %s "$SOTTR_CAPTURE_DIR/trace.txt") || return 1
                monoclock; until=$((tick + 10))
                while :; do
                    kill -0 "$capture_pid" 2>/dev/null || return 1
                    bytes=$(stat -c %s "$SOTTR_CAPTURE_DIR/trace.txt") || return 1
                    if (( bytes > before )); then break; fi
                    monoclock
                    (( tick < until )) || return 1
                    sleep 0.2
                done
                log "TRACE_STREAMING $(< "$SOTTR_CAPTURE_DIR/$capture_ready_file") bytes=$before->$bytes file=$SOTTR_CAPTURE_DIR/trace.txt"
            fi
            log "Capture ready: $SOTTR_CAPTURE_DIR/$capture_ready_file"
        fi
    }
    capture_stop() {
        stop_job "$sample_pid"
        sample_pid=
        [[ -n "$capture_pid" ]] || return 0
        local pid=$capture_pid status=0 until
        monoclock; until=$((tick + 8))
        capture_pid=
        if ! kill -0 "$pid" 2>/dev/null; then
            wait "$pid" || status=$?
            (( status == 0 )) || { log "CAPTURE_CMD exited with status $status; see capture.log"; return 1; }
            return 0
        fi
        kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null || :
        while kill -0 -- "-$pid" 2>/dev/null || kill -0 "$pid" 2>/dev/null; do
            monoclock
            if (( tick >= until )); then
                kill -KILL -- "-$pid" 2>/dev/null || kill -KILL "$pid" 2>/dev/null || :
                wait "$pid" 2>/dev/null || :
                log 'CAPTURE_CMD did not stop after TERM; see capture.log'
                return 1
            fi
            sleep 0.2
        done
        wait "$pid" || status=$?
        case $status in
            0|130|143) return 0 ;;
            *) log "CAPTURE_CMD exited with status $status; see capture.log"; return 1 ;;
        esac
    }
    guest_exit() {
        local rc=$1
        trap - EXIT
        if [[ -r "$game_log" ]]; then cp -- "$game_log" "$artifacts/game.log" || :; fi
        monoclock
        if (( rc != 0 )); then
            log "FAILED $step (exit $rc; duration=$((tick - stage_start))s, total=$((tick - overall_start))s)"
            printf '%s\n' "$step" > "$artifacts/failed-step"
            shot "failure-$step" || log "Screenshot unavailable for $step; see spectacle.log"
        else
            log "DONE $step duration=$((tick - stage_start))s; guest total=$((tick - overall_start))s"
        fi
        capture_stop || :
        kwin_release
        exit "$rc"
    }
    trap 'guest_exit "$?"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM HUP

    key() { sudo -A -p '' python3 "$root/ukey.py" "$@"; }
    windows() {
        timeout 4 xwininfo -root -tree | awk '
            /"Shadow of the Tomb Raider v[0-9].* build / {game=$1}
            /"Shadow of the Tomb Raider":/ {launcher=$1}
            END {
                if (game) print "game", game
                else if (launcher) print "launcher", launcher
                else print "none -"
            }'
    }
    viewable() { timeout 4 xwininfo -id "$1" | grep -F 'Map State: IsViewable' >/dev/null; }
    kwin_release() {
        [[ -n "$kwin_plugin" ]] || return 0
        timeout 4 qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript "$kwin_plugin" >/dev/null 2>&1 || :
        kwin_plugin=
    }
    kwin_activate() {
        local target=$1 script_id
        kwin_release
        kwin_plugin="sottr-${root##*/}-$target"
        printf 'const target = "%s";\n' "$target" > "$root/activate.js"
        cat >> "$root/activate.js" <<'JS'
const windows = workspace.windowList ? workspace.windowList() : workspace.clientList();
const title = /^Shadow of the Tomb Raider v[0-9]/;
const w = windows.find(w => target === "game" ? title.test(w.caption) : w.caption === "Shadow of the Tomb Raider");
if (w) {
    if (workspace.showingDesktop) workspace.showingDesktop = false;
    w.minimized = false;
    if (workspace.raiseWindow) workspace.raiseWindow(w);
    workspace.activeWindow = w;
}
JS
        script_id=$(timeout 4 qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript "$root/activate.js" "$kwin_plugin") || return 1
        [[ "$script_id" =~ ^[0-9]+$ ]] || return 1
        timeout 4 qdbus6 org.kde.KWin "/Scripting/Script$script_id" org.kde.kwin.Script.run >/dev/null
    }
    activate() {
        local target=$1 id=$2 until
        kwin_activate "$target" || log "KWin $target activation failed; checking X11 state"
        if ! viewable "$id" || ! python3 "$X11" focused "$id"; then
            # Stock KDE can leave an unminimized Wine window unmapped.
            log "KWin did not map/focus $target; using X11 map/raise/focus ($id)"
            python3 "$X11" map "$id" || return 1
            monoclock; until=$((tick + 4))
            until viewable "$id"; do
                monoclock
                (( tick < until )) || return 1
                sleep 0.2
            done
            python3 "$X11" focus "$id" || return 1
        fi
        python3 "$X11" focused "$id" || return 1
        log "Verified viewable and focused $target window $id"
    }
    log_mode() {
        awk '/\[Settings\][[:space:]]+Display mode:/ {mode=$NF; sub(/\r$/, "", mode)} END {print mode}' "$game_log"
    }
    press_play() {
        local id=$1 current window
        if ! activate launcher "$id"; then kwin_release; return 1; fi
        read -r current window <<< "$(windows)"
        # Never let a late or duplicate Play land in the game menu.
        if [[ "$current" != launcher || "$window" != "$id" ]]; then
            log "Launcher changed during activation ($current $window); no Play key sent"
            kwin_release
            return 0
        fi
        if ! python3 "$X11" focused "$id"; then kwin_release; return 1; fi
        log "PLAY_KEY_SEND launcher=$id"
        if ! key KEY_ENTER; then kwin_release; return 1; fi
        log "PLAY_KEY_DELIVERED launcher=$id"
        kwin_release
    }
    benchmark_event() {
        local header from=$offset
        [[ -r "$game_log" ]] && IFS= read -r header < "$game_log" || return 1
        if [[ "$header" != "$prior_header" ]]; then from=0; fi
        tail -c "+$((from + 1))" "$game_log" | grep -F "[Benchmark] Benchmark $1" | tail -n 1
    }
    fresh_score() {
        local file
        score=''
        for file in "${game_log%/*}"/SOTTR_INNEROS_[0-9]*.txt; do
            if [[ -f "$file" ]] && ! grep -Fxq -- "$file" "$root/score-before" &&
                [[ -z "$score" || "$file" > "$score" ]]; then
                score=$file
            fi
        done
        [[ -n "$score" ]] || return 1
        fps=$(awk '/^[[:space:]]*Average FPS:/ {sub(/\r$/, ""); if ($NF ~ /^[0-9]+([.][0-9]+)?$/) fps=$NF} END {if (fps != "") print fps}' "$score")
        [[ -n "$fps" ]]
    }

    stage guest-preflight
    rm -f -- "$root/runner.sh"
    for dep in awk bash cat cp grep mkdir pgrep python3 qdbus6 rm setsid sleep spectacle stat steam sudo sync tail timeout touch xwininfo; do
        command -v "$dep" >/dev/null || fail "Missing guest dependency: $dep"
    done
    [[ -r "$root/ukey.py" && -r "$X11" ]] || fail 'Guest helpers not staged'
    timeout 4 qdbus6 org.kde.KWin /Scripting >/dev/null
    timeout 4 xwininfo -root >/dev/null
    python3 "$X11" check
    [[ -x "$SUDO_ASKPASS" ]] || fail 'Guest sudo askpass not staged'
    timeout 8 sudo -A true
    if [[ -n "$CAPTURE_CMD" ]]; then bash -n -c "$CAPTURE_CMD"; fi
    key # Verify sudo, /dev/uinput, and keyboard registration before launching Steam.
    if [[ -r "$root/trace-script.sh" ]]; then
        stage trace-preflight
        export SOTTR_TRACE_SCRIPT=$root/trace-script.sh
        if (( ! at_display )); then
            local idle_trace=$artifacts/trace-preflight
            mkdir -- "$idle_trace"
            timeout 24 sudo -A bash "$SOTTR_TRACE_SCRIPT" "$idle_trace" 10 idle > "$idle_trace/arm.log" 2>&1
            [[ -s "$idle_trace/trace-start.utc" && -s "$idle_trace/identity.txt" ]] ||
                fail 'Idle trace did not record start and identity'
            grep -Eq 'sched_switch:|sched_wakeup:' "$idle_trace/trace.txt" || fail 'Idle trace recorded no scheduler events'
            log "Idle trace verified: $(< "$idle_trace/trace-start.utc")"
        fi
    fi

    local game_pid='' live_pid='' seen_game=0 last_play=-20 last_launch=-30 launch_tries=0
    local injected=-1 menu_at=-1 esc_tries=0 capture_at=-10 capture_wanted=0 wrong_mode='' vanished=0 event game_window
    local -a sequence=(KEY_DOWN KEY_DOWN KEY_ENTER KEY_DOWN KEY_DOWN KEY_DOWN KEY_ENTER KEY_R)
    monoclock; deadline=$((tick + start_timeout))
    printf '%s\n' "${game_log%/*}"/SOTTR_INNEROS_[0-9]*.txt > "$root/score-before"
    if [[ -s "$game_log" ]]; then
        IFS= read -r prior_header < "$game_log" || :
        offset=$(stat -c %s "$game_log")
    fi
    if (( at_display )); then sequence=(KEY_R); fi
    while :; do
        monoclock
        read -r kind xid <<< "$(windows)" || { kind=none; xid=-; }
        live_pid=$(pgrep -n -u "$UID" -x SOTTR.exe) || live_pid=''
        if (( seen_game )) && fresh_score; then
            stage result
            cp -- "$score" "$artifacts/score.txt"
            local frametimes=${score%/*}/SOTTR_INNEROS_frametimes_${score##*SOTTR_INNEROS_}
            if [[ -s "$frametimes" ]]; then cp -- "$frametimes" "$artifacts/frametimes.txt"; fi
            shot results || log 'Results screenshot unavailable; see spectacle.log'
            log "SCORE_FILE $score"
            printf 'FPS=%s\n' "$fps"
            capture_stop || log 'Capture stopped with an error; retaining existing evidence'
            if [[ -n ${SOTTR_TRACE_SCRIPT:-} && -n ${SOTTR_CAPTURE_DIR:-} && -n "$game_pid" ]]; then
                timeout 20 python3 "$root/module-ids.py" "$game_pid" "$SOTTR_CAPTURE_DIR" \
                    > "$SOTTR_CAPTURE_DIR/module-ids.tsv" || log 'Module identity incomplete; raw maps retained'
            fi
            exit 0
        fi
        if [[ "$kind" == game ]]; then
            if (( ! seen_game )); then
                stage game-window
                log "PLAY_CONFIRMED versioned game window $xid"
                seen_game=1
                if (( launch_tries == 0 )); then
                    event=$(grep -F '[Benchmark] Benchmark ' "$game_log" 2>/dev/null | tail -n 1) || :
                    if [[ "$event" == *'[Benchmark] Benchmark started'* ]]; then offset=0; fi
                fi
            fi
            if [[ -n "$live_pid" && "$live_pid" != "$game_pid" ]]; then
                game_pid=$live_pid
                log "SOTTR_PID=$game_pid"
            fi
        fi
        if (( seen_game )) && [[ -z "$live_pid" ]]; then
            if (( ++vanished >= 3 )); then fail 'SOTTR.exe exited before producing a fresh score'; fi
        else
            vanished=0
        fi
        if (( seen_game )) && [[ -z "$started" ]] && started=$(benchmark_event started); then
            stage wait-score
            printf '%s\n' "$started" > "$artifacts/benchmark-start.txt"
            read -r uptime _ < /proc/uptime
            printf '%s\n' "$uptime" > "$artifacts/benchmark-start.uptime"
            log "BENCHMARK_STARTED $started"
        fi
        if [[ -z "$started" ]] && (( tick >= deadline )); then
            fail "Benchmark did not start before START_TIMEOUT (window=$kind)"
        fi
        capture_wanted=0
        if [[ -n "$CAPTURE_CMD" && -n "$game_pid" && -n "$live_pid" &&
            ( -n "$capture_ready_file" || -n "$started" ) ]]; then capture_wanted=1; fi
        if [[ -n "$capture_pid" ]] && ! kill -0 "$capture_pid" 2>/dev/null; then
            capture_stop || :
            log 'Capture ended while SOTTR is alive; will re-arm'
        fi
        if (( capture_wanted && tick - capture_at >= 10 )) && [[ -z "$capture_pid" ]]; then
            export SOTTR_GAME_PID=$game_pid
            capture_at=$tick
            if ! capture_start; then
                log 'Capture not ready; observing game state before retry'
                capture_stop || :
            fi
        fi
        if [[ -n "$started" ]]; then
            if [[ -z "$stopped" ]] && stopped=$(benchmark_event stopped); then log "BENCHMARK_STOPPED $stopped"; fi
            [[ "$step" == wait-score ]] || stage wait-score
        elif [[ "$kind" == launcher ]] && (( ! seen_game )); then
            [[ "$step" == launcher-play ]] || stage launcher-play
            if (( tick - last_play >= 20 )); then
                last_play=$tick
                if ! press_play "$xid"; then log 'Play not delivered; will rediscover the launcher'; fi
            fi
        elif [[ "$kind" == game ]]; then
            [[ "$step" == menu ]] || stage menu
            mode=$(log_mode 2>/dev/null) || mode=''
            if [[ "$mode" != 1920x1080@* ]]; then
                if [[ -n "$mode" && "$mode" != "$wrong_mode" ]]; then
                    log "Display mode is $mode, not 1920x1080; no setting or input changed"
                    wrong_mode=$mode
                fi
            elif [[ -z "$capture_ready_file" || -n "$capture_pid" ]]; then
                if (( injected >= 0 && tick - injected >= 22 )); then
                    if (( esc_tries < 3 )) && activate game "$xid" && ! benchmark_event started >/dev/null; then
                        key KEY_ESC || :
                        esc_tries=$((esc_tries + 1))
                    fi
                    injected=-1
                elif (( injected < 0 )); then
                    if (( at_display )) || timeout 1 python3 "$X11" menu-anchor "$xid"; then
                        if (( menu_at < 0 )); then
                            menu_at=$tick
                            log "MENU_READY pid=$game_pid"
                        fi
                        if (( guestpc_gate && tick - menu_at < 30 )) && [[ ! -s "$root/guestpc-$game_pid.json" ]]; then
                            sleep 1
                            continue
                        fi
                        if activate game "$xid" && ! benchmark_event started >/dev/null; then
                            if read -r kind game_window <<< "$(windows)" && [[ "$kind" == game && "$game_window" == "$xid" ]]; then
                                if (( guestpc_gate )); then
                                    if [[ -s "$root/guestpc-$game_pid.json" ]]; then
                                        log "GUESTPC_GATE_MATCH pid=$game_pid $(< "$root/guestpc-$game_pid.json")"
                                    else
                                        log "GUESTPC_GATE_TIMEOUT pid=$game_pid; starting after 30s at menu"
                                    fi
                                fi
                                stage benchmark-input
                                log "INPUT_BATCH ${sequence[*]}"
                                printf '%s\n' "${sequence[*]}" > "$artifacts/keys.txt"
                                key "${sequence[@]}" || log 'Input delivery failed; re-observing game state'
                                monoclock; injected=$tick
                            fi
                        fi
                    elif (( esc_tries > 0 && esc_tries < 3 )); then
                        if activate game "$xid" && ! benchmark_event started >/dev/null; then key KEY_ESC || :; fi
                        esc_tries=$((esc_tries + 1))
                    fi
                fi
                kwin_release
            fi
        elif (( ! seen_game )) && [[ -z "$live_pid" ]]; then
            if (( launch_tries < 2 && tick - last_launch >= 30 && ! at_display )); then
                stage steam-launch
                steam -applaunch 750920 </dev/null >> "$artifacts/steam.log" 2>&1 &
                launch_tries=$((launch_tries + 1)); last_launch=$tick
            fi
        fi
        sleep 1
    done
}

# Send both helpers with each run: /tmp is empty after a guest reboot.
stage_helpers() {
    cat > "$1/ukey.py" <<'PY'
import fcntl
import os
import struct
import sys
import time

keys = dict(KEY_ESC=1, KEY_R=19, KEY_ENTER=28, KEY_DOWN=108)
fd = os.open('/dev/uinput', os.O_WRONLY | os.O_NONBLOCK)
fcntl.ioctl(fd, 0x40045564, 1)  # UI_SET_EVBIT, EV_KEY
# Advertise the ordinary keyboard range so udev/libinput classifies it as a keyboard.
for code in (*range(1, 59), 108):
    fcntl.ioctl(fd, 0x40045565, code)  # UI_SET_KEYBIT
fcntl.ioctl(fd, 0x405c5503, struct.pack('HHHH80sI', 3, 1, 1, 1, b'lpo-virt-kbd', 0))
fcntl.ioctl(fd, 0x5501)  # UI_DEV_CREATE
try:
    if len(sys.argv) > 1:
        time.sleep(1.0)  # Allow libinput to discover the newly created device.
    for key in sys.argv[1:]:
        for value in (1, 0):
            os.write(fd, struct.pack('llHHi', 0, 0, 1, keys[key], value))
            os.write(fd, struct.pack('llHHi', 0, 0, 0, 0, 0))
            # Keep the press visible across a frame even in the slow loading menus.
            time.sleep(0.22 if value else 0.55)
finally:
    fcntl.ioctl(fd, 0x5502)  # UI_DEV_DESTROY
    os.close(fd)
PY
    cat > "$1/x11.py" <<'PY'
import ctypes as c
import sys
import time

x = c.CDLL('libX11.so.6')
P, W, I, U = c.c_void_p, c.c_ulong, c.c_int, c.c_uint
x.XOpenDisplay.argtypes = (c.c_char_p,)
x.XOpenDisplay.restype = P
x.XCloseDisplay.argtypes = (P,)
x.XMapWindow.argtypes = x.XRaiseWindow.argtypes = (P, W)
x.XSetInputFocus.argtypes = (P, W, I, W)
x.XGetInputFocus.argtypes = (P, c.POINTER(W), c.POINTER(I))
x.XQueryTree.argtypes = (P, W, c.POINTER(W), c.POINTER(W), c.POINTER(P), c.POINTER(c.c_uint))
x.XFree.argtypes = (P,)
x.XGetGeometry.argtypes = (P, W, c.POINTER(W), c.POINTER(I), c.POINTER(I),
                          c.POINTER(U), c.POINTER(U), c.POINTER(U), c.POINTER(U))
x.XGetImage.argtypes = (P, W, I, I, U, U, W, I)
x.XGetImage.restype = P
x.XGetPixel.argtypes = (P, I, I)
x.XGetPixel.restype = W
x.XDestroyImage.argtypes = (P,)

def has_new_game_highlight(display, window):
    root, left, top = W(), I(), I()
    width, height, border, depth = U(), U(), U(), U()
    if not x.XGetGeometry(display, window, c.byref(root), c.byref(left), c.byref(top),
                          c.byref(width), c.byref(height), c.byref(border), c.byref(depth)):
        return False
    if depth.value not in (24, 32) or width.value < 1280 or height.value < 720:
        return False
    # Stock English fullscreen menu, left edge of the orange New Game band.
    w, h = width.value, height.value
    x0, x1 = 90 * w // 1000, 97 * w // 1000
    y0, y1 = 274 * h // 1000, 294 * h // 1000
    image = x.XGetImage(display, window, x0, y0, x1 - x0, y1 - y0, W(-1).value, 2)
    if not image:
        return False
    orange = total = 0
    try:
        for py in range(0, y1 - y0, 3):
            for px in range(0, x1 - x0, 3):
                pixel = x.XGetPixel(image, px, py)
                r, g, b = (pixel >> 16) & 255, (pixel >> 8) & 255, pixel & 255
                orange += r >= 85 and 10 * r >= 17 * g and 5 * g >= 6 * b
                total += 1
    finally:
        x.XDestroyImage(image)
    return 20 * orange >= 11 * total

action = sys.argv[1]
display = x.XOpenDisplay(None)
if not display:
    sys.exit('XOpenDisplay failed; check Plasma DISPLAY and XAUTHORITY')
try:
    if action == 'check':
        sys.exit(0)
    window = int(sys.argv[2], 0)
    if action == 'map':
        x.XMapWindow(display, window)
        x.XRaiseWindow(display, window)
    elif action == 'focus':
        x.XSetInputFocus(display, window, 1, 0)
    elif action == 'menu-anchor':
        # Require two successive samples, not a single startup-scene pixel match.
        consecutive = 0
        while consecutive < 2:
            consecutive = consecutive + 1 if has_new_game_highlight(display, window) else 0
            if consecutive < 2:
                time.sleep(0.35)
        print('New Game highlight ready')
    else:
        focused, revert = W(), I()
        x.XGetInputFocus(display, c.byref(focused), c.byref(revert))
        while focused.value > 1:
            if focused.value == window:
                sys.exit(0)
            root, parent, children, count = W(), W(), P(), c.c_uint()
            if not x.XQueryTree(display, focused, c.byref(root), c.byref(parent), c.byref(children), c.byref(count)):
                break
            if children:
                x.XFree(children)
            focused = parent
        sys.exit(1)
finally:
    x.XCloseDisplay(display)
PY
    cat > "$1/sample-threads.py" <<'PY'
import os
from pathlib import Path
import signal
import sys
import time

process = Path("/proc") / str(int(sys.argv[1]))
output = Path(sys.argv[2])
benchmark_start = Path(sys.argv[3])
stopping = False

def stop(_signal, _frame):
    global stopping
    stopping = True

signal.signal(signal.SIGTERM, stop)

def snapshot_maps(phase, stamp, snapshots):
    try:
        data = (process / "maps").read_bytes()
    except FileNotFoundError:
        return False
    if not data:
        return False
    scratch = output / ".maps.tmp"
    scratch.write_bytes(data)
    scratch.replace(output / f"maps-{phase}.txt")
    snapshots.write(f"{phase}\t{stamp}\n")
    snapshots.flush()
    return True

with (
    (output / "threads-cpu.tsv").open("w", encoding="utf-8") as cpu,
    (output / "thread-census.tsv").open("w", encoding="utf-8") as census,
    (output / "maps-snapshots.tsv").open("w", encoding="ascii") as snapshots,
):
    cpu.write("monotonic_ns\ttid\tcomm\tutime_ticks\tstime_ticks\n")
    census.write("monotonic_ns\ttid\tcomm\n")
    snapshots.write("phase\tmonotonic_ns\n")
    snapshot_maps("load", time.monotonic_ns(), snapshots)
    seen = set()
    early = False
    next_maps = 0
    while True:
        stamp = time.monotonic_ns()
        if benchmark_start.is_file():
            if not early:
                early = snapshot_maps("early", stamp, snapshots)
                next_maps = stamp + 15_000_000_000
            elif stopping or stamp >= next_maps:
                if snapshot_maps("late", stamp, snapshots):
                    next_maps = stamp + 15_000_000_000
        alive = False
        try:
            with os.scandir(process / "task") as entries:
                for entry in entries:
                    try:
                        with open(f"{entry.path}/stat", encoding="utf-8", errors="replace") as stat:
                            raw = stat.read()
                        name_end = raw.rfind(")")
                        fields = raw[name_end + 2:].split()
                        if fields[0] in ("Z", "X"):
                            continue
                        alive = True
                        name = raw[raw.find("(") + 1:name_end]
                        task = (entry.name, fields[19], name)
                        if task not in seen:
                            with open(f"{entry.path}/comm", encoding="utf-8", errors="replace") as comm:
                                label = comm.read().rstrip("\n")
                                census.write(f"{stamp}\t{entry.name}\t{label}\n")
                            seen.add(task)
                        cpu.write(f"{stamp}\t{entry.name}\t{name}\t{fields[11]}\t{fields[12]}\n")
                    except (OSError, IndexError):
                        continue
        except FileNotFoundError:
            break
        cpu.flush()
        census.flush()
        if stopping or not alive:
            break
        time.sleep(1)
PY
    cat > "$1/module-ids.py" <<'PY'
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

process_root = Path("/proc") / str(int(sys.argv[1])) / "root"
capture = Path(sys.argv[2])
readelf = shutil.which("readelf")
relevant = re.compile(r"wine|proton|mesa|vulkan|virtio|vkd3d|dxvk|libdrm", re.I)

def identity(path, device, inode):
    major, minor = (int(x, 16) for x in device.split(":"))
    for candidate in (process_root / path.lstrip("/"), Path(path)):
        try:
            with candidate.open("rb") as module:
                st = os.fstat(module.fileno())
                if (os.major(st.st_dev), os.minor(st.st_dev), st.st_ino) != (major, minor, inode):
                    continue
                if module.read(4) != b"\x7fELF":
                    return "not-elf", ""
                if readelf:
                    fd = module.fileno()
                    notes = subprocess.run(
                        [readelf, "-n", f"/proc/self/fd/{fd}"], pass_fds=(fd,),
                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=False,
                    ).stdout
                    build_id = re.search(rb"Build ID: ([0-9a-fA-F]+)", notes)
                    if build_id:
                        return "gnu-build-id", build_id[1].decode("ascii").lower()
                module.seek(0)
                digest = hashlib.sha256()
                for chunk in iter(lambda: module.read(1 << 16), b""):
                    digest.update(chunk)
                return "sha256", digest.hexdigest()
        except OSError:
            continue
    return "unavailable", ""

print("device\tinode\tidentity_kind\tidentity\tmapped_path", flush=True)
seen = set()
for snapshot in sorted(capture.glob("maps-*.txt")):
    with snapshot.open(encoding="utf-8", errors="replace") as maps:
        for line in maps:
            fields = line.rstrip("\n").split(maxsplit=5)
            if len(fields) != 6:
                continue
            _, perms, _, device, inode, path = fields
            if "x" not in perms or inode == "0" or not path.startswith("/") or not relevant.search(path):
                continue
            mapping = (path, device, int(inode))
            if mapping in seen:
                continue
            seen.add(mapping)
            kind, value = identity(*mapping)
            if kind != "not-elf":
                print(f"{device}\t{inode}\t{kind}\t{value}\t{path}", flush=True)
PY
}

# Keep the controller, console upload receipts and all collected data on kvmhost.
run_on_kvmhost() {
    local checkout deploy command var receipt=build/ps5/console-upload-receipts.json
    local -a connection=(-o BatchMode=yes -o ConnectTimeout=6 kvmhost) settings=() files=(
        ps5/console.py ps5/loader_ack_collector.py ps5/pf/sottr-bench-run.sh
        ps5/pf/collect-session.py ps5/pf/sottr-ftrace-capture.sh ps5/pf/sottr-ftrace-analyze.py
        ps5/pf/sottr-native-log.py ps5/pf/sottr-steam-state.py)
    checkout=$(realpath -- "$(dirname -- "$(realpath -- "$0")")/../..")
    if [[ -f "$checkout/$receipt" ]]; then files+=("$receipt"); fi
    command='set -eu; umask 077
state=${XDG_STATE_HOME:-$HOME/.local/state}/sottr
mkdir -p -- "$state/build"
deploy=$(mktemp -d "$state/deploy.XXXXXXXX")
if ! tar -xf - -C "$deploy"; then rm -rf -- "$deploy"; exit 1; fi
receipt=build/ps5/console-upload-receipts.json
if [[ -f "$deploy/$receipt" ]]; then
    mkdir -p -- "$state/build/ps5"
    # Import the existing checkout receipt once, never overwrite kvmhost state.
    if [[ ! -f "$state/$receipt" ]]; then
        ln -- "$deploy/$receipt" "$state/$receipt" || [[ -f "$state/$receipt" ]]
    fi
    rm -f -- "$deploy/$receipt"
    rmdir -- "$deploy/build/ps5" "$deploy/build"
fi
ln -s -- "$state/build" "$deploy/build"
printf "%s\n" "$deploy"'
    deploy=$(
        tar -C "$checkout" -cf - "${files[@]}" |
            ssh "${connection[@]}" "bash -c $(printf '%q' "$command")"
    ) || { log 'FAILED kvmhost-deploy'; return 1; }
    for var in OUT BOOT_TIMEOUT START_TIMEOUT SCORE_TIMEOUT CAPTURE_CMD CAPTURE_READY_FILE \
        TRACE_SCRIPT TRACE_ANALYZER GUEST_ASKPASS MANAGER_COOKIE MANAGER_LOGIN PS5_HOST SSHPORT PLDMGR_PORT; do
        if [[ -v $var ]]; then settings+=("$var=${!var}"); fi
    done
    # The empty name after -c keeps all data arguments in "$@".
    command='deploy=$1; shift; set -eu; umask 077
while [[ $# -gt 0 && $1 != -- ]]; do export "$1"; shift; done
shift
if [[ ${1:-} == --detach ]]; then
    shift
    state=${XDG_STATE_HOME:-$HOME/.local/state}/sottr
    mkdir -p -- "$state/runs"
    export OUT=${OUT:-$state/runs/$(date -u +%Y%m%dT%H%M%S)-$$}
    [[ "$OUT" == /* && ! -e "$OUT" ]] || exit 2
    nohup bash -c '\''deploy=$1; shift; trap "rm -rf -- \"\$deploy\"" EXIT
        bash "$deploy/ps5/pf/sottr-bench-run.sh" --on-kvmhost "$@"'\'' \
        -- "$deploy" "$@" </dev/null > "$OUT.controller.log" 2>&1 &
    printf "pid=%s result=kvmhost:%s/result.json\n" "$!" "$OUT"
else
    trap '\''rm -rf -- "$deploy"'\'' EXIT
    bash "$deploy/ps5/pf/sottr-bench-run.sh" --on-kvmhost "$@"
fi'
    ssh "${connection[@]}" "bash -c $(printf '%q ' "$command" '' "$deploy" "${settings[@]}" -- "$@")" </dev/null
}

host_main() {
    local boot_timeout=${BOOT_TIMEOUT:-120} start_timeout=${START_TIMEOUT:-180} score_timeout=${SCORE_TIMEOUT:-480}
    local capture_ready_file=${CAPTURE_READY_FILE:-} capture_cmd=${CAPTURE_CMD:-}
    local trace_script=${TRACE_SCRIPT:-} trace_analyzer=${TRACE_ANALYZER:-}
    local config=${XDG_CONFIG_HOME:-$HOME/.config}/sottr state=${XDG_STATE_HOME:-$HOME/.local/state}/sottr
    local askpass=${GUEST_ASKPASS:-$config/guest-askpass.sh} cookie=${MANAGER_COOKIE:-$config/manager.cookies}
    local login=${MANAGER_LOGIN:-$config/manager-login.json}
    local target=${GUEST_USER:-kubuntu}@${PS5_HOST:-192.168.3.211} port=${SSHPORT:-22}
    local manager=http://${PS5_HOST:-192.168.3.211}:9640
    local step=host-preflight out remote='' rc=0 fetch_rc=0 at_display=0 poweroff=0 use_trace=0 guestpc_gate=0
    local native_pid='' gate_pid='' manual_game=0 capture_session=0
    local require_high_donation=0
    local bundle='' digest='' console old pid='' actual name code status until uid
    local runner_dir tick host_start step_start boot_start=-1
    monoclock; host_start=$tick step_start=$tick
    local ssh_opts=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR
        -o ConnectTimeout=6 -o ServerAliveInterval=10 -o ServerAliveCountMax=2)

    while [[ $# -gt 0 ]]; do
        case $1 in
            --help|-h) usage; return ;;
            --dry-run)
                log 'DRY RUN on kvmhost: no PS5 connections, guest SSH, Steam launch or input'
                printf '%s\n' 'Managed mode: verify ELF SHA/PID and boot Kubuntu' \
                    'Wait for Plasma; stage helpers and verify dependencies' \
                    'Optional --trace: prove a 10-second idle trace with the repo tracer' \
                    'Launch Steam, restore Play, start continuous trace as SOTTR.exe appears' \
                    'Verify streaming, logged 1920x1080 and the fresh New Game anchor without OCR' \
                    'Send one fixed menu/R sequence unless the operator already started; wait for score' \
                    'Fetch evidence to kvmhost; in poweroff/managed mode, confirm dashboard'
                return ;;
            --at-display) at_display=1 ;;
            --poweroff) poweroff=1 ;;
            --trace) use_trace=1 ;;
            --guestpc) guestpc_gate=1 ;;
            --require-high-donation) require_high_donation=1 ;;
            --manual-game) manual_game=1 ;;
            --capture-session) capture_session=1; manual_game=1 ;;
            --managed)
                [[ $# -ge 3 ]] || { log 'FAILED usage: --managed requires ELF and SHA256'; return 2; }
                bundle=$2; digest=$3; poweroff=1; shift 2 ;;
            *) log "FAILED usage: unexpected argument $1"; return 2 ;;
        esac
        shift
    done
    umask 077
    runner_dir=$(dirname -- "$(realpath -- "$0")")
    if (( use_trace )); then
        trace_script=${trace_script:-$runner_dir/sottr-ftrace-capture.sh}
        trace_analyzer=${trace_analyzer:-$runner_dir/sottr-ftrace-analyze.py}
    fi
    for name in "$bundle" "${OUT:-}" "$trace_script" "$trace_analyzer" "$askpass" "$cookie" "$login"; do
        [[ -z "$name" || "$name" == /* ]] || { log "FAILED host-preflight: expected an absolute kvmhost path: $name"; return 2; }
    done
    [[ -x "$askpass" ]] || { log "FAILED host-preflight: missing executable kvmhost:$askpass"; return 1; }
    [[ -r "$cookie" || -r "$login" ]] || { log "FAILED host-preflight: no manager cookie or login on kvmhost"; return 1; }
    mkdir -p -- "$state/runs"
    exec 9>"$state/runner.lock"
    flock -n 9 || { log 'FAILED host-preflight: another PS5 runner is active'; return 1; }
    [[ "$boot_timeout" =~ ^[1-9][0-9]{0,4}$ && "$start_timeout" =~ ^[1-9][0-9]{0,4}$ && "$score_timeout" =~ ^[1-9][0-9]{0,4}$ ]] ||
        { log 'FAILED host-preflight: timeouts must be positive integer seconds'; return 2; }
    if [[ -n "$bundle" && ( ! -r "$bundle" || ! "$digest" =~ ^[a-f0-9]{64}$ || "$at_display" == 1 ) ]]; then
        log 'FAILED host-preflight: managed mode requires a readable ELF and SHA256; cannot resume a display'
        return 2
    fi
    if (( require_high_donation )); then
        [[ -n "$bundle" ]] || { log 'FAILED host-preflight: --require-high-donation requires --managed'; return 2; }
        [[ -z "$trace_script" ]] && (( ! guestpc_gate )) ||
            { log 'FAILED host-preflight: high-donation run cannot enable trace or guestpc sampling'; return 2; }
    fi
    if (( manual_game )); then
        if (( capture_session )); then
            [[ -n "$bundle" && -z "$capture_cmd" && -z "$capture_ready_file" && "$at_display" == 0 ]] ||
                { log 'FAILED host-preflight: capture-session needs managed launch without game capture or display resume'; return 2; }
        else
            (( require_high_donation )) && [[ -z "$capture_cmd" && -z "$capture_ready_file" && "$at_display" == 0 ]] ||
                { log 'FAILED host-preflight: --manual-game needs managed high donation, without game capture or display resume'; return 2; }
        fi
    fi
    if [[ -n "$trace_script" ]]; then
        [[ -r "$trace_script" && -z "$capture_cmd" && -z "$capture_ready_file" ]] ||
            { log 'FAILED host-preflight: use readable TRACE_SCRIPT without CAPTURE_CMD/CAPTURE_READY_FILE'; return 2; }
        capture_cmd='exec sudo -A bash "$SOTTR_TRACE_SCRIPT" "$SOTTR_CAPTURE_DIR" "$SOTTR_CAPTURE_LIMIT" early'
        capture_ready_file=trace-start.utc
    fi
    if [[ -n "$trace_analyzer" && ( ! -r "$trace_analyzer" || -z "$trace_script" ) ]]; then
        log 'FAILED host-preflight: TRACE_ANALYZER must be readable and requires TRACE_SCRIPT'
        return 2
    fi
    if [[ -n "$capture_ready_file" && ( -z "$capture_cmd" || ! "$capture_ready_file" =~ ^[a-zA-Z0-9._-]+$ ) ]]; then
        log 'FAILED host-preflight: CAPTURE_READY_FILE must be a filename and requires CAPTURE_CMD'
        return 2
    fi
    local run_id; run_id=$(date -u +%Y%m%dT%H%M%S)-$$-$RANDOM
    out=${OUT:-$state/runs/$run_id}
    mkdir -- "$out"

    transport() { SSH_ASKPASS=$askpass SSH_ASKPASS_REQUIRE=force DISPLAY=:0 setsid -w "$@"; }
    guest_command() {
        local limit=$1 script=$2
        transport timeout "$limit" ssh -p "$port" "${ssh_opts[@]}" "$target" \
            "SUDO_ASKPASS=$(printf '%q' "$remote/askpass") bash -c $(printf '%q' "$script")" </dev/null
    }
    plasma_command() {
        guest_command "$1" "$(declare -f guest_session); guest_session bash -c $(printf '%q' "$2")"
    }
    manager_api() { curl -fsS -m 6 -b "$cookie" -H 'X-InnerOS: 1' "$@"; }
    manager_login() {
        local next
        if manager_api "$manager/api/status" >/dev/null 2>&1; then return 0; fi
        [[ -r "$login" ]] || return 1
        next=$(mktemp "${cookie}.XXXXXXXX") || return 1
        if curl -fsS -m 6 -c "$next" -H 'X-InnerOS: 1' -H 'Content-Type: application/json' \
            --data-binary "@$login" "$manager/api/login" -o /dev/null &&
            curl -fsS -m 6 -b "$next" -H 'X-InnerOS: 1' "$manager/api/status" -o /dev/null; then
            mv -fT -- "$next" "$cookie"
        else
            rm -f -- "$next"
            return 1
        fi
    }
    native_start() {
        # The supervisor already connected to the early ports before launch.
        local ready_deadline
        monoclock; ready_deadline=$((tick + 10))
        until [[ -s "$out/native-ready.json" ]]; do
            monoclock
            if (( tick >= ready_deadline )) || ! kill -0 "$native_pid" 2>/dev/null; then
                log "FAILED: native WebSocket collector did not attach; see $out/native-status.log"
                return 1
            fi
            sleep 0.1
        done
    }
    publish_guestpc() {
        local current proof
        while :; do
            if [[ -s "$out/run.log" ]]; then
                current=$(awk -F'SOTTR_PID=' '/SOTTR_PID=[0-9]+$/ {pid=$2} END{print pid}' "$out/run.log")
                if [[ "$current" =~ ^[1-9][0-9]*$ ]]; then
                    proof=$out/guestpc/$current.json
                    if [[ -s "$proof" ]] && guest_command 8 "printf '%s\n' $(printf '%q' "$(< "$proof")") > '$remote/guestpc-$current.tmp' &&
                        mv -fT -- '$remote/guestpc-$current.tmp' '$remote/guestpc-$current.json'"; then
                        return 0
                    fi
                fi
            fi
            sleep 1
        done
    }
    manager_pid() {
        python3 "$console" ps | python3 -c '
import json, sys
pids = [p["pid"] for p in json.load(sys.stdin)["processes"] if p["name"] == "inneros-manager"]
if len(pids) > 1:
    sys.exit("multiple InnerOS managers")
print(pids[0] if pids else 0)'
    }
    manager_idle() {
        python3 -c 'import json, sys; s = json.load(sys.stdin); sys.exit(
    not (s["phase"] == "idle" and s["busy"] is False and s["active"] == ""))'
    }
    verify_launch() {
        python3 -c 'import json, sys
sha, name, path = sys.argv[1:]
with open(path) as f:
    events = [json.loads(line) for line in f]
sys.exit(not (
    any(e.get("event") == "uploaded" and e.get("sha256") == sha and e.get("name") == name for e in events)
    and any(e.get("event") == "launched" and e.get("name") == name for e in events)
))' "$digest" "$name" "$out/manager-run.jsonl"
    }
    host_stage() {
        monoclock
        log "DONE $step duration=$((tick - step_start))s"
        step=$1
        step_start=$tick
        log "$step"
    }
    verify_donation() {
        local until
        host_stage donation-gate
        monoclock; until=$((tick + 15))
        while [[ ! -s "$out/donation.json" ]]; do
            monoclock
            if (( tick >= until )) || ! kill -0 "$native_pid" 2>/dev/null; then
                log 'INCONCLUSIVE: no complete donation allocation in the manager WebSocket log; no Steam launch'
                return 1
            fi
            sleep 1
        done
        python3 - "$out/donation.json" "$out/manager-ws.log" <<'PY'
import json, re, sys, time
with open(sys.argv[1]) as stream:
    data = json.load(stream)
if not data["ok"]:
    sys.exit(f'INCONCLUSIVE: {data["reason"]}; no Steam launch')
pattern = re.compile(r"ps5: ram direct:\s+([0-9a-f]+) bytes at pa (?:0x)?([0-9a-f]+)\b", re.I)
selection = re.compile(r"session:\s*donor range selected=([^\s,;]+)", re.I)
deadline = time.monotonic() + 15
while True:
    with open(sys.argv[2], errors="replace") as stream:
        events = [json.loads(line).get("text", "") for line in stream]
    matches = [match for text in events if (match := pattern.search(text))]
    selections = [match[1] for text in events if (match := selection.search(text))]
    if matches or time.monotonic() >= deadline:
        break
    time.sleep(0.5)
if not matches:
    sys.exit("INCONCLUSIVE: core RAM physical address missing; no Steam launch")
if selections:
    print(f"DONOR_RANGE_SELECTED {selections[-1]}", flush=True)
    if re.search(r"full|fallback", selections[-1], re.I):
        sys.exit("INCONCLUSIVE: frontend selected full donor pool; no Steam launch")
length, start = (int(value, 16) for value in matches[-1].groups())
old_start, old_end = 0x140000000, 0x200000000
if length <= 0 or (start < old_end and old_start < start + length):
    sys.exit(f"INCONCLUSIVE: core RAM physical range {start:#x}–{start + length:#x} overlaps old {old_start:#x}–{old_end:#x} or is empty; no Steam launch")
print(f"CORE_RAM_PA_VERIFIED {start:#x}–{start + length:#x}", flush=True)
print("DONATION_VERIFIED " + " ".join(f'{e["index"]}:{e["phys"]}+{e["len"]}' for e in data["extents"]), flush=True)
PY
    }
    verify_quiet_tracefs() {
        python3 - "$out/prelaunch/tracefs-state.json" <<'PY'
import json, sys
with open(sys.argv[1]) as stream:
    data = json.load(stream)
if data["readers"] or any(v == "1" for k, v in data["values"].items() if k.endswith("/enable")):
    sys.exit("INCONCLUSIVE: tracefs has an active scheduler event or trace_pipe reader; no Steam launch")
print("TRACEFS_SNAPSHOT " + json.dumps(data), flush=True)
PY
    }
    poweroff_guest() {
        if (( capture_session )); then
            local code
            code=$(manager_api -X POST -d '{}' -o "$out/shutdown-response.json" -w '%{http_code}' "$manager/api/shutdown") ||
                { log 'Manager clean shutdown request failed'; return 1; }
            [[ "$code" == 200 || "$code" == 202 ]] ||
                { log "Manager clean shutdown rejected (HTTP $code)"; return 1; }
            log "MANAGER_CLEAN_SHUTDOWN_ACCEPTED http=$code"
        else
        host_stage quit-and-poweroff
        local shutdown='sudo -A systemctl poweroff'
        if (( ! manual_game )); then
            shutdown='p=$(pgrep -u "$UID" -x SOTTR.exe || :); if [ -n "$p" ]; then kill -TERM $p; fi; sudo -A systemctl poweroff'
        fi
        guest_command 15 "$shutdown" ||
            log 'Poweroff SSH closed; checking manager state'
        fi
        host_stage confirm-dashboard
        local status until
        monoclock; until=$((tick + 75))
        while monoclock && (( tick < until )); do
            if status=$(manager_api "$manager/api/status" 2>>"$out/dashboard-check.log") &&
                manager_idle <<< "$status"; then
                printf '%s\n' "$status" > "$out/dashboard-status.json"
                log "DASHBOARD_CONFIRMED $status"
                python3 -c 'import json, sys; sys.exit(json.load(sys.stdin).get("message") != "Linux powered off")' <<< "$status" ||
                    { log 'Guest is gone, but manager did not confirm clean poweroff'; return 1; }
                return 0
            fi
            sleep 1
        done
        log 'Manager did not report an idle dashboard'
        return 1
    }
    collect_final_manager() {
        local until status
        monoclock; until=$((tick + 8))
        while :; do
            if status=$(manager_api "$manager/api/status" 2>>"$out/dashboard-check.log"); then
                printf '%s\n' "$status" > "$out/manager-final-status.json"
                if manager_idle <<< "$status" && [[ -s "$out/native-terminal.json" ]]; then return 0; fi
            fi
            monoclock
            (( tick < until )) || return 0
            sleep 1
        done
    }
    verify_pf_delivery() {
        python3 - "$out/pf-delivery.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as src:
    report = json.load(src)
if report["errors"]:
    raise SystemExit(f"PF transport errors: {report['errors']}")
for layer in ("core", "gpud", "comp"):
    rows = [window for window in report["windows"] if window["layer"] == layer]
    if not any(w["received"] and w["complete"] for w in rows):
        raise SystemExit(f"No complete PF window from {layer}")
    # Stopping a still-running app can cut its last print window short.
    # Prior windows must match the printer's line counts exactly.
    if any(not w["complete"] for w in rows[:-1]):
        raise SystemExit(f"PF window record count mismatch in {layer}")
    tail = rows[-1]
    if tail["declared"] is None or tail["received"] > tail["declared"]:
        raise SystemExit(f"PF last window has stray/duplicate records in {layer}: {tail}")
    if not tail["complete"]:
        print(f"Exclude shutdown-truncated {layer} PF window: {tail}", file=sys.stderr)
PY
    }
    write_result() {
        python3 - "$out" "$1" "$step" "$pid" "$digest" "$((tick - host_start))" \
            "$((boot_start < 0 ? -1 : tick - boot_start))" "$require_high_donation" <<'PY'
import json, pathlib, re, sys
root, code, step, pid, sha, seconds, boot_seconds, require_donation = sys.argv[1:]
root = pathlib.Path(root)
read = lambda path: path.read_text(errors="replace") if path.exists() else ""
run = read(root / "run.log")
score_path = root / "artifacts" / "score.txt"
score = re.search(r"^FPS=([0-9.]+)$", run, re.M)
dashboard = read(root / "dashboard-status.json")
manager = read(root / "manager-final-status.json") or dashboard
donation = read(root / "donation.json")
donation = json.loads(donation) if donation else None
pf_log = root / "pf.log"
pf_delivery = root / "pf-delivery.json"
native = root / "manager-ws.log"
if native.exists():
    fault = re.compile(r"core: FAULT|Bad swap file entry|\bSIGBUS\b|dead_reason=[1-9]|guest_failed")
    canary = re.compile(r"ps5:\s*(?:blk-canary|pt-canary)\b|\b(?:MTRR|PAT|PDPE)\b", re.I)
    lifecycle = re.compile(
        r"session:.*(?:donor range selected=|whole-GiB direct-memory query|adaptive donor retained|HALT)"
        r"|\bgpud\b.*(?:stop|drain|HALT)|\bRAM_RETURN\b|direct (?:munmap|release)", re.I)
    with native.open(errors="replace") as stream, (root / "crash-events.jsonl").open("w") as crashes, \
            (root / "canary-events.jsonl").open("w") as canaries, \
            (root / "donor-shutdown-events.jsonl").open("w") as lifecycle_events:
        for line in stream:
            text = json.loads(line).get("text", "")
            if fault.search(line):
                crashes.write(line)
            if canary.search(text):
                canaries.write(line)
            if lifecycle.search(text):
                lifecycle_events.write(line)
inconclusive = code == "3" or (
    require_donation == "1" and int(boot_seconds) >= 0 and not (donation and donation["ok"])
)
stages = [{"stage": name, "seconds": int(elapsed)} for name, elapsed in
          re.findall(r"DONE ([\w-]+) duration=(\d+)s", run)]
result = dict(ok=code == "0", outcome="inconclusive" if inconclusive else "passed" if code == "0" else "failed",
              exit_code=int(code), terminal_stage=step,
              failure_step=read(root / "artifacts" / "failed-step").strip() or (step if code != "0" else None),
              fps=float(score[1]) if score else None, score_file=str(score_path) if score_path.exists() else None,
              manager_pid=int(pid) if pid else None, bundle_sha256=sha or None, elapsed_seconds=int(seconds),
              boot_to_end_seconds=int(boot_seconds) if int(boot_seconds) >= 0 else None,
              donation=donation, manager_final=json.loads(manager) if manager else None,
              pf_log=str(pf_log) if pf_log.exists() else None,
              pf_delivery=str(pf_delivery) if pf_delivery.exists() else None,
              dashboard=json.loads(dashboard) if dashboard else None, stages=stages)
temporary = root / ".result.json"
temporary.write_text(json.dumps(result, indent=2) + "\n")
temporary.replace(root / "result.json")
PY
    }
    host_exit() {
        local status=$1
        local out=${out:-} remote=${remote:-} step=${step:-host-preflight}
        local step_start=${step_start:-0} tick=${tick:-0} host_start=${host_start:-0} boot_start=${boot_start:--1}
        local native_pid=${native_pid:-} gate_pid=${gate_pid:-} pid=${pid:-} digest=${digest:-}
        local require_high_donation=${require_high_donation:-0} shot=${remote:-}/failure.png
        trap - ERR EXIT
        [[ -n "$out" ]] || { log "FAILED $step (exit $status; run directory unavailable)"; exit "$status"; }
        monoclock
        if (( status != 0 )); then
            if [[ ! -s "$out/artifacts/failed-step" ]]; then log "FAILED $step (exit $status; duration=$((tick - step_start))s)"; fi
            if (( status != 3 )) && [[ ! -s "$out/artifacts/failed-step" ]] &&
                ! compgen -G "$out/artifacts/failure-*.png" >/dev/null; then
                if [[ -n "$remote" ]] && plasma_command 14 "timeout 10 spectacle -b -n -f -o '$shot'" &&
                    transport scp -P "$port" "${ssh_opts[@]}" "$target:$shot" "$out/failure-$step.png"; then
                    log "Failure screenshot: $out/failure-$step.png"
                else
                    log 'Could not retrieve a failure screenshot from the guest'
                fi
            fi
        fi
        monoclock
        if [[ -n "$native_pid" ]]; then collect_final_manager; fi
        monoclock
        if [[ -n "$gate_pid" ]]; then kill -TERM "$gate_pid" 2>/dev/null || :; wait "$gate_pid" 2>/dev/null || :; fi
        if [[ -n "$native_pid" ]]; then
            kill -TERM "$native_pid" 2>/dev/null || :
            local native_ok=0
            wait "$native_pid" || native_ok=1
            if (( status == 0 )) && { (( native_ok )) || ! verify_pf_delivery; }; then
                status=1
                step=native-pf-delivery
                log "FAILED: incomplete PF delivery; see $out/pf-delivery.json and native-status.log"
            fi
        fi
        write_result "$status" || log "Unable to write $out/result.json"
        if (( boot_start >= 0 )); then log "Boot-to-end duration=$((tick - boot_start))s"; fi
        log "Host total=$((tick - host_start))s; artifacts: kvmhost:$out; guest run directory: ${remote:-not staged}"
        exit "$status"
    }
    trap 'host_exit "$?"' ERR EXIT
    python3 "$runner_dir/collect-session.py" "${PS5_HOST:-192.168.3.211}" "$out" "$cookie" "$login" \
        > "$out/collector-status.log" 2>&1 &
    native_pid=$!
    log "COLLECTORS_STARTED pid=$native_pid dir=$out"

    if [[ -n "$bundle" ]]; then
        host_stage manager-launch
        console=$runner_dir/../console.py
        actual=$(sha256sum -- "$bundle")
        [[ "${actual%% *}" == "$digest" ]] || { log 'Local ELF SHA256 mismatch'; exit 1; }
        old=$(manager_pid)
        if (( old != 0 )); then
            manager_login
            manager_api "$manager/api/status" | manager_idle
            python3 "$console" kill --pid "$old" --name inneros-manager --force > "$out/manager-stop.json"
        fi
        name=lklfb-c${digest:0:12}-${digest:0:12}.elf
        python3 "$console" run "$bundle" --name "$name" | tee "$out/manager-run.jsonl"
        verify_launch
        monoclock; until=$((tick + 30))
        pid=0
        while monoclock && (( tick < until )); do
            pid=$(manager_pid) || pid=0
            if (( pid != 0 && pid != old )); then break; fi
            sleep 1
        done
        (( pid != 0 && pid != old )) || { log 'No changed manager PID after launch'; exit 1; }
        printf 'old_pid=%s\npid=%s\nsha256=%s\n' "$old" "$pid" "$digest" | tee "$out/manager-identity.txt"

        host_stage manager-login
        monoclock; until=$((tick + 120))
        until manager_login 2>>"$out/manager-login.log" &&
            status=$(manager_api "$manager/api/status" 2>>"$out/manager-login.log"); do
            monoclock
            (( tick < until )) || { log 'Automated manager login timed out'; exit 1; }
            sleep 1
        done
        manager_idle <<< "$status"
        [[ $(manager_pid) == "$pid" ]] || { log 'Manager PID changed after verification'; exit 1; }
        native_start
        host_stage boot-post
        monoclock; boot_start=$tick
        code=$(manager_api -H 'Content-Type: application/json' -X POST -d '{}' -o "$out/boot-response.json" \
            -w '%{http_code}' "$manager/api/run/${GUEST_INSTALL:-kubuntu}")
        [[ "$code" == 202 ]] || { log "Expected boot HTTP 202, got $code"; exit 1; }
        log "BOOT_ACCEPTED manager_pid=$pid http=$code"
    fi
    if [[ -z "$native_pid" ]]; then manager_login; native_start; fi

    host_stage boot-wait
    monoclock; until=$((tick + boot_timeout))
    until uid=$(transport ssh -p "$port" "${ssh_opts[@]}" -o NumberOfPasswordPrompts=1 "$target" \
        'pgrep -u "$UID" -x plasmashell >/dev/null && test -d "/run/user/$UID" && printf "%s\n" "$UID"' \
        </dev/null 2>"$out/boot-wait.log") && [[ "$uid" =~ ^[1-9][0-9]*$ ]]; do
        if grep -Fq 'Permission denied (' "$out/boot-wait.log"; then
            log "Guest SSH authentication rejected for $target; verify kvmhost:$askpass"
            exit 1
        fi
        monoclock
        (( tick < until )) || { log "Kubuntu Plasma not ready within ${boot_timeout}s"; exit 1; }
        sleep 1
    done
    remote=/run/user/$uid/sottr-bench-$run_id
    host_stage stage-helpers
    snapshot_sink() {
        if (( require_high_donation )); then
            mkdir -- "$out/prelaunch"
            tar -xzf - -C "$out/prelaunch"
        else
            cat >/dev/null
        fi
    }
    {
        printf 'set -e; umask 077; export TZ=UTC LC_ALL=C; root=%q; mkdir -- "$root" "$root/artifacts"\n' "$remote"
        printf 'manual_game=%d\n' "$manual_game"
        if (( ! manual_game )); then
            declare -f stage_helpers
            printf 'stage_helpers %q\n' "$remote"
            printf 'cat > %q <<\x27RUNNER\x27\n' "$remote/runner.sh"
            printf 'export TZ=UTC LC_ALL=C.UTF-8\n'
            declare -f log monoclock guest_main
            printf 'guest_main %q %q %q %q %q %q %q\nRUNNER\n' "$remote" "$start_timeout" "$score_timeout" "$capture_cmd" "$capture_ready_file" "$at_display" "$guestpc_gate"
        fi
        # Stage credentials privately through SSH stdin, never in arguments.
        printf 'cat > %q <<\x27ASKPASS\x27\n' "$remote/askpass"
        cat -- "$askpass"
        printf '\nASKPASS\nchmod 700 %q\n' "$remote/askpass"
        if [[ -n "$trace_script" ]]; then
            printf 'cat > %q <<\x27TRACE_SCRIPT\x27\n' "$remote/trace-script.sh"
            cat -- "$trace_script"
            printf '\nTRACE_SCRIPT\n'
        fi
        if (( require_high_donation )); then
            printf 'cat > "$root/steam-state.py" <<\x27STEAM_STATE\x27\n'
            cat -- "$runner_dir/sottr-steam-state.py"
            printf '\nSTEAM_STATE\n'
            cat <<'PRELAUNCH'
export SUDO_ASKPASS="$root/askpass"
snapshot=$root/prelaunch
mkdir -- "$snapshot"
sudo -A find /etc -xdev -newermt '2026-12-08 03:00' -printf '%TY-%Tm-%Td %TT %p\n' > "$snapshot/etc-since-0300.txt"
sudo -A find /etc -xdev -printf '%T@ %p\n' > "$snapshot/etc-all-mtimes.txt"
sudo -A python3 "$root/steam-state.py" --trace-state > "$snapshot/tracefs-state.json"
if (( ! manual_game )); then
    python3 "$root/steam-state.py" > "$snapshot/steam-state.json"
    steamapps=$HOME/.local/share/Steam/steamapps
    for dir in "$steamapps/shadercache/750920" "$steamapps/compatdata/750920"; do
        printf '=== %s ===\n' "$dir"
        ls -la --time-style=full-iso -- "$dir" 2>&1 || :
    done > "$snapshot/steam-cache-metadata.txt"
fi
tar -C "$snapshot" -czf - .
PRELAUNCH
        fi
    } | transport ssh -p "$port" "${ssh_opts[@]}" "$target" 'bash -s' | snapshot_sink

    if (( require_high_donation )) && ! { verify_donation && verify_quiet_tracefs; }; then
        poweroff_guest || log 'INCONCLUSIVE: clean dashboard could not be confirmed'
        step=donation-gate
        exit 3
    fi

    if (( manual_game )); then
        host_stage manual-game-wait
        log "MANUAL_GAME_READY stop_file=$out/manual-stop"
        until [[ -e "$out/manual-stop" ]]; do sleep 1; done
    else
        host_stage guest-run
        if (( guestpc_gate )); then publish_guestpc 9>&- & gate_pid=$!; fi
        plasma_command 0 "bash '$remote/runner.sh'" 2>&1 | tee "$out/run.log" || rc=$?
        host_stage fetch-artifacts
        transport scp -r -P "$port" "${ssh_opts[@]}" "$target:$remote/artifacts" "$out/" </dev/null || fetch_rc=$?
        if [[ -n "$trace_script" ]] && grep -Fq 'Capture PID ' "$out/run.log"; then
            host_stage fetch-trace
            if ! guest_command 55 "sudo -A tar -C '/var/tmp/${remote##*/}-capture' -czf - ." > "$out/ftrace.tar.gz"; then
                log "Capture remains on the guest disk at /var/tmp/${remote##*/}-capture"
                if (( rc == 0 )); then exit 1; fi
            else
                mkdir -- "$out/ftrace"
                tar -xzf "$out/ftrace.tar.gz" -C "$out/ftrace"
                if [[ -n "$trace_analyzer" ]]; then
                    host_stage analyze-trace
                    python3 "$trace_analyzer" "$out/ftrace" > "$out/offcpu-analysis.txt"
                fi
            fi
        fi
        if (( rc != 0 )); then step=guest-run; exit "$rc"; fi
        (( fetch_rc == 0 )) || exit "$fetch_rc"
    fi
    # Keep the native collector attached through the final PF print window
    # before fetching guest symbols; this is outside any measured interval.
    if (( ! capture_session )); then
        host_stage native-pf-drain
        sleep 4
        # PF path metadata names guest filesystem paths, not kvmhost binaries.
        # Preserve each mapped regular file at its original guest path.
        if [[ -s "$out/pf.log" ]]; then
        host_stage fetch-symbols
        python3 - "$out/pf.log" > "$out/symbol-paths.txt" <<'PY'
import re
import sys
from urllib.parse import unquote

paths = set()
parts = {}
with open(sys.argv[1], errors="replace") as source:
    for line in source:
        if "pf core path " not in line or " path=" not in line:
            continue
        path = line.split(" path=", 1)[1].strip()
        header = line.split(" path=", 1)[0]
        chunk = re.search(r"\bw=(\d+)\s+hash=(\d+)\s+part=(\d+)/(\d+)", header)
        if chunk:
            window, key, index, count = map(int, chunk.groups())
            parts.setdefault((window, key, count), {})[index] = path
        elif path.startswith("/"):
            paths.add(unquote(path))
for (_, _, count), chunks in parts.items():
    if len(chunks) == count:
        path = unquote("".join(chunks[i] for i in range(1, count + 1)))
        if path.startswith("/"):
            paths.add(path)
for path in sorted(paths):
    print(re.sub(r" \(deleted\)$", "", path))
PY
        local copy_symbols
        copy_symbols=$(cat <<'PY'
import pathlib
import stat
import sys
import tarfile

with tarfile.open(fileobj=sys.stdout.buffer, mode="w|gz") as archive:
    for line in sys.stdin:
        path = pathlib.Path(line.rstrip("\n"))
        if not path.is_absolute() or ".." in path.parts:
            continue
        try:
            # A VMA may name a device; never attempt to stream one.
            if not stat.S_ISREG(path.stat().st_mode):
                continue
            # Follow symlinks, including DXVK's prefix links to Proton files.
            with path.open("rb") as image:
                info = tarfile.TarInfo(str(path).lstrip("/"))
                info.size = image.seek(0, 2)
                image.seek(0)
                archive.addfile(info, image)
        except OSError as exc:
            print(f"symbol image unavailable: {path}: {exc}", file=sys.stderr)
PY
)
        if ! transport ssh -p "$port" "${ssh_opts[@]}" "$target" \
            "python3 -c $(printf '%q' "$copy_symbols")" < "$out/symbol-paths.txt" \
            > "$out/guest-symbols.tar.gz" 2> "$out/symbol-fetch.log"; then
            log 'Guest symbols unavailable; see symbol-fetch.log'
        else
            mkdir -- "$out/symbols"
            tar -xzf "$out/guest-symbols.tar.gz" -C "$out/symbols" ||
                log 'Guest symbols archive incomplete; see symbol-fetch.log'
        fi
    fi
    fi
    if (( poweroff )); then poweroff_guest; fi
    monoclock
    log "DONE $step duration=$((tick - step_start))s"
    exit 0
}

case ${1:-} in
    --on-kvmhost) shift; host_main "$@" ;;
    --help|-h) usage ;;
    *) run_on_kvmhost "$@" ;;
esac
