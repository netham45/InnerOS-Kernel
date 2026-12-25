#!/bin/bash
# Ubuntu guest, as the default user: run one test-bed load and record it.
#   scenario.sh NAME OUT
# OUT gets events.jsonl (phases), guest-samples.tsv (meminfo/vmstat every 0.5 s), one JSON-lines file per program,
# weston.log and meminfo/swaps/dmesg snapshots. The verdict is computed outside the guest (testbed/run.py).
set -u
name=$1 out=$2
tb=/opt/tb
mkdir -p "$out"
cd "$out"
export XDG_RUNTIME_DIR="$out/xdg"
mkdir -m 700 -p "$XDG_RUNTIME_DIR"
export VK_LOADER_DRIVERS_SELECT='*virtio*'

ev() { printf '{"t":%s,"event":"%s"%s}\n' "$(date +%s.%N)" "$1" "${2:+,$2}" >> events.jsonl; }

sampler() {
    printf 't\tmem_total_kb\tmem_free_kb\tmem_available_kb\tswap_total_kb\tswap_free_kb\tpswpin\tpswpout\tpgmajfault\tpsi_some_avg10\tpsi_full_avg10\n' > guest-samples.tsv
    psi=/proc/pressure/memory
    [ -r $psi ] || psi=/dev/null
    while :; do
        awk -v t="$(date +%s.%N)" '
            FILENAME == "/proc/meminfo" { m[$1] = $2 }
            FILENAME == "/proc/vmstat" { v[$1] = $2 }
            FILENAME == "/proc/pressure/memory" { split($2, a, "="); p[$1] = a[2] }
            END { printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", t, m["MemTotal:"], m["MemFree:"], m["MemAvailable:"],
                  m["SwapTotal:"], m["SwapFree:"], v["pswpin"], v["pswpout"], v["pgmajfault"], p["some"] + 0, p["full"] + 0 }' \
            /proc/meminfo /proc/vmstat $psi >> guest-samples.tsv
        sleep 0.5
    done
}

desktop() {
    weston --backend=headless --renderer=gl --socket=tb-desktop --width=1920 --height=1080 --xwayland \
        --no-config --idle-time=0 --log="$out/weston.log" &
    weston_pid=$!
    for n in $(seq 1 60); do
        DISPLAY=$(grep -oE 'xserver listening on display :[0-9]+' weston.log 2>/dev/null | awk 'END {print $NF}')
        [ -n "$DISPLAY" ] && break
        kill -0 "$weston_pid" || break
        sleep 1
    done
    export DISPLAY
    ev desktop "\"display\":\"$DISPLAY\""
    # A wedged virtio-gpu control queue hangs every GPU client; the run is then not a measurement (exit 75, retried).
    sleep 10
    timeout 60 glxinfo -B > glxinfo.log 2>&1; rc=$?
    if [ $rc -eq 124 ]; then ev gpu-wedged; exit 75; fi
    timeout 60 vulkaninfo --summary > vulkaninfo.log 2>&1; rc=$?
    if [ $rc -eq 124 ]; then ev gpu-wedged; exit 75; fi
}

# gl NAME TEXTURES SIZE SECONDS [--mipmapped]: one desktop GL program in the background
gl() { ( "$tb/tb-gl" --name "$1" --textures "$2" --size "$3" --seconds "$4" ${5:-} > "gl-$1.jsonl" 2> "gl-$1.err"; echo $? > "gl-$1.exit" ) &
       gl_pids="$gl_pids $!"; }
# vkwsi NAME SIZE SECONDS: a Venus swapchain window, read back through the X server (glamor = GL on virgl)
vkwsi() { ( "$tb/tb-vkwsi" --name "$1" --size "$2" --seconds "$3" > "vkwsi-$1.jsonl" 2> "vkwsi-$1.err"; echo $? > "vkwsi-$1.exit" ) &
          gl_pids="$gl_pids $!"; }
gl_wait() { for p in $gl_pids; do wait "$p"; done; gl_pids=; }
# wait_event FILE EVENT TIMEOUT
wait_event() { for n in $(seq 1 "$3"); do grep -q "\"event\":\"$2\"" "$1" 2>/dev/null && return 0; sleep 1; done; return 1; }
# wait_grep FILE TEXT TIMEOUT
wait_grep() { for n in $(seq 1 "$3"); do grep -qF "$2" "$1" 2>/dev/null && return 0; sleep 1; done; return 1; }

