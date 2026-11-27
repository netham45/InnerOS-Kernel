#!/bin/bash
# fixtures/wineapps/heaven-wayland.sh [RUNS] [API] - Unigine Heaven 4.0 (PROJECT=Valley: Unigine Valley 1.0, same UI and driver) (official WINDOWS build, 32-bit Heaven.exe) benchmark under STOCK WineHQ 11 on the Wayland driver, presented to the OUTER compositor
# (ps5wl) through the bridge on the Venus GPU, DXVK as native overrides in the prefix (setup: wine-venus-guest.sh d3d11-matrix), nothing GPU-related in the environment (only the sockets).
# Same settings as the llvmpipe table of artifacts/wineapps/HEAVEN-RESULTS.md: 1280x720 windowed, Quality High, Tessellation Disabled, no AA, no sound, the in-game Benchmark button.
# The screen is read with wlr-screencopy of the OUTER (wl_capture), the Benchmark button is found by OCR (tesseract TSV) and clicked with a virtual pointer (wl_click); the result panel is OCRed.
# Prints "HEAVEN_RESULT <api> run=<n> fps=<avg> min=<min> max=<max> score=<score> bench_wall=<s> load=<s>" or "FAIL <why>"; screenshots + the Heaven stdout stay in OUT.
set -u
RUNS=${1:-3}; API=${2:-direct3d11}; OUT=${OUT:-/tmp/heaven-wl-out}; mkdir -p "$OUT"
export XDG_RUNTIME_DIR=/tmp/wvrt WAYLAND_DISPLAY=${OUTER:-/run/lkl-bridge/ps5wl-0} WINEDEBUG=-all,+err
unset DISPLAY
[ "${CONTROL:-}" = lavapipe ] && export VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json    # CONTROL run only: the CPU device directly (no Venus), same stack otherwise
PROJECT=${PROJECT:-Heaven}
case $PROJECT in
    Heaven) PDIR=Heaven; EXE=Heaven.exe; CFG=heaven_4.0.cfg; SCRIPT=heaven/unigine.cpp; DEFINES=,RELEASE,LANGUAGE_EN,QUALITY_HIGH,TESSELLATION_DISABLED ;;
    Valley) PDIR=Valley; EXE=Valley.exe; CFG=valley_1.0.cfg; SCRIPT=valley/unigine.cpp; DEFINES=,RELEASE,LANGUAGE_EN,QUALITY_HIGH ;;
    *) echo "unknown PROJECT $PROJECT"; exit 2 ;;
esac
W=${WINE_BIN:-/opt/wine-stable/bin}; HV=$HOME/.wine/drive_c/$PDIR/bin
if [ -n "${PROTON_DIR:-}" ]; then       # Proton-GE (NOT Steam Proton): `proton run` with its own prefix, Wine, DXVK; the Wayland driver is Proton's opt-in
    export STEAM_COMPAT_DATA_PATH=${STEAM_COMPAT_DATA_PATH:-$HOME/pfx-proton} STEAM_COMPAT_CLIENT_INSTALL_PATH=${STEAM_COMPAT_CLIENT_INSTALL_PATH:-$HOME/.steam/steam} PROTON_ENABLE_WAYLAND=1
    HV=$STEAM_COMPAT_DATA_PATH/pfx/drive_c/$PDIR/bin
    LAUNCH="$PROTON_DIR/proton run"; WSRV() { WINEPREFIX=$STEAM_COMPAT_DATA_PATH/pfx "$PROTON_DIR/files/bin/wineserver" "$@"; }
else
    LAUNCH="$W/wine"; WSRV() { "$W/wineserver" "$@"; }
fi
if [ "${GAMESCOPE:-0}" = 1 ]; then      # nested gamescope on the outer compositor (Wayland backend): the game runs on gamescope's Xwayland (X11 driver, gamescope's WSI layer), not on the outer directly
    unset PROTON_ENABLE_WAYLAND
    LAUNCH="gamescope -W 1280 -H 720 -w 1280 -h 720 --backend wayland -- $LAUNCH"
fi
 BENCH_TIMEOUT=${BENCH_TIMEOUT:-2400}
