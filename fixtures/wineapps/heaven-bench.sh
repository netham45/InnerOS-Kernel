#!/bin/bash
# fixtures/wineapps/heaven-bench.sh [MODE...] - Unigine Heaven 4.0 (official WINDOWS build, 32-bit Heaven.exe) benchmark under STOCK Wine 11 (/opt/wine-wow64 tarball), run INSIDE the
# guest (the native Linux control VM and the LKL guest use the identical script).  Modes: d3d9 | d3d11-wined3d | d3d11-dxvk (default: all three).  Each mode runs RUNS (default 3)
# benchmark passes at 1280x720 windowed, Quality High, Tessellation Disabled, no AA, software GL (llvmpipe) / lavapipe Vulkan for DXVK (Venus only if a virtio-gpu is present).
# The benchmark is started with the in-game "Benchmark" button (xdotool click) and the result panel is read by OCR (tesseract) from a screenshot kept as evidence.
# Prints "HEAVEN_RESULT <mode> run=<n> fps=<avg> min=<min> max=<max> score=<score> wall=<s>" (or FAIL <reason>); exit 0 when no FAIL.  Env: OUT (/tmp/heaven-out), RUNS, SKIP_APT=1,
# BENCH_TIMEOUT (seconds per pass, default 2400), PREFIX_DIR (default $HOME/.wine-heaven).
set -u
OUT=${OUT:-/tmp/heaven-out}; mkdir -p "$OUT"; exec > >(tee -a "$OUT/heaven.log") 2>&1
MODES=${*:-"d3d9 d3d11-wined3d d3d11-dxvk"}; RUNS=${RUNS:-3}; BENCH_TIMEOUT=${BENCH_TIMEOUT:-2400}
echo "== heaven modes='$MODES' runs=$RUNS $(date -u +%FT%TZ) kernel=$(uname -r) mem=$(free -m | awk '/Mem:/{print $2}')MB cpus=$(nproc)"
if [ "${SKIP_APT:-0}" != 1 ]; then
  export DEBIAN_FRONTEND=noninteractive
  sudo -E apt-get update -qq
  sudo -E apt-get install -y xvfb xauth x11-utils xdotool imagemagick tesseract-ocr curl ca-certificates cabextract libgl1 libgl1-mesa-dri libglx-mesa0 mesa-vulkan-drivers libvulkan1 vulkan-tools > "$OUT/apt-install.log" 2>&1 \
    || { echo "APT_INSTALL_FAILED rc=$?"; tail -3 "$OUT/apt-install.log"; exit 4; }
  [ -d /opt/wine-wow64 ] || { sudo mkdir -p /opt && sudo tar xzf /tmp/wine-wow64.tgz -C /opt || { echo "wine tarball extract failed"; exit 4; }; }
fi
export PATH=/opt/wine-wow64/bin:$PATH DISPLAY=:78 WINEPREFIX=${PREFIX_DIR:-$HOME/.wine-heaven} WINEDEBUG=-all,+err
BASE_OVR="mscoree,mshtml="
export WINEDLLOVERRIDES="$BASE_OVR"
DXVK_SHA=d8e6ef7d1168095165e1f8a98c7d5a4485b080467bb573d2a9ef3e3d79ea1eb8
HEAVEN_URL=https://assets.unigine.com/d/Unigine_Heaven-4.0.exe
Xvfb :78 -screen 0 1280x1024x24 -nolisten tcp +extension GLX > "$OUT/xvfb.log" 2>&1 & XPID=$!
for i in $(seq 1 50); do [ -S /tmp/.X11-unix/X78 ] && break; sleep 0.2; done
trap 'wineserver -k >/dev/null 2>&1; kill $XPID 2>/dev/null' EXIT
wine --version | tee "$OUT/wine-version.txt"
glxinfo -B 2>/dev/null | grep -E "renderer|OpenGL version" | tee "$OUT/glxinfo.txt"
vulkaninfo --summary 2>/dev/null | grep -E "deviceName|apiVersion|driverName" | head -4 | tee "$OUT/vulkaninfo.txt"
lspci 2>/dev/null | grep -i "vga\|display\|virtio.*gpu" | head -2 | tee "$OUT/gpu-device.txt"
fails=0
res() { echo "HEAVEN_RESULT $1 $2"; case "$2" in FAIL*) fails=$((fails+1));; esac; }
shot() { import -display :78 -window root "$1" 2>/dev/null; }

