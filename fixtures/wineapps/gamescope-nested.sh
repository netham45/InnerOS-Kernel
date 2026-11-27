#!/bin/bash
# Nested gamescope (its Wayland backend) on the OUTER compositor (ps5wl), with a Vulkan client inside it: the B17 PS5 row "nested gamescope" on the FreeBSD tier.
# Usage: gamescope-nested.sh [SECONDS]   Env: OUTER (wayland socket, default /run/lkl-bridge/ps5wl-0), OUT (default /tmp/gs-out), CLIENT (default "vkcube"), W/H (1280x720).
# Prints GAMESCOPE_RESULT lines.  gamescope's own log goes to $OUT/gamescope.out; screenshots of the OUTER screen to $OUT/*.png.
OUT=${OUT:-/tmp/gs-out}; SECS=${1:-60}; CLIENT=${CLIENT:-vkcube}; W=${W:-1280}; H=${H:-720}
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/tmp/wvrt} WAYLAND_DISPLAY=${OUTER:-/run/lkl-bridge/ps5wl-0}
unset DISPLAY
mkdir -p "$OUT" "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
shot() { /tmp/wl_capture "$1.ppm" > "$1.txt" 2>&1 && convert "$1.ppm" "$1" 2>/dev/null && rm -f "$1.ppm"; }
shot "$OUT/before.png"
( nohup gamescope -W "$W" -H "$H" -w "$W" -h "$H" --backend wayland -- $CLIENT > "$OUT/gamescope.out" 2>&1 < /dev/null & )
t0=$(date +%s); up=0; colors=0
while [ $(( $(date +%s) - t0 )) -lt 180 ]; do
    sleep 5
    grep -aq "Couldn.t create Wayland objects\|Failed to initialize Wayland session\|Failed to init libdecor" "$OUT/gamescope.out" && break
    shot "$OUT/probe.png"; [ -s "$OUT/probe.png" ] || continue
    colors=$(identify -format %k "$OUT/probe.png" 2>/dev/null || echo 0)
    [ "${colors:-0}" -ge 200 ] && { up=1; break; }       # the window + a rendered, textured cube: hundreds of distinct colours (an empty gamescope window has fewer than 20)
done
sleep $SECS
shot "$OUT/after.png"
alive=$(pgrep -f "[g]amescope " | head -1)
echo "GAMESCOPE_RESULT alive=${alive:-none} first_frame_wait=$(( $(date +%s) - t0 ))s up=$up colors=$colors final_colors=$(identify -format %k "$OUT/after.png" 2>/dev/null)"
echo "GAMESCOPE_RESULT outer_capture $(cat "$OUT/after.png.txt" 2>/dev/null | tr '\n' ' ' | cut -c1-200)"
grep -aE "selecting physical device|Couldn't|Failed|error|Starting|wayland|backend|modifier|dmabuf" "$OUT/gamescope.out" | head -12 | cut -c1-180 | sed 's/^/GAMESCOPE_RESULT log: /'
kill $(pgrep -f "[g]amescope ") 2>/dev/null
exit 0
