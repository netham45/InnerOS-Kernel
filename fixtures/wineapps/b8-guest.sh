#!/bin/bash
# fixtures/wineapps/b8-guest.sh SUBCOMMAND... - B8 guest side (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.10, 5.6 check 3), run INSIDE the Ubuntu guest as the session user by
# scripts/core-b8.py (and runnable by hand on any Ubuntu 24.04 box with Vulkan: B8_GPU_FILTER=llvmpipe selects lavapipe there).  The distribution's own Wine (wine64 9.0,
# a 64-bit-only prefix), the pinned DXVK and vkd3d-proton release DLLs (url + size + sha256 come from sources.lock.json through the environment), Xvfb only for Wine's process
# init and the D3D9 window: every program renders to an OFFSCREEN target on the Vulkan device named by B8_GPU_FILTER, and prints "D3Dxx_RESULT PASS frames=N distinct=N ...".
#   fetch      download the two release tarballs (cached), verify size + sha256, extract; prints B8_FETCH ok|FAIL ...
#   build      compile d3d9_test.c d3d11_test.c d3d12_test.c with mingw-w64 (x86_64) into $B8_DIR/bin
#   prefix     fresh Wine prefix ($B8_PREFIX, wineboot --init under Xvfb), the DXVK/vkd3d-proton x64 DLLs copied into its system32
#   gpu        print "B8_GPU index=<n> name=<deviceName>" for the first Vulkan device whose name contains B8_GPU_FILTER (nothing found: index=-1)
#   run NAME   d3d9|d3d11|d3d12: one program under timeout $B8_TIMEOUT; prints B8_RUN <name> rc=<n>, then the program output, then the DXVK/vkd3d logs; exit 0 = rc 0
#   gl         es2gears_wayland (else glxgears) for 5 s on $WAYLAND_DISPLAY: prints B8_GL frames=<n> (a diagnostic: never gating)
# Environment (all optional unless stated): B8_DIR (work dir, default $HOME/b8), B8_PREFIX ($HOME/.wine-b8), B8_DISPLAY (:77), B8_GPU_FILTER (Venus), B8_TIMEOUT (300), B8_CC,
# B8_DXVK_CONFIG (passed as DXVK_CONFIG), MESA_VK_WSI_DEBUG and VK_LOADER_DRIVERS_DISABLE (passed through to Vulkan), and for fetch: DXVK_URL DXVK_SHA256 DXVK_SIZE DXVK_VERSION VKD3D_URL VKD3D_SHA256 VKD3D_SIZE VKD3D_VERSION.
set -u
B8_DIR=${B8_DIR:-$HOME/b8}
B8_PREFIX=${B8_PREFIX:-$HOME/.wine-b8}
B8_DISPLAY=${B8_DISPLAY:-:77}
B8_GPU_FILTER=${B8_GPU_FILTER:-Venus}
B8_TIMEOUT=${B8_TIMEOUT:-300}
B8_CC=${B8_CC:-x86_64-w64-mingw32-gcc}
SRC=${B8_SRC:-$B8_DIR/src}
LOGS=$B8_DIR/logs
mkdir -p "$B8_DIR/bin" "$B8_DIR/dl" "$LOGS"

# Ubuntu's wine64 package ships /usr/lib/wine/wine64 (+ wineserver64); /usr/bin/wine is the wine32-or-wine64 wrapper and refuses without wine32
if command -v wine64 >/dev/null 2>&1; then WINE=$(command -v wine64); else WINE=/usr/lib/wine/wine64; fi
WINESERVER=/usr/lib/wine/wineserver64; [ -x "$WINESERVER" ] || WINESERVER=$(command -v wineserver)
export WINEPREFIX=$B8_PREFIX WINEARCH=win64 WINESERVER

x_ready() { [ -S "/tmp/.X11-unix/X${B8_DISPLAY#:}" ] || grep -q "@/tmp/.X11-unix/X${B8_DISPLAY#:}\$" /proc/net/unix 2>/dev/null; }
xvfb_up() {
  x_ready && return 0
  Xvfb "$B8_DISPLAY" -screen 0 1280x1024x24 -nolisten tcp > "$LOGS/xvfb.log" 2>&1 &
  XPID=$!
  for i in $(seq 1 100); do x_ready && return 0; sleep 0.2; done
  echo "B8_XVFB FAIL no X listener for $B8_DISPLAY: $(tail -2 "$LOGS/xvfb.log" | tr '\n' ' ')"; return 1
}
xvfb_down() { "$WINESERVER" -k >/dev/null 2>&1; [ -n "${XPID:-}" ] && kill "$XPID" 2>/dev/null; return 0; }