[ -d "$WINEPREFIX/drive_c/windows" ] || { timeout 900 wine wineboot --init > "$OUT/wineboot.log" 2>&1 < /dev/null; echo "wineboot rc=$?"; wineserver -w; }
cd /tmp || exit 2
[ -s heaven-setup.exe ] || curl -fsSL -A 'Mozilla/5.0' -o heaven-setup.exe "$HEAVEN_URL" || { echo "heaven download failed"; exit 3; }
echo "heaven installer bytes=$(stat -c %s heaven-setup.exe) sha256=$(sha256sum heaven-setup.exe | cut -c1-64) url=$HEAVEN_URL" | tee "$OUT/heaven-installer.txt"
HV="$WINEPREFIX/drive_c/Heaven/bin"
if [ ! -f "$HV/Heaven.exe" ]; then
  timeout 900 wine heaven-setup.exe /VERYSILENT /SP- /SUPPRESSMSGBOXES /NORESTART '/DIR=C:\Heaven' > "$OUT/heaven-install.log" 2>&1 < /dev/null; wineserver -w
fi
[ -f "$HV/Heaven.exe" ] || { echo "HEAVEN_RESULT all FAIL installer produced no Heaven.exe"; exit 1; }
rm -f "$WINEPREFIX/drive_c/Heaven/bin/Heaven.log" 2>/dev/null
dxvk_prep() {
  if [ ! -d /opt/dxvk-2.5.3 ]; then
    curl -fsSL -o /tmp/dxvk.tgz https://github.com/doitsujin/dxvk/releases/download/v2.5.3/dxvk-2.5.3.tar.gz && echo "$DXVK_SHA  /tmp/dxvk.tgz" | sha256sum -c - && sudo tar xzf /tmp/dxvk.tgz -C /opt || return 1
  fi
  cp /opt/dxvk-2.5.3/x32/d3d11.dll /opt/dxvk-2.5.3/x32/dxgi.dll /opt/dxvk-2.5.3/x32/d3d10core.dll "$HV/" || return 1
}

# the scene is up when the in-game toolbar ("Benchmark | Camera | ...") is on screen (stdout of the D3D11 path carries no world_load line)
toolbar_up() { convert "$1" -crop 640x30+0+30 +repage -resize 300% -colorspace Gray "$OUT/toolbar-crop.png" 2>/dev/null; tesseract "$OUT/toolbar-crop.png" - --psm 7 2>/dev/null | grep -qi "benchmark"; }

# OCR the result panel (crop of the dialog) into "fps min max score"
read_panel() { # png -> prints "fps min max score" or nothing
  convert "$1" -crop 560x150+360+195 +repage -resize 300% -colorspace Gray -normalize "$OUT/panel-crop.png" 2>/dev/null
  tesseract "$OUT/panel-crop.png" - --psm 6 2>/dev/null | python3 -c '
import re, sys
t = sys.stdin.read().replace(",", ".")
def f(p):
    m = re.search(p, t, re.M)
    return m.group(1) if m else ""
fps = f(r"^\W*FPS\W*([0-9]+\.[0-9]+)")
mn = f(r"Min\s*FPS\W*([0-9]+\.[0-9]+)")
mx = f(r"Max\s*FPS\W*([0-9]+\.[0-9]+)")
sc = f(r"Score\W*([0-9]+)")
if fps and mn and mx and sc: print(fps, mn, mx, sc)
'
}