gl_pids=
cp /proc/meminfo meminfo-start.txt
cat /proc/zoneinfo > zoneinfo-start.txt
cat /proc/swaps > swaps-start.txt
sampler & sampler_pid=$!
trap 'kill $sampler_pid 2>/dev/null; [ -n "${weston_pid:-}" ] && kill $weston_pid 2>/dev/null; cp /proc/meminfo meminfo-end.txt; sudo -n dmesg | tail -300 > dmesg-tail.txt' EXIT
ev start "\"scenario\":\"$name\""
sleep 3
case "$name" in
s1)     # GPU allocations fail while guest memory is free
    desktop
    gl w1 8 512 75; gl w2 8 512 75
    sleep 10
    ev fill
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 2048 --hold-s 10 --max-failures 3 > vkalloc.jsonl 2> vkalloc.err
    ev fill-done "\"exit\":$?"
    gl_wait
    ;;
s2)     # the guest swaps beside idle GPU memory: programs larger than the guest, total smaller than the pool
    desktop
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 768 --hold-s 150 > vkalloc.jsonl 2> vkalloc.err & vk=$!
    wait_event vkalloc.jsonl filled 60
    ev hog
    "$tb/tb-hog" --mib 3072 --seconds 90 > hog.jsonl 2> hog.err
    ev hog-done "\"exit\":$?"
    kill -TERM $vk; wait $vk; ev vk-done "\"exit\":$?"
    ;;
s3)     # desktop GL programs lose their graphics under a filled pool
    desktop
    gl a1 16 512 150; gl a2 16 512 150; gl a3 16 512 150
    sleep 20
    ev game
    # TB_GAME_MIB: how far the game grows (old: to just under the host pool, where its next allocation would kill it;
    # new: as far as it is allowed, its limit answers with an error)
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib "$TB_GAME_MIB" --hold-s 120 --max-failures 1 > vkalloc.jsonl 2> vkalloc.err & vk=$!
    wait_event vkalloc.jsonl filled 300
    ev game-filled
    gl b1 16 1024 60; gl b2 16 1024 60; gl b3 8 1024 60
    gl_wait
    kill -TERM $vk; wait $vk; ev game-done "\"exit\":$?"
    ;;
acceptance)
    desktop
    # A1/A2: allocations come from guest memory, and come back on free
    ev a1
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 1024 --hold-s 10 --max-failures 1 > vkalloc-a1.jsonl 2> vkalloc-a1.err
    ev a1-done "\"exit\":$?"
    sleep 5
    # A3: desktop GL pixel-correct, uploads and read-backs of window and texture contents
    ev a3
    gl c1 16 512 40; gl c2 16 512 40; gl c3 8 1024 40; gl c4 4 1024 40; gl c5 8 512 40 --mipmapped; gl c6 4 1000 40 --mipmapped
    vkwsi v1 256 40
    gl_wait
    ev a3-done
    sleep 3
    # A4: a killed process returns everything
    ev a4
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 1024 --hold-s 300 --max-failures 1 > vkalloc-a4.jsonl 2> vkalloc-a4.err & vk=$!
    wait_event vkalloc-a4.jsonl filled 120
    sleep 2
    ev a4-kill
    kill -KILL $vk; wait $vk
    ev a4-killed "\"exit\":$?"
    sleep 6
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 1024 --hold-s 0 --max-failures 1 > vkalloc-a4b.jsonl 2> vkalloc-a4b.err
    ev a4-again "\"exit\":$?"
    # A5: the guest kernel's Venus guest-page blobs (GuestKernel's probe): capset gate, CPU-touched pages stay the blob's
    ev a5
    "$tb/tb-gk-blob" --mib 64 > gk-blob.jsonl 2> gk-blob.err
    ev a5-done "\"exit\":$?"
    ;;