fetch_one() { # label url sha256 size version dest-dir-name
  local label=$1 url=$2 sha=$3 size=$4 ver=$5 dir=$6 file=$B8_DIR/dl/${2##*/}
  if [ -z "$url" ] || [ -z "$sha" ]; then echo "B8_FETCH FAIL $label: url/sha256 not supplied"; return 1; fi
  if [ ! -s "$file" ] || [ "$(sha256sum < "$file" | cut -d' ' -f1)" != "$sha" ]; then
    curl -fsSL --retry 3 --retry-delay 5 -o "$file" "$url" || { echo "B8_FETCH FAIL $label: curl $url"; return 1; }
  fi
  # the pin is the exact release: size and sha-256 of the downloaded bytes, checked after EVERY download (a cached file is re-verified too)
  [ "$(stat -c %s "$file")" = "$size" ] || { echo "B8_FETCH FAIL $label: size $(stat -c %s "$file") != $size"; return 1; }
  echo "$sha  $file" | sha256sum -c - >/dev/null || { echo "B8_FETCH FAIL $label: sha256 mismatch (got $(sha256sum < "$file" | cut -d' ' -f1), pinned $sha)"; return 1; }
  rm -rf "$B8_DIR/$dir" && case $file in
    *.tar.gz) tar -xzf "$file" -C "$B8_DIR" ;;
    *.tar.zst) tar --zstd -xf "$file" -C "$B8_DIR" ;;
    *) echo "B8_FETCH FAIL $label: unknown archive type"; return 1 ;;
  esac || { echo "B8_FETCH FAIL $label: extract"; return 1; }
  echo "B8_FETCH ok $label $ver sha256=$sha"
}

cmd_fetch() {
  local rc=0
  fetch_one dxvk "${DXVK_URL:-}" "${DXVK_SHA256:-}" "${DXVK_SIZE:-0}" "${DXVK_VERSION:-}" "dxvk-${DXVK_VERSION:-x}" || rc=1
  fetch_one vkd3d-proton "${VKD3D_URL:-}" "${VKD3D_SHA256:-}" "${VKD3D_SIZE:-0}" "${VKD3D_VERSION:-}" "vkd3d-proton-${VKD3D_VERSION:-x}" || rc=1
  return $rc
}

cmd_build() {
  local rc=0 n libs
  for n in d3d9 d3d11 d3d12; do
    case $n in d3d9) libs="-ld3d9" ;; d3d11) libs="-ld3d11 -ldxgi -ldxguid" ;; d3d12) libs="-ld3d12 -ldxgi -ldxguid" ;; esac
    rm -f "$B8_DIR/bin/${n}_test.exe"
    "$B8_CC" -O2 -Wall "$SRC/${n}_test.c" -o "$B8_DIR/bin/${n}_test.exe" $libs 2>&1 | grep -v "cast-function-type\|FARPROC\|GetProcAddress\|\^~*$\|~~~" | head -8
    if [ -s "$B8_DIR/bin/${n}_test.exe" ]; then echo "B8_BUILD ok $n"; else echo "B8_BUILD FAIL $n"; rc=1; fi
  done
  return $rc
}

cmd_prefix() {
  local sys=$B8_PREFIX/drive_c/windows/system32 d rc=0
  [ -d "$B8_DIR/dxvk-${DXVK_VERSION:-x}/x64" ] && [ -d "$B8_DIR/vkd3d-proton-${VKD3D_VERSION:-x}/x64" ] || { echo "B8_PREFIX FAIL: run fetch first"; return 1; }
  rm -rf "$B8_PREFIX"
  xvfb_up || return 1
  trap xvfb_down EXIT
  "$WINE" --version
  WINEDLLOVERRIDES="mscoree,mshtml=" WINEDEBUG=-all,+err timeout 900 "$WINE" wineboot --init > "$LOGS/wineboot.log" 2>&1 < /dev/null; echo "B8_PREFIX wineboot rc=$?"; tail -4 "$LOGS/wineboot.log"
  "$WINESERVER" -w
  # a crashing program must exit at once (status 5, text "Unhandled page fault"), not park in winedbg until the timeout
  "$WINE" reg add 'HKLM\Software\Microsoft\Windows NT\CurrentVersion\AeDebug' /v Debugger /t REG_SZ /d 'Z:\usr\bin\false' /f > /dev/null 2>&1
  "$WINE" reg add 'HKLM\Software\Microsoft\Windows NT\CurrentVersion\AeDebug' /v Auto /t REG_SZ /d 1 /f > /dev/null 2>&1
  "$WINESERVER" -w
  [ -d "$sys" ] || { echo "B8_PREFIX FAIL: no $sys"; tail -5 "$LOGS/wineboot.log"; return 1; }
  # x64 only: the prefix is 64-bit; the builtin (fake DLL) files are replaced by the release DLLs and every override below selects them
  for d in d3d9 d3d10core d3d11 dxgi; do cp --remove-destination "$B8_DIR/dxvk-${DXVK_VERSION:-x}/x64/$d.dll" "$sys/" || { echo "B8_PREFIX cp $d.dll failed: $(ls -l "$sys/$d.dll" 2>&1)"; rc=1; }; done
  for d in d3d12 d3d12core; do cp --remove-destination "$B8_DIR/vkd3d-proton-${VKD3D_VERSION:-x}/x64/$d.dll" "$sys/" || { echo "B8_PREFIX cp $d.dll failed: $(ls -l "$sys/$d.dll" 2>&1)"; rc=1; }; done
  (cd "$sys" && sha256sum d3d9.dll d3d10core.dll d3d11.dll dxgi.dll d3d12.dll d3d12core.dll)
  [ $rc = 0 ] && echo "B8_PREFIX ok" || echo "B8_PREFIX FAIL: dll copy"
  return $rc
}

