#!/bin/bash
# w32cdp.sh N : i386 Firefox 160 (os=win build) on the stock unpatched wine-11.0 WoW64: headless start with the Remote Agent on 127.0.0.1:9222; success = the agent answers an HTTP request (any status) within 80 s; then the process is killed (wineserver -k).
export WINEPREFIX=$HOME/.wine-wow64 PATH=/opt/wine-wow64/bin:$PATH WINEDLLOVERRIDES="mscoree,mshtml=" WINEDEBUG=err+all
D="$WINEPREFIX/drive_c/Program Files (x86)/Mozilla Firefox"
mkdir -p /tmp/cdp; : > /tmp/cdp/rate.out
for i in $(seq 1 ${1:-5}); do
  wineserver -k 2>/dev/null; sleep 2; rm -rf /tmp/ffprofile; mkdir -p /tmp/ffprofile; cp /tmp/ffprofile-user.js /tmp/ffprofile/user.js
  s=$(date +%s); (timeout 100 xvfb-run -a wine "$D/firefox.exe" --headless --no-remote --profile Z:\\tmp\\ffprofile --remote-debugging-port 9222 about:blank > /tmp/cdp/f-$i.log 2>&1 < /dev/null &)
  code=000; for t in $(seq 1 80); do sleep 1; code=$(curl -s -m 2 -o /dev/null -w '%{http_code}' http://127.0.0.1:9222/json/version 2>/dev/null); [ "$code" != "000" ] && break; done
  echo "run $i http=$code after $(( $(date +%s)-s ))s pf=$(grep -a -c 'Unhandled page fault' /tmp/cdp/f-$i.log) abort=$(grep -a -c 'ABORT' /tmp/cdp/f-$i.log)" >> /tmp/cdp/rate.out
  wineserver -k 2>/dev/null; sleep 3
done
echo finished >> /tmp/cdp/rate.out