r3|r4)  # pf282 712 s: the game grows to its limit and keeps asking while windows open and resize (r4: plus disk reads,
        # with the host's free memory pinned low and the console's disk model; both set up outside the guest)
    desktop
    gl a1 16 512 300; gl a2 16 512 300
    winlat() { "$tb/tb-winlat" --name "$1" --seconds "$2" > "winlat-$1.jsonl" 2> "winlat-$1.err"; echo $? > "winlat-$1.exit"; }
    ev control
    winlat control 20
    ev game
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 16384 --hold-s 240 --max-failures 1 > vkalloc.jsonl 2> vkalloc.err & vk=$!
    wait_event vkalloc.jsonl filled 300
    ev game-at-limit
    # the game at its limit, not asking: what holding the memory alone costs the desktop
    winlat held 30
    # and asking for more once a second, as the game in pf282 did
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 64 --hold-s 0 --max-failures 90 > vkalloc-ask.jsonl 2> vkalloc-ask.err & ask=$!
    ev game-asking
    if [ "$name" = r4 ]; then
        "$tb/tb-diskread" --file "$HOME/tb-disk.bin" --mib 1024 --seconds 5 --name prepare > diskread-prepare.jsonl 2>&1
        sudo -n sh -c 'sync; echo 3 > /proc/sys/vm/drop_caches'
        ev disk
        "$tb/tb-diskread" --file "$HOME/tb-disk.bin" --mib 1024 --seconds 70 --name disk > diskread.jsonl 2> diskread.err & dr=$!
    fi
    winlat loaded 60
    ev loaded-done
    [ "$name" = r4 ] && wait $dr
    kill -TERM $ask; wait $ask
    kill -TERM $vk; wait $vk; ev game-done "\"exit\":$?"
    gl_wait
    ;;
r5)     # BL4: more than exists. Programs fill the guest, the game takes its whole GPU limit; the desktop must stay responsive
    desktop
    gl a1 16 512 240
    ev control
    "$tb/tb-winlat" --name control --seconds 20 > winlat-control.jsonl 2>&1
    mt=$(awk '/MemTotal/ {print int($2 / 1024)}' /proc/meminfo)
    # desktop programs live under the user's service manager, where Ubuntu's systemd-oomd watches memory pressure
    app() { env XDG_RUNTIME_DIR="/run/user/$(id -u)" systemd-run --user --scope -q -- env XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR" "$@"; }
    ev game
    app "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 16384 --hold-s 200 --max-failures 30 > vkalloc.jsonl 2> vkalloc.err & vk=$!
    wait_grep vkalloc.jsonl '"ok":false' 300 || wait_event vkalloc.jsonl filled 5
    # what systemd-oomd sees of the game: its cgroup's charge beside the GPU memory it holds (RvFullMemory #8)
    cg=/sys/fs/cgroup$(cut -d: -f3 /proc/$(pgrep -n -x tb-vkalloc)/cgroup)
    ev game-cgroup "\"cgroup\":\"$cg\",\"memory_current_mib\":$(( $(cat $cg/memory.current) / 1048576 )),\"held_mib\":$(grep -o '"held_mib":[0-9]*' vkalloc.jsonl | tail -1 | cut -d: -f2)"
    ev programs "\"mib\":$((mt * 9 / 10))"
    app "$tb/tb-hog" --mib $((mt * 9 / 10)) --seconds 120 > hog.jsonl 2> hog.err & hog=$!
    sleep 20
    ev loaded
    weston_flt0=$(awk '{print $12}' /proc/$weston_pid/stat)
    "$tb/tb-winlat" --name loaded --seconds 60 > winlat-loaded.jsonl 2>&1
    ev loaded-done "\"weston_majflt\":$(( $(awk '{print $12}' /proc/$weston_pid/stat) - weston_flt0 ))"
    systemctl is-active systemd-oomd > oomd.txt 2>&1; sudo -n journalctl -u systemd-oomd --no-pager -n 50 >> oomd.txt 2>&1; oomctl >> oomd.txt 2>&1
    cat /sys/fs/cgroup/user.slice/memory.pressure > user-slice-pressure.txt 2>&1
    wait $hog; ev hog-done "\"exit\":$?"
    kill -TERM $vk; wait $vk; ev game-done "\"exit\":$?"
    gl_wait
    ;;
r6)     # long sessions: mixed allocation at 90 % full, then 2 MiB GPU pieces must still come quickly
    # what programs and GPU buffers can have, without the kernel's and the desktop's own memory
    mt=$(awk '/MemAvailable/ {print int($2 / 1024)}' /proc/meminfo)
    # GPU memory live: 40 % of it, or 3/4 of the Vulkan heap when that is smaller (room left for the 128 MiB of pieces);
    # programs fill the rest up to 90 %
    heap=$("$tb/tb-vkalloc" --max-mib 0 2>/dev/null | sed -n 's/.*"heap0_mib":\([0-9]*\).*/\1/p' | head -1)
    gpu=$((mt * 4 / 10)); [ -n "$heap" ] && [ $((heap * 3 / 4)) -lt $gpu ] && gpu=$((heap * 3 / 4))
    ev sizes "\"heap_mib\":${heap:-null},\"gpu_live_mib\":$gpu,\"programs_mib\":$((mt * 9 / 10 - gpu))"
    cat /proc/buddyinfo > buddyinfo-start.txt; grep -E '^(compact|pgmigrate|thp)' /proc/vmstat > vmstat-start.txt
    "$tb/tb-hog" --mib $((mt * 9 / 10 - gpu)) --seconds 400 > hog.jsonl 2> hog.err & hog=$!
    sleep 30
    ev churn
    "$tb/tb-vkchurn" --devices 8 --live-mib $((gpu / 8)) --seconds 300 --max-kib 8192 > churn.jsonl 2> churn.err
    ev churn-done "\"exit\":$?"
    "$tb/tb-vkchurn" --devices 8 --live-mib $((gpu / 8)) --seconds 600 --max-kib 8192 > churn-bg.jsonl 2> churn-bg.err & bg=$!
    sleep 10
    cat /proc/buddyinfo > buddyinfo-full.txt
    ev pieces
    "$tb/tb-vkalloc" --chunk-mib 2 --max-mib 128 --hold-s 0 --max-failures 1 > vkalloc.jsonl 2> vkalloc.err
    ev pieces-done "\"exit\":$?"
    kill -TERM $bg; wait $bg
    grep -E '^(compact|pgmigrate|thp)' /proc/vmstat > vmstat-end.txt; cat /proc/buddyinfo > buddyinfo-end.txt
    kill -TERM $hog; wait $hog
    ;;
