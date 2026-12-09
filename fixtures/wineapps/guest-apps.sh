#!/bin/bash
# fixtures/wineapps/guest-apps.sh TARGET... - Windows-app stress targets under STOCK Wine 11 (WoW64 tarball /tmp/wine-wow64.tgz, stock Ubuntu packages), run INSIDE the
# guest (native Linux control VM and the LKL guest use the identical script). Targets: d3d9 d3d11 d3d12 dxvk11 7zip npp. Env: OUT (default /tmp/apps-out), SKIP_APT=1.
# Each target prints "APPS_RESULT <target> PASS|FAIL|SKIP detail" lines; exit 0 when no FAIL.
set -u
OUT=${OUT:-/tmp/apps-out}; mkdir -p "$OUT"; exec > >(tee -a "$OUT/apps.log") 2>&1
TARGETS=${*:-"d3d9 d3d11 dxvk11 7zip npp"}
echo "== wine apps targets='$TARGETS' $(date -u +%FT%TZ) kernel=$(uname -r) mem=$(free -m | awk '/Mem:/{print $2}')MB cpus=$(nproc)"
if [ "${SKIP_APT:-0}" != 1 ]; then
  export DEBIAN_FRONTEND=noninteractive
  aptq() { sudo -E apt-get install -y "$@" > "${OUT:-/tmp}/apt-install.log" 2>&1; local rc=$?; tail -2 "${OUT:-/tmp}/apt-install.log"; [ $rc = 0 ] || { echo "APT_INSTALL_FAILED rc=$rc"; exit 4; }; }   # a pipe into tail would hide apt's exit status
  sudo -E apt-get update -qq
  aptq xvfb xauth x11-utils xdotool imagemagick curl ca-certificates cabextract p7zip-full strace mingw-w64 gcc libgl1 libgl1-mesa-dri libglx-mesa0 mesa-vulkan-drivers libvulkan1 vulkan-tools fonts-liberation mono-mcs libmono-system-windows-forms4.0-cil libmono-system-drawing4.0-cil libmono-system-xml4.0-cil libmono-system-core4.0-cil 2>&1 | tail -1
  if [ "${WINEKIND:-w11}" = apt9 ]; then
    sudo dpkg --add-architecture i386; sudo -E apt-get update -qq
    aptq wine wine64 wine32:i386 libwine libwine:i386 libgl1:i386 libgl1-mesa-dri:i386 libglx-mesa0:i386 libvulkan1:i386 mesa-vulkan-drivers:i386
  else
    sudo mkdir -p /opt && sudo tar xzf /tmp/wine-wow64.tgz -C /opt
  fi
fi
# Ubuntu 24.04 has no dxvk package: use the unmodified upstream DXVK 2.5.3 release tarball (sha256 pinned).
DXVK_SHA=d8e6ef7d1168095165e1f8a98c7d5a4485b080467bb573d2a9ef3e3d79ea1eb8
if [ ! -d /opt/dxvk-2.5.3 ] && echo "$TARGETS" | grep -q dxvk11; then
  curl -fsSL -o /tmp/dxvk.tgz https://github.com/doitsujin/dxvk/releases/download/v2.5.3/dxvk-2.5.3.tar.gz && echo "$DXVK_SHA  /tmp/dxvk.tgz" | sha256sum -c - && sudo tar xzf /tmp/dxvk.tgz -C /opt