cmd_gpu() {
  local out
  out=$(vulkaninfo --summary 2>&1 | awk -v f="$B8_GPU_FILTER" '/^GPU[0-9]+:/ { g = substr($1, 4) + 0 } /deviceName/ && index($0, f) { sub(/^[^=]*= */, ""); print "B8_GPU index=" g " name=" $0; found = 1; exit } END { if (!found) print "B8_GPU index=-1 name=none matched \"" f "\"" }')
  echo "$out"
  vulkaninfo --summary 2>&1 | grep -i "GPU[0-9]\|deviceName\|driverName\|apiVersion\|conformance" | head -24
  case $out in *index=-1*) return 1 ;; esac
}

cmd_run() {
  local name=$1 exe=$B8_DIR/bin/$1_test.exe idx rc out=$LOGS/$1.out
  [ -f "$exe" ] || { echo "B8_RUN $name rc=127 (no $exe)"; return 127; }
  idx=$(cmd_gpu | sed -n 's/^B8_GPU index=\(-\?[0-9]*\) .*/\1/p' | head -1)
  mkdir -p "$LOGS/dxvk-$name" "$LOGS/vkd3d-$name"; rm -f "$LOGS/dxvk-$name"/* "$LOGS/vkd3d-$name"/*
  xvfb_up || return 1
  trap xvfb_down EXIT
  # DXVK picks by device-name substring; vkd3d-proton takes the loader's device index (the index of the same device vulkaninfo printed)
  export DISPLAY=$B8_DISPLAY WINEDLLOVERRIDES="mscoree,mshtml=;d3d9,d3d10core,d3d11,dxgi,d3d12,d3d12core=n" WINEDEBUG=-all,+err
  export DXVK_FILTER_DEVICE_NAME=$B8_GPU_FILTER DXVK_LOG_LEVEL=info DXVK_LOG_PATH=$LOGS/dxvk-$name
  [ -n "${B8_DXVK_CONFIG:-}" ] && export DXVK_CONFIG=$B8_DXVK_CONFIG
  [ "${idx:--1}" -ge 0 ] 2>/dev/null && export VKD3D_VULKAN_DEVICE=$idx
  export VKD3D_DEBUG=warn VKD3D_LOG_FILE=$LOGS/vkd3d-$name/vkd3d.log
  timeout "$B8_TIMEOUT" "$WINE" "$exe" > "$out" 2>&1 < /dev/null; rc=$?
  echo "B8_RUN $name rc=$rc gpu_index=${idx:-none}"
  # the program's own lines (DXVK's console "info:" copy of its log is in the log files below)
  echo "--- $name program output"; grep -av '^info:' "$out" | head -c 8000
  echo "--- $name DXVK/vkd3d logs"
  for f in "$LOGS/dxvk-$name"/*.log "$LOGS/vkd3d-$name"/*.log; do [ -f "$f" ] || continue; echo "== $(basename "$f") $(wc -l < "$f") lines"; grep -i "venus\|device\|err\|fail\|unsupported\|missing\|lavapipe\|llvmpipe" "$f" | head -30; done
  return $rc
}

cmd_gl() {
  local bin out n
  for bin in es2gears_wayland es2gears_wayland.x86_64-linux-gnu glxgears glxgears.x86_64-linux-gnu; do command -v "$bin" >/dev/null 2>&1 && break; bin=; done
  [ -n "$bin" ] || { echo "B8_GL frames=-1 (no es2gears_wayland/glxgears installed)"; return 0; }
  out=$(timeout 7 "$bin" 2>&1 < /dev/null); echo "$out" | tail -4
  n=$(echo "$out" | sed -n 's/^\([0-9]*\) frames in.*/\1/p' | awk '{s += $1} END {print s + 0}')
  echo "B8_GL binary=$bin frames=$n renderer=$(echo "$out" | grep -i -m1 'GL_RENDERER\|renderer' | cut -c1-120)"
}

sub=${1:-}; shift || true
case $sub in
  fetch) cmd_fetch ;;
  build) cmd_build ;;
  prefix) cmd_prefix ;;
  gpu) cmd_gpu ;;
  run) cmd_run "${1:?run NAME}" ;;
  gl) cmd_gl ;;
  *) echo "usage: $0 fetch|build|prefix|gpu|run d3d9|d3d11|d3d12|gl" >&2; exit 2 ;;
esac