r7)     # crashes: a process killed mid-frame, the GPU server dying with GPU memory held, then the session ends with it held
    desktop
    gl a1 16 512 400
    ev busy
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 1024 --hold-s 300 --busy > vkalloc-busy.jsonl 2> vkalloc-busy.err & vk=$!
    wait_event vkalloc-busy.jsonl '"event":"busy"' 120
    ev busy-kill
    kill -KILL $vk; wait $vk; ev busy-killed "\"exit\":$?"
    sleep 6
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 1024 --hold-s 600 > vkalloc-held.jsonl 2> vkalloc-held.err & held=$!
    wait_event vkalloc-held.jsonl filled 120
    ev kill-gpud
    for n in $(seq 1 120); do [ -e gpud-killed ] && break; sleep 1; done
    ev gpud-killed
    sleep 20
    timeout 60 "$tb/tb-vkalloc" --chunk-mib 64 --max-mib 64 > vkalloc-after.jsonl 2> vkalloc-after.err
    ev after "\"exit\":$?"
    ps -o pid,stat,comm -p $held > held-state.txt 2>&1
    ev session-end "\"held_alive\":$(kill -0 $held 2>/dev/null && echo 1 || echo 0)"
    trap - EXIT
    kill $sampler_pid; cp /proc/meminfo meminfo-end.txt; sudo -n dmesg | tail -300 > dmesg-tail.txt
    exit 0
    ;;
r8)     # pf286: many devices making and freeing small buffers for a long time; afterwards everything must be back
    desktop
    ev churn
    "$tb/tb-vkchurn" --devices 16 --live-mib 32 --seconds 600 --max-kib 4096 > churn.jsonl 2> churn.err
    ev churn-done "\"exit\":$?"
    sleep 10
    ev settled
    ;;
oom)    # programs and GPU memory together exceed memory without swap: the kill must take the process holding the GPU memory
    mt=$(awk '/MemTotal/ {print int($2 / 1024)}' /proc/meminfo)
    sudo -n swapoff -a
    ev game
    "$tb/tb-vkalloc" --chunk-mib 64 --max-mib $((mt * 4 / 10)) --hold-s 600 --max-failures 1 > vkalloc.jsonl 2> vkalloc.err & vk=$!
    wait_event vkalloc.jsonl filled 300
    ev steam "\"mib\":$((mt / 4))"
    "$tb/tb-hog" --mib $((mt / 4)) --seconds 600 > steam.jsonl 2> steam.err & steam=$!
    sleep 20
    # four programs of 15 % each: together over the top, each smaller than the game's GPU memory, so the game is the largest
    # process only if its GPU memory counts as its own
    ev pressure
    pressure=""
    for i in 1 2 3 4; do
        "$tb/tb-hog" --mib $((mt * 15 / 100)) --seconds 120 > pressure-$i.jsonl 2> pressure-$i.err & pressure="$pressure $!"
    done
    rc=0; for p in $pressure; do wait $p || rc=$?; done; ev pressure-done "\"exit\":$rc"
    sleep 5
    ev survivors "\"game\":$(kill -0 $vk 2>/dev/null && echo 1 || echo 0),\"steam\":$(kill -0 $steam 2>/dev/null && echo 1 || echo 0)"
    kill -TERM $vk $steam 2>/dev/null; wait $vk $steam
    sudo -n dmesg | grep -E 'Out of memory|Killed process|oom-kill' > oom-kills.txt
    sudo -n swapon -a
    ;;