fi
[ "${WINEKIND:-w11}" = apt9 ] || export PATH=/opt/wine-wow64/bin:$PATH
export DISPLAY=:77 WINEPREFIX=$HOME/.wine-apps-w11 WINEDLLOVERRIDES="mscoree,mshtml=" WINEDEBUG=${WINEDEBUG:--all,+err}
rm -rf "$WINEPREFIX"
Xvfb :77 -screen 0 1280x1024x24 -nolisten tcp +extension GLX > "$OUT/xvfb.log" 2>&1 & XPID=$!
for i in $(seq 1 50); do [ -S /tmp/.X11-unix/X77 ] && break; sleep 0.2; done
trap 'wineserver -k >/dev/null 2>&1; kill $XPID 2>/dev/null' EXIT
wine --version | tee "$OUT/wine-version.txt"
timeout 900 wine wineboot --init > "$OUT/wineboot.log" 2>&1 < /dev/null; echo "wineboot rc=$?"; wineserver -w
glxinfo -B 2>/dev/null | grep -E "renderer|OpenGL version" | tee "$OUT/glxinfo.txt" || echo "(no glxinfo)"
vulkaninfo --summary 2>/dev/null | grep -E "deviceName|apiVersion|driverName" | head -4 | tee "$OUT/vulkaninfo.txt" || echo "(no vulkaninfo)"
HERE=/tmp/wineapps; cd "$HERE" || exit 2
fails=0
res() { echo "APPS_RESULT $1 $2 $3"; [ "$2" = FAIL ] && fails=$((fails+1)); }
shot() { import -display :77 -window root "$OUT/$1.png" 2>/dev/null; }
pe_machine() { od -An -tx2 -j $(( $(od -An -tu4 -j60 -N4 "$1") + 4 )) -N2 "$1" | tr -d ' '; }

build() { # name -> $name64.exe $name32.exe
  x86_64-w64-mingw32-gcc -O2 "$1.c" -o "$1-x64.exe" $2 2>&1 | head -3
  i686-w64-mingw32-gcc -O2 "$1.c" -o "$1-x86.exe" $2 2>&1 | head -3
}
run_exe() { # exe tag
  timeout 180 wine "$1" > "$OUT/$2.out" 2>&1 < /dev/null; local rc=$?; cat "$OUT/$2.out" | grep -E "D3D|adapter|RESULT" | head -6; echo "$2 rc=$rc"; return $rc
}