for mode in $MODES; do
  case $mode in
    d3d9) API=direct3d9; LAUNCH=""; export WINEDLLOVERRIDES="$BASE_OVR" ;;
    d3d11-wined3d) API=direct3d11; LAUNCH=""; export WINEDLLOVERRIDES="$BASE_OVR" ;;
    d3d11-dxvk) API=direct3d11
      if ! dxvk_prep; then res $mode "FAIL dxvk 2.5.3 unavailable"; continue; fi
      export WINEDLLOVERRIDES="$BASE_OVR;d3d11,dxgi,d3d10core=n,b"
      # Wine reports dmDisplayFrequency=0 on a bare Xvfb root window and DXVK 2.5.3's dxgi then executes a 64-bit divide by zero (libgcc __udivmoddi4, dxgi.dll RVA 0xED3AB; native Linux crashes
      # identically); inside a stock Wine virtual desktop the swap chain is created normally.  Option only, no patch.
      LAUNCH="explorer /desktop=heaven,1280x1024" ;;
    *) res $mode "FAIL unknown mode"; continue ;;
  esac
  [ $mode = d3d11-dxvk ] || rm -f "$HV"/d3d11.dll "$HV"/dxgi.dll "$HV"/d3d10core.dll
  for run in $(seq 1 "$RUNS"); do
    tag=$mode-r$run; wineserver -k >/dev/null 2>&1; sleep 2
    cd "$HV" || exit 2
    t0=$(date +%s)
    ( timeout $((BENCH_TIMEOUT + 1500)) wine $LAUNCH Heaven.exe -video_app $API -project_name Heaven -data_path ../ -engine_config ../data/heaven_4.0.cfg -system_script heaven/unigine.cpp -sound_app null \
        -extern_define ,RELEASE,LANGUAGE_EN,QUALITY_HIGH,TESSELLATION_DISABLED -extern_plugin ,GPUMonitor -video_mode -1 -video_width 1280 -video_height 720 -video_fullscreen 0 -video_multisample 0 \
        > "$OUT/$tag.out" 2>&1 < /dev/null & )
    # wait for the scene: the world loaded and a colourful frame
    up=0
    while [ $(( $(date +%s) - t0 )) -lt 1500 ]; do
      sleep 10; shot "$OUT/probe.png"
      if toolbar_up "$OUT/probe.png"; then up=1; break; fi
      ps -eo args | grep -q "[H]eaven.exe" || break
      grep -aq "Unhandled" "$OUT/$tag.out" && break
    done
    if [ $up != 1 ]; then shot "$OUT/$tag-noscene.png"; wineserver -k >/dev/null 2>&1; res $mode "FAIL run=$run scene never rendered: $(grep -av fixme "$OUT/$tag.out" | tail -2 | tr '\n' ' ' | cut -c1-200)"; continue; fi
    load=$(( $(date +%s) - t0 )); sleep 5
    xdotool mousemove 54 44 click 1; t1=$(date +%s)
    done_=0; vals=""
    while [ $(( $(date +%s) - t1 )) -lt "$BENCH_TIMEOUT" ]; do
      sleep 10
      ps -eo args | grep -q "[H]eaven.exe" || { echo "Heaven.exe exited during the benchmark"; break; }
      grep -aq "Unhandled" "$OUT/$tag.out" && { echo "Heaven.exe crashed during the benchmark"; break; }
      shot "$OUT/probe.png"; vals=$(read_panel "$OUT/probe.png")
      [ -n "$vals" ] && { done_=1; break; }
    done
    wall=$(( $(date +%s) - t1 ))
    shot "$OUT/$tag-final.png"
    crashes=$(grep -ac "Unhandled\|err:seh\|Assertion failed" "$OUT/$tag.out")
    if [ $done_ = 1 ]; then
      set -- $vals; res $mode "run=$run fps=$1 min=$2 max=$3 score=$4 bench_wall=${wall}s load=${load}s crashes=$crashes"
    else
      res $mode "FAIL run=$run no result panel (exited or ${BENCH_TIMEOUT}s timeout) wall=${wall}s crashes=$crashes: $(grep -av fixme "$OUT/$tag.out" | tail -2 | tr '\n' ' ' | cut -c1-200)"
    fi
    wineserver -k >/dev/null 2>&1
  done
done
echo "HEAVEN_DONE fails=$fails"
[ "$fails" = 0 ]