killwait)   # a process killed in a synchronous GPU command (the server stopped by the test bed) dies at once; the late answer returns its memory
    ev killwait
    "$tb/tb-gk-kill" "$out" --mib 256 > gk-kill.jsonl 2> gk-kill.err
    ev killwait-done "\"exit\":$?"
    ;;
modeswitch) # the compositor changes modes while two programs make, share and free buffers (pf295: Steam's web helper and System Settings)
    ev modeswitch
    timeout 900 sudo -n "$tb/tb-modeswitch" --switches 20 --frames 30 --clients 2 > modeswitch.jsonl 2> modeswitch.err
    ev modeswitch-done "\"exit\":$?"
    ;;
vkwindow)   # a Vulkan window under X11 beside programs that make and free GL textures, on a busy CPU: the GPU command queue once stopped for good here
    desktop
    burn=; for i in 1 2 3 4 5 6; do sh -c 'while :; do :; done' & burn="$burn $!"; done
    for n in 1 2 3 4; do
        ev round "\"n\":$n"
        for i in 1 2 3 4 5; do gl "$n$i" 8 512 80; done
        vkwsi "$n" 256 80
        gl_wait
    done
    kill $burn
    ev rounds-done
    sleep 10
    ;;
threads)    # 2,500 threads at once, twice; a stack is 128 KiB of vmalloc with its unmapped page
    stacks() { sudo -n awk '$2 == 135168 { n++ } END { print n + 0 }' /proc/vmallocinfo; }
    ev threads "\"stacks\":$(stacks)"
    pids=
    for n in 1 2 3 4 5; do "$tb/threads_many" 500 2 15000 > "threads-$n.jsonl" 2> "threads-$n.err" & pids="$pids $!"; done
    peak=0
    while sleep 0.5; pgrep -x threads_many > /dev/null; do
        now=$(stacks); [ "$now" -gt "$peak" ] && peak=$now
    done
    wait $pids
    ev threads-peak "\"stacks\":$peak"
    for n in $(seq 1 20); do [ "$(stacks)" -le 400 ] && break; sleep 1; done
    sleep 3
    ev threads-ended "\"stacks\":$(stacks)"
    ;;
load)       # a game's loading time by part, each alone and then all at once (tb-load.c), from a cold page cache; nothing compiled before
    mkdir -p "$HOME/tb-load"
    "$tb/tb-load" files "$HOME/tb-load" 1024 || exit 1
    set -- $TB_LOAD
    for part in cpu uploads shaders disk load; do
        sudo -n sh -c 'sync; echo 3 > /proc/sys/vm/drop_caches'
        sleep 2
        ev "$part"
        MESA_SHADER_CACHE_DISABLE=true "$tb/tb-load" "$part" "$HOME/tb-load" Venus "$1" "$2" "$3" "$(date +%s)" >> load.jsonl 2>> load.err
    done
    ev load-done
    ;;
readback)   # window read-backs while another window keeps resizing over them (r3's control phase, no game): every read must be the frame just drawn
    desktop
    gl a1 16 512 75; gl a2 16 512 75
    sleep 5
    ev winlat
    "$tb/tb-winlat" --name control --seconds 60 > winlat-control.jsonl 2> winlat-control.err
    ev winlat-done "\"exit\":$?"
    gl_wait
    ;;
zink)   # review RvDesktopGl #9: GL resources with guest storage, then overwritten while busy / used in a new way
    desktop
    sleep 5
    ev zink
    "$tb/tb-glstream" --buffers 32 --textures 16 --seconds 30 > glstream.jsonl 2> glstream.err
    ev zink-done "\"exit\":$?"
    sleep 5
    ;;
*) echo "unknown scenario $name" >&2; exit 2;;
esac
sleep 3
ev end
cat /proc/swaps > swaps-end.txt
