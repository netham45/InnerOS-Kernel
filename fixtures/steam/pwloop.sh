#!/bin/bash
# pwloop.sh N "ENV=VAL ..." : N runs of `pwsh -Command ...` (PowerShell 7 x64 on stock Wine, apps prefix) with extra DOTNET_ environment; prints one line per run
# "run i rc=R <secs>s FAIL|ok: first error line".  The exercise (Parallel type-table load inside pwsh startup) fails intermittently on LKL, never natively.
export PATH=/opt/wine-wow64/bin:$PATH DISPLAY=:77 WINEPREFIX=$HOME/.wine-apps-w11 WINEDEBUG=-all WINEDLLOVERRIDES="mshtml="
Xvfb :77 -screen 0 1280x1024x24 -nolisten tcp >/dev/null 2>&1 & XP=$!
sleep 2
for i in $(seq 1 ${1:-4}); do
  t0=$(date +%s)
  env $2 timeout 200 script -qec "wine $HOME/pwsh7/pwsh.exe -NoProfile -NonInteractive -Command '(1..5).Count; \$PSVersionTable.PSVersion.ToString()'" /dev/null > /tmp/pw$i.raw 2>&1 < /dev/null; rc=$?
  txt=$(tr -d '\r' < /tmp/pw$i.raw | sed 's/\x1b\[[0-9;?]*[a-zA-Z]//g')
  if echo "$txt" | grep -q "^7\.4\.6"; then st=ok; else st=FAIL; fi
  echo "run $i rc=$rc $(( $(date +%s)-t0 ))s $st: $(echo "$txt" | grep -a -m1 -E 'Fatal|Internal|Exception|rror|Unhandled|cannot' | cut -c1-90)"
  WINEPREFIX=$HOME/.wine-apps-w11 wineserver -k; sleep 1
done
kill $XP