for t in $TARGETS; do
  echo "== target $t"
  case $t in
    d3d9|d3d11)
      n=${t}_test; build $n "-l$( [ $t = d3d9 ] && echo d3d9 || echo 'd3d11 -ldxgi -ldxguid' )"
      for a in x64 x86; do
        [ -f $n-$a.exe ] || { res "$t-$a" FAIL "build failed"; continue; }
        if run_exe $n-$a.exe $t-$a && grep -q "_RESULT PASS" "$OUT/$t-$a.out"; then res "$t-$a" PASS "$(grep -E 'adapter' "$OUT/$t-$a.out" | head -1)"; else res "$t-$a" FAIL "$(tail -2 "$OUT/$t-$a.out" | tr '\n' ' ' | cut -c1-200)"; fi
      done ;;
    d3d12)
      vulkaninfo --json > "$OUT/vulkaninfo.json" 2> "$OUT/vulkaninfo-json.err"; echo "vulkaninfo --json rc=$?"
      n=d3d12_test
      x86_64-w64-mingw32-gcc -O2 "$n.c" -o "$n-x64.exe" -ld3d12 -ldxgi -ldxguid > "$OUT/d3d12-build.out" 2>&1
      if [ ! -f "$n-x64.exe" ]; then res d3d12 FAIL "build failed: $(tail -3 "$OUT/d3d12-build.out" | tr '\n' ' ' | cut -c1-200)"; continue; fi
      if run_exe "$n-x64.exe" d3d12-x64 && grep -q "D3D12_RESULT PASS" "$OUT/d3d12-x64.out"; then
        res d3d12 PASS "$(grep -E 'D3D12 adapter:' "$OUT/d3d12-x64.out" | head -1)"
      else
        res d3d12 FAIL "$(tail -2 "$OUT/d3d12-x64.out" | tr '\n' ' ' | cut -c1-200)"
      fi ;;
    dxvk11)
      dir=/opt/dxvk-2.5.3/x64; dir32=/opt/dxvk-2.5.3/x32
      if [ ! -f "$dir/d3d11.dll" ]; then res dxvk11 SKIP "dxvk 2.5.3 tarball unavailable"; continue; fi
      for dll in d3d11 dxgi d3d10core; do [ -f "$dir/$dll.dll" ] && cp "$dir/$dll.dll" "$WINEPREFIX/drive_c/windows/system32/"; [ -n "$dir32" ] && [ -f "$dir32/$dll.dll" ] && cp "$dir32/$dll.dll" "$WINEPREFIX/drive_c/windows/syswow64/"; done
      for dll in d3d11 dxgi d3d10core; do wine reg add 'HKCU\Software\Wine\DllOverrides' /v $dll /d native /f >/dev/null 2>&1; done
      n=d3d11_test; [ -f $n-x64.exe ] || build $n "-ld3d11 -ldxgi -ldxguid"
      for a in x64 x86; do
        [ -f $n-$a.exe ] || continue
        if [ $a = x86 ] && [ -z "$dir32" ]; then res "dxvk11-$a" SKIP "no 32-bit dxvk dlls"; continue; fi
        if run_exe $n-$a.exe dxvk11-$a && grep -q "_RESULT PASS" "$OUT/dxvk11-$a.out"; then res "dxvk11-$a" PASS "$(grep -E 'adapter' "$OUT/dxvk11-$a.out" | head -1)"; else res "dxvk11-$a" FAIL "$(tail -2 "$OUT/dxvk11-$a.out" | tr '\n' ' ' | cut -c1-200)"; fi
      done
      for dll in d3d11 dxgi d3d10core; do wine reg delete 'HKCU\Software\Wine\DllOverrides' /v $dll /f >/dev/null 2>&1; done ;;
    7zip)
      [ -s 7z-setup.exe ] || curl -fsSL -o 7z-setup.exe https://www.7-zip.org/a/7z2409.exe
      echo "7z installer machine=0x$(pe_machine 7z-setup.exe) sha256=$(sha256sum 7z-setup.exe | cut -c1-16)"
      timeout 300 wine 7z-setup.exe /S /D='C:\7zx86' > "$OUT/7z-install.log" 2>&1 < /dev/null; wineserver -w
      Z="$WINEPREFIX/drive_c/7zx86"; ls "$Z" 2>/dev/null | head -5
      if [ ! -f "$Z/7z.exe" ]; then res 7zip FAIL "installer produced no 7z.exe"; continue; fi
      echo "7z.exe machine=0x$(pe_machine "$Z/7z.exe")"
      mkdir -p t7 && head -c 3000000 /dev/urandom > t7/a.bin && seq 1 50000 > t7/b.txt && (cd t7 && sha256sum a.bin b.txt > ../t7.sums)
      timeout 120 wine "$Z/7z.exe" a -mx=3 t7.7z t7 > "$OUT/7z-a.out" 2>&1 < /dev/null; ra=$?
      rm -rf t7x && mkdir t7x && timeout 120 wine "$Z/7z.exe" x -y -ot7x t7.7z > "$OUT/7z-x.out" 2>&1 < /dev/null; rx=$?
      (cd t7x/t7 && sha256sum -c ../../t7.sums > "$OUT/7z-verify.out" 2>&1); rv=$?
      ( timeout 60 wine "$Z/7zFM.exe" > "$OUT/7zfm.out" 2>&1 < /dev/null & ); sleep 20; shot 7zfm; wineserver -k >/dev/null 2>&1
      if [ $ra = 0 ] && [ $rx = 0 ] && [ $rv = 0 ]; then res 7zip PASS "add rc 0, extract rc 0, sha256 verified; 7zFM screenshot 7zfm.png"; else res 7zip FAIL "a=$ra x=$rx verify=$rv"; fi ;;
    mono)
      # .NET through wine-mono (stock wine-mono MSI matching this Wine: 10.4.1) running a mcs-built WinForms + runtime workout (winforms_test.cs)
      [ -s wine-mono.msi ] || curl -fsSL -o wine-mono.msi https://dl.winehq.org/wine/wine-mono/10.4.1/wine-mono-10.4.1-x86.msi
      WINEDLLOVERRIDES="mshtml=" timeout 600 wine msiexec /i 'Z:\tmp\wineapps\wine-mono.msi' /qn > "$OUT/mono-install.log" 2>&1 < /dev/null; wineserver -w
      [ -d "$WINEPREFIX/drive_c/windows/mono/mono-2.0" ] || { res mono FAIL "wine-mono not installed: $(tail -2 "$OUT/mono-install.log" | tr '\n' ' ')"; continue; }
      mcs -target:exe -r:System.Windows.Forms.dll -r:System.Drawing.dll -r:System.Core.dll -r:System.Xml.dll -out:winforms_test.exe winforms_test.cs 2>&1 | head -5
      ( WINEDLLOVERRIDES="mshtml=" timeout 300 wine winforms_test.exe 'Z:\tmp\apps-out' > "$OUT/mono.out" 2>&1 < /dev/null & ); sleep 45; shot mono-form
      for i in $(seq 1 60); do grep -q "DOTNET_RESULT" "$OUT/mono.out" 2>/dev/null && break; sleep 5; done; wineserver -k >/dev/null 2>&1
      cat "$OUT/mono.out" | grep -E "^(ok|FAIL|runtime|DOTNET_RESULT)" | head -30
      if grep -q "DOTNET_RESULT PASS" "$OUT/mono.out"; then res mono PASS "$(grep -E '^runtime' "$OUT/mono.out" | head -1)"; else res mono FAIL "$(grep -E 'FAIL|DOTNET_RESULT' "$OUT/mono.out" | head -3 | tr '\n' ' ' | cut -c1-200)"; fi ;;
    pwsh)
      # PowerShell 7 x64 (self-contained .NET 8): official release zip.  Needs Wine's builtin mscoree (IL-only assemblies fail with "Module not found" if it is overridden off, as the other targets do)
      [ -s pwsh.zip ] || curl -fsSL -o pwsh.zip https://github.com/PowerShell/PowerShell/releases/download/v7.4.6/PowerShell-7.4.6-win-x64.zip
      rm -rf "$HOME/pwsh7" && mkdir -p "$HOME/pwsh7" && 7z x -y -o"$HOME/pwsh7" pwsh.zip > /dev/null
      echo "pwsh.exe machine=0x$(pe_machine "$HOME/pwsh7/pwsh.exe")"
      cat > pwsh-test.ps1 <<'PS1'