shot() { /tmp/wl_capture "$1.ppm" > /dev/null 2>&1 && convert "$1.ppm" "$1" && rm -f "$1.ppm"; }
# words of the screenshot with their centre: "word x y conf" (the image is OCRed at 2x)
ocr_words() { convert "$1" -resize 200% -colorspace Gray "$OUT/ocr.png"; tesseract "$OUT/ocr.png" - --psm 11 tsv 2>/dev/null | awk -F'\t' 'NR>1 && $12!="" && $11>20 {printf "%s %d %d %d\n", $12, ($7+$9/2)/2, ($8+$10/2)/2, $11}'; }
find_prefix() { ocr_words "$1" | awk -v w="$2" 'index(tolower($1), tolower(w)) == 1 {print $2, $3; exit}'; }
find_word() { ocr_words "$1" | awk -v w="$2" 'tolower($1)==tolower(w){print $2, $3; exit}'; }
read_panel() { # png -> "fps min max score"
  convert "$1" -resize 300% -colorspace Gray -normalize "$OUT/panel.png" 2>/dev/null
  tesseract "$OUT/panel.png" - --psm 6 2>/dev/null | python3 -c '
import re, sys
t = sys.stdin.read().replace(",", ".")
def f(p):
    m = re.search(p, t, re.M | re.I)
    return m.group(1) if m else ""
fps = f(r"^\W*FPS\W*([0-9]+\.[0-9]+)"); mn = f(r"Min\s*FPS\W*([0-9]+\.[0-9]+)"); mx = f(r"Max\s*FPS\W*([0-9]+\.[0-9]+)"); sc = f(r"Score\W*([0-9]+)")
if fps and mn and mx and sc: print(fps, mn, mx, sc)'
}
fails=0
res() { echo "${PROJECT^^}_RESULT $API $1"; case "$1" in FAIL*) fails=$((fails+1));; esac; }
for run in $(seq 1 "$RUNS"); do
    tag=$API-r$run; WSRV -k > /dev/null 2>&1; sleep 2
    cd "$HV" || exit 2
    t0=$(date +%s)
    ( timeout $((BENCH_TIMEOUT + 1500)) $LAUNCH $EXE -video_app $API -project_name $PROJECT -data_path ../ -engine_config ../data/$CFG -system_script $SCRIPT -sound_app null \
        -extern_define $DEFINES -extern_plugin ,GPUMonitor -video_mode -1 -video_width 1280 -video_height 720 -video_fullscreen 0 -video_multisample 0 \
        > "$OUT/$tag.out" 2>&1 < /dev/null & )
    up=0; pos=""
    while [ $(( $(date +%s) - t0 )) -lt 1500 ]; do
        sleep 10; shot "$OUT/probe.png"; [ -s "$OUT/probe.png" ] || continue
        pos=$(find_word "$OUT/probe.png" Benchmark)
        [ -n "$pos" ] && { up=1; break; }
        pgrep -f "[.]exe -video_app" > /dev/null || break
        grep -aq "Unhandled" "$OUT/$tag.out" && break
    done
    if [ $up != 1 ]; then shot "$OUT/$tag-noscene.png"; WSRV -k > /dev/null 2>&1; res "FAIL run=$run scene never rendered: $(grep -av fixme "$OUT/$tag.out" | tail -2 | tr '\n' ' ' | cut -c1-200)"; continue; fi
    load=$(( $(date +%s) - t0 )); sleep 5; shot "$OUT/$tag-scene.png"
    # click Benchmark (extent = the outer output size = the screenshot size); the UI answers at the engine's frame rate (~1 fps here), so verify that "Benchmarking" is on screen and click again if not
    set -- $pos; ext=$(identify -format "%w %h" "$OUT/probe.png")
    for try in 1 2 3 4; do
        /tmp/wl_click "$1" "$2" $ext > /dev/null 2>&1; sleep 30; shot "$OUT/probe.png"
        [ -n "$(ocr_words "$OUT/probe.png" | grep -iE "^(benchmarking|cancel|esc|frames|scene)" | head -1)" ] && break      # while benchmarking: "Benchmarking...", the stats panel (Frames, Scene n / 26) and "Press ESC to Cancel"
    done
    t1=$(date +%s)
    done_=0; vals=""
    while [ $(( $(date +%s) - t1 )) -lt "$BENCH_TIMEOUT" ]; do
        sleep 10
        pgrep -f "[.]exe -video_app" > /dev/null || { echo "Heaven.exe exited during the benchmark"; break; }
        grep -aq "Unhandled" "$OUT/$tag.out" && { echo "Heaven.exe crashed during the benchmark"; break; }
        shot "$OUT/probe.png"; vals=$(read_panel "$OUT/probe.png")
        [ -n "$vals" ] && { done_=1; break; }
    done
    wall=$(( $(date +%s) - t1 )); shot "$OUT/$tag-final.png"
    crashes=$(grep -ac "Unhandled\|err:seh\|Assertion failed" "$OUT/$tag.out")
    if [ $done_ = 1 ]; then set -- $vals; res "run=$run fps=$1 min=$2 max=$3 score=$4 bench_wall=${wall}s load=${load}s crashes=$crashes"
    else res "FAIL run=$run no result panel (exited or ${BENCH_TIMEOUT}s timeout) wall=${wall}s crashes=$crashes: $(grep -av fixme "$OUT/$tag.out" | tail -2 | tr '\n' ' ' | cut -c1-200)"; fi
    WSRV -k > /dev/null 2>&1
done
echo "${PROJECT^^}_DONE fails=$fails"
[ "$fails" = 0 ]