$ErrorActionPreference = 'Stop'
"PSVersion=" + $PSVersionTable.PSVersion + " OS=" + $PSVersionTable.OS
$s = (1..200000 | Measure-Object -Sum).Sum; if ($s -ne 20000100000) { throw "sum $s" }
$j = @{a=1;b=@(1,2,3);c='x'} | ConvertTo-Json -Compress; if ($j -notmatch '"a":1') { throw "json $j" }
$o = $j | ConvertFrom-Json; if ($o.b.Count -ne 3) { throw "roundtrip" }
$n = (Get-ChildItem 'C:\windows' -Recurse -File -ErrorAction SilentlyContinue | Measure-Object).Count; if ($n -lt 100) { throw "gci $n" }
$job = Start-ThreadJob -ScriptBlock { 1..1000 | ForEach-Object { $_ * 2 } | Measure-Object -Sum } 2>$null
if ($job) { $r = $job | Wait-Job | Receive-Job; if ($r.Sum -ne 1001000) { throw "threadjob" } }
$h = (Get-FileHash -Algorithm SHA256 -InputStream ([IO.MemoryStream]::new([byte[]](1..255)))).Hash; if ($h.Length -ne 64) { throw "hash" }
try { $c = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0); $c.Start(); $p = $c.LocalEndpoint.Port; $t = [Net.Sockets.TcpClient]::new('127.0.0.1', $p); $a = $c.AcceptTcpClient(); $t.Close(); $a.Close(); $c.Stop(); "tcp loopback ok" } catch { throw "tcp: $_" }
$web = try { (Invoke-WebRequest -UseBasicParsing -TimeoutSec 60 https://www.python.org/).StatusCode } catch { "web failed: $_" }
"web=$web"
"PWSH_OK"
PS1
      # pwsh's ConsoleHost needs a console: without one it dies with a NullReferenceException (exit 0, no output); a pty from script(1) gives Wine one
      WINEDLLOVERRIDES="mshtml=" timeout 900 script -qec "wine \"$HOME/pwsh7/pwsh.exe\" -NoProfile -NonInteractive -File 'Z:\\tmp\\wineapps\\pwsh-test.ps1'" /dev/null > "$OUT/pwsh.raw" 2>&1 < /dev/null; rc=$?; wineserver -k >/dev/null 2>&1
      sed 's/\x1b\[[0-9;?]*[a-zA-Z]//g; s/\x1b\][^\a]*\a//g' "$OUT/pwsh.raw" | tr -d '\r' > "$OUT/pwsh.out"
      cat "$OUT/pwsh.out" | head -20
      if grep -q "^PWSH_OK" "$OUT/pwsh.out"; then res pwsh PASS "rc=$rc $(grep -E '^PSVersion' "$OUT/pwsh.out" | head -1)"; else res pwsh FAIL "rc=$rc $(tail -3 "$OUT/pwsh.out" | tr '\n' ' ' | cut -c1-220)"; fi ;;
    python)
      # official python.org 64-bit installer + pip install of a package with a native wheel (numpy cp312 win_amd64) + a native-extension workout
      [ -s python-setup.exe ] || curl -fsSL -o python-setup.exe https://www.python.org/ftp/python/3.12.7/python-3.12.7-amd64.exe
      echo "python installer machine=0x$(pe_machine python-setup.exe) sha256=$(sha256sum python-setup.exe | cut -c1-16)"
      timeout 900 wine python-setup.exe /quiet InstallAllUsers=0 'TargetDir=C:\Python312' Include_launcher=0 Include_test=0 Include_doc=0 AssociateFiles=0 Shortcuts=0 > "$OUT/python-install.log" 2>&1 < /dev/null; wineserver -w
      PY="$WINEPREFIX/drive_c/Python312/python.exe"
      if [ ! -f "$PY" ]; then res python FAIL "installer produced no python.exe: $(tail -2 "$OUT/python-install.log" | tr '\n' ' ' | cut -c1-200)"; continue; fi
      timeout 900 wine "$PY" -m pip install --no-input --disable-pip-version-check numpy > "$OUT/pip.out" 2>&1 < /dev/null; rcp=$?; tail -3 "$OUT/pip.out"
      cat > py-test.py <<'PY1'
import sys, platform, ctypes, sqlite3, ssl, hashlib, zlib, struct, threading, socket, urllib.request
print("python", sys.version.split()[0], platform.machine(), "ctypes.windll" , hasattr(ctypes, "windll"))
import numpy as np
a = np.arange(1_000_000, dtype=np.float64); b = (a * 2.0 + 1.0)
assert abs(float(b.sum()) - (1_000_000*999_999 + 1_000_000)) < 1e-3, b.sum()
m = np.random.default_rng(1).random((300, 300)); x = m @ m
assert x.shape == (300, 300) and np.isfinite(x).all()
w, v = np.linalg.eigh(m + m.T); assert w.shape == (300,)
print("numpy", np.__version__, "ok")
ctypes.windll.kernel32.GetTickCount.restype = ctypes.c_uint32; assert ctypes.windll.kernel32.GetTickCount() > 0
c = sqlite3.connect(":memory:"); c.execute("create table t(a)"); c.executemany("insert into t values(?)", [(i,) for i in range(1000)]); assert c.execute("select sum(a) from t").fetchone()[0] == 499500
assert len(hashlib.sha256(b"x" * 100000).hexdigest()) == 64 and zlib.decompress(zlib.compress(b"y" * 5000)) == b"y" * 5000
srv = socket.socket(); srv.bind(("127.0.0.1", 0)); srv.listen(1); p = srv.getsockname()[1]
def echo():
    cn, _ = srv.accept(); cn.sendall(cn.recv(100)); cn.close()
t = threading.Thread(target=echo); t.start(); cl = socket.create_connection(("127.0.0.1", p)); cl.sendall(b"ping"); assert cl.recv(10) == b"ping"; t.join()
try:
    n = len(urllib.request.urlopen("https://pypi.org/simple/pip/", timeout=60).read()); print("https ok", n)
except Exception as e:
    print("https failed", e)
print("PYTHON_OK")
PY1
      timeout 600 wine "$PY" py-test.py > "$OUT/python.out" 2>&1 < /dev/null; rc=$?; wineserver -k >/dev/null 2>&1
      cat "$OUT/python.out" | head -15
      if [ $rcp = 0 ] && grep -q "^PYTHON_OK" "$OUT/python.out"; then res python PASS "pip install numpy rc 0; $(grep -E '^numpy' "$OUT/python.out" | head -1)"; else res python FAIL "pip rc=$rcp run rc=$rc $(tail -3 "$OUT/python.out" | tr '\n' ' ' | cut -c1-200)"; fi ;;
    tcptable)
      for a in x64 x86; do
        if [ $a = x64 ]; then x86_64-w64-mingw32-gcc -O2 tcptable_test.c -o tcptable-$a.exe -liphlpapi -lws2_32 2>&1 | head -3; else i686-w64-mingw32-gcc -O2 tcptable_test.c -o tcptable-$a.exe -liphlpapi -lws2_32 2>&1 | head -3; fi
        [ -f tcptable-$a.exe ] || { res tcptable-$a FAIL "build failed"; continue; }
        timeout 120 wine tcptable-$a.exe > "$OUT/tcptable-$a.out" 2>&1 < /dev/null; cat "$OUT/tcptable-$a.out" | head -4
        if grep -q "TCPTABLE_RESULT PASS" "$OUT/tcptable-$a.out"; then res tcptable-$a PASS "$(head -1 "$OUT/tcptable-$a.out")"; else res tcptable-$a FAIL "$(head -2 "$OUT/tcptable-$a.out" | tr '\n' ' ' | cut -c1-200)"; fi
      done ;;
    dx9game)
      # Win32 x86 DirectX 9 demo for 5 minutes: Unigine Heaven 4.0 (32-bit Heaven.exe, -video_app direct3d9 through wined3d on llvmpipe), free installer from assets.unigine.com
      [ -s heaven-setup.exe ] || curl -fsSL -A 'Mozilla/5.0' -o heaven-setup.exe https://assets.unigine.com/d/Unigine_Heaven-4.0.exe
      echo "heaven installer sha256=$(sha256sum heaven-setup.exe | cut -c1-16)"
      timeout 900 wine heaven-setup.exe /VERYSILENT /SP- /SUPPRESSMSGBOXES /NORESTART '/DIR=C:\Heaven' > "$OUT/heaven-install.log" 2>&1 < /dev/null; wineserver -w
      HV="$WINEPREFIX/drive_c/Heaven/bin"; [ -f "$HV/Heaven.exe" ] || { res dx9game FAIL "installer produced no Heaven.exe"; continue; }
      echo "Heaven.exe machine=0x$(pe_machine "$HV/Heaven.exe")"
      cd "$HV"; ( WINEDEBUG=err+all timeout 1800 wine Heaven.exe -video_app direct3d9 -sound_app null -data_path ../ -engine_config ../data/heaven_4.0.cfg -system_script heaven/unigine.cpp -video_mode -1 -video_width 640 -video_height 480 -video_fullscreen 0 -video_multisample 0 -extern_define RELEASE,LANGUAGE_EN,QUALITY_LOW,TESSELLATION_DISABLED -extern_plugin GPUMonitor > "$OUT/heaven.out" 2>&1 < /dev/null & ); cd "$HERE"
      # wait for the scene (a rendered, colourful frame), then watch 300 s of rendering
      t0=$(date +%s); started=0
      while [ $(( $(date +%s) - t0 )) -lt 1500 ]; do
        sleep 15; shot dx9-probe; c=$(identify -format %k "$OUT/dx9-probe.png" 2>/dev/null || echo 0)
        if grep -aq "world_load" "$OUT/heaven.out" && [ "${c:-0}" -gt 3000 ]; then started=1; break; fi
      done
      if [ $started != 1 ]; then wineserver -k >/dev/null 2>&1; res dx9game FAIL "scene never rendered in 1500 s: $(grep -av 'fixme' "$OUT/heaven.out" | tail -2 | tr '\n' ' ' | cut -c1-200)"; continue; fi
      echo "scene up after $(( $(date +%s) - t0 )) s"; xdotool key F9 2>/dev/null
      t1=$(date +%s); n=0; distinct=""; alive=1
      while [ $(( $(date +%s) - t1 )) -lt 300 ]; do
        sleep 10; shot dx9-last; n=$((n+1)); h=$(md5sum < "$OUT/dx9-last.png" | cut -c1-12); distinct="$distinct $h"
        [ $((n % 6)) = 0 ] && cp "$OUT/dx9-last.png" "$OUT/dx9-t$(( $(date +%s) - t1 )).png"
        ps -eo args | grep -q "[H]eaven.exe" || { alive=0; break; }
      done
      nd=$(echo $distinct | tr ' ' '\n' | sort -u | wc -l); crashes=$(grep -ac "Unhandled" "$OUT/heaven.out")
      wineserver -k >/dev/null 2>&1; echo "samples=$n distinct=$nd alive=$alive crashes=$crashes"
      if [ $alive = 1 ] && [ "$nd" -ge 8 ] && [ "$crashes" = 0 ]; then res dx9game PASS "Heaven 4.0 x86 D3D9 ran 300 s: $n samples, $nd distinct frames, no crash"; else res dx9game FAIL "alive=$alive distinct=$nd/$n crashes=$crashes"; fi ;;
    npp)
      [ -s npp-setup.exe ] || curl -fsSL -o npp-setup.exe https://github.com/notepad-plus-plus/notepad-plus-plus/releases/download/v8.7.5/npp.8.7.5.Installer.exe
      echo "npp installer machine=0x$(pe_machine npp-setup.exe) sha256=$(sha256sum npp-setup.exe | cut -c1-16)"
      timeout 400 wine npp-setup.exe /S > "$OUT/npp-install.log" 2>&1 < /dev/null; wineserver -w
      N="$WINEPREFIX/drive_c/Program Files (x86)/Notepad++/notepad++.exe"
      if [ ! -f "$N" ]; then res npp FAIL "installer produced no notepad++.exe"; continue; fi
      echo "notepad++.exe machine=0x$(pe_machine "$N")"
      printf 'hello from notepad++ on wine on lkl\nline 2\n' > hello.txt
      ( timeout 90 wine "$N" -multiInst -nosession 'Z:\tmp\wineapps\hello.txt' > "$OUT/npp.out" 2>&1 < /dev/null & ); sleep 25; shot npp
      titles=$(xdotool search --onlyvisible --name . 2>/dev/null | while read w; do xdotool getwindowname $w; done | tr '\n' '|')
      echo "windows: $titles"; wineserver -k >/dev/null 2>&1
      if echo "$titles" | grep -qi "notepad++"; then res npp PASS "window up ($titles) screenshot npp.png"; else res npp FAIL "no Notepad++ window: $titles"; fi ;;
  esac
done
echo "APPS_DONE fails=$fails"
[ "$fails" = 0 ]
