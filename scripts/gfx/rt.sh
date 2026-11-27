#!/bin/bash
# rt.sh NAME[,NAME...] [OUTDIR]   (run as the unprivileged user gfx; NAME: go | python | pg | node | java | all-rt)
# Language-runtime / test-suite bug hunt (signals, futexes, threads, mmap, timers), identical natively (pivot_root into the gfx image) and on LKL.  Offline data: /opt/rt (scripts/gfx/install-rt.sh).
# Every workload writes OUTDIR/NAME/{*.log,results.txt,result.txt}: results.txt = sorted `<test> <status>` lines (the pass/fail set that is diffed native vs LKL), result.txt = timings + the last line
# `NAME: done fail=N` (this hunt records sets; it never judges a run by an exit code).  Tunables from /tmp/gfx-env: GO_TIMEOUT, PY_TIMEOUT, PG_BENCH_SECONDS, MC_SECONDS, MC_BOTS.
set -u
[ -f /tmp/gfx-env ] && . /tmp/gfx-env
export PATH=$PATH:/usr/sbin:/sbin HOME=${HOME:-/home/gfx}
OUT=${2:-/tmp/gfx-out}
WORK=/tmp/rt-work; mkdir -p "$WORK"
fin() { local name=$1 n=$2; echo "$name: done fail=$n" | tee -a "$D/result.txt"; }
secs() { echo $((SECONDS - $1)); }

w_go() {
  D=$OUT/go; mkdir -p "$D"; : > "$D/result.txt"
  export GOCACHE=$WORK/gocache GOTMPDIR=$WORK/gotmp GOFLAGS=-mod=mod GOPATH=$WORK/gopath; rm -rf "$GOCACHE" "$GOTMPDIR"; mkdir -p "$GOCACHE" "$GOTMPDIR"
  go version > "$D/version.txt" 2>&1; echo "cpus=$(nproc)" >> "$D/result.txt"
  local t0=$SECONDS
  timeout "${GO_TIMEOUT:-9000}" go test -short std > "$D/go.log" 2>&1; local rc=$?
  echo "go test -short std rc=$rc seconds=$(secs $t0)" >> "$D/result.txt"
  grep -E '^(ok|FAIL|---)' "$D/go.log" | awk '$1=="ok"{print $2" ok"} $1=="FAIL"&&NF>=2&&$2!~/^\(/{print $2" FAIL"} $1=="---"{print $3" "$2}' | sort -u > "$D/results.txt"
  fin go "$(grep -c ' FAIL$' "$D/results.txt")"
}

w_python() {
  D=$OUT/python; mkdir -p "$D"; : > "$D/result.txt"
  python3 --version > "$D/version.txt" 2>&1; echo "cpus=$(nproc)" >> "$D/result.txt"
  cd "$WORK"; rm -f "$D/junit.xml"
  local t0=$SECONDS
  timeout "${PY_TIMEOUT:-9000}" python3 -m test -j2 --timeout 900 -i test_no_memory -i test_recursion_normalizing_with_no_memory --junit-xml "$D/junit.xml" -x test_tcl test_tkinter test_ttk test_idle test_turtle test_turtledemo > "$D/regrtest.log" 2>&1; local rc=$?
  echo "regrtest rc=$rc seconds=$(secs $t0)" >> "$D/result.txt"
  python3 - "$D" <<'P' || true
import sys, xml.etree.ElementTree as ET
d = sys.argv[1]; rows = []
try:
    for tc in ET.parse(d + '/junit.xml').getroot().iter('testcase'):
        st = 'ok'
        for k in tc:
            if k.tag in ('failure', 'error'): st = 'FAIL'
            elif k.tag == 'skipped' and st == 'ok': st = 'skip'
        rows.append('%s.%s %s' % (tc.get('classname'), tc.get('name'), st))
except Exception as e:
    rows.append('junit-unreadable %s' % e)
open(d + '/results.txt', 'w').write('\n'.join(sorted(set(rows))) + '\n')
P
  grep -E '^(==|Total|Tests result|[0-9]+ tests? (failed|skipped|OK))|^test_.*(failed|crashed)' "$D/regrtest.log" | tail -30 >> "$D/result.txt"
  # test files that failed/crashed/timed out (no junit testcase may exist for them): the `N tests failed:` block of the final summary
  awk '/^[0-9]+ tests? failed:/{f=1; next} f&&/^$/{f=0} f{for(i=1;i<=NF;i++) print "FILE."$i" FAIL"}' "$D/regrtest.log" >> "$D/results.txt"; sort -u -o "$D/results.txt" "$D/results.txt"
  gzip -f "$D/junit.xml" 2>/dev/null
  fin python "$(grep -c ' FAIL$' "$D/results.txt")"
}

w_pg() {
  D=$OUT/pg; mkdir -p "$D"; : > "$D/result.txt"
  local src=/opt/rt/postgresql-16.4 inst=/opt/rt/pg-inst
  echo "cpus=$(nproc)" >> "$D/result.txt"
  cd $src && rm -f src/test/regress/regression.out src/test/regress/regression.diffs
  local t0=$SECONDS
  timeout 7200 make check > "$D/check.log" 2>&1; local rc=$?
  echo "make check rc=$rc seconds=$(secs $t0)" >> "$D/result.txt"
  cp src/test/regress/regression.out "$D/" 2>/dev/null; cp src/test/regress/regression.diffs "$D/" 2>/dev/null
  awk '/^(ok|not ok|test)/' "$D/check.log" | sed -E 's/^ok +[0-9]+ +[-+] +([^ ]+) +[0-9]+ ms.*/\1 ok/; s/^not ok +[0-9]+ +[-+] +([^ ]+) +[0-9]+ ms.*/\1 FAIL/; s/^test +([^ ]+) +\.\.\. ok.*/\1 ok/; s/^test +([^ ]+) +\.\.\. FAILED.*/\1 FAIL/' | sort -u > "$D/results.txt"
  # pgbench on a fresh cluster
  local pd=$WORK/pgdata; rm -rf "$pd"; $inst/bin/initdb -D "$pd" -A trust > "$D/initdb.log" 2>&1
  printf "port=5543\nunix_socket_directories='%s'\nlisten_addresses='127.0.0.1'\nshared_buffers=64MB\nmax_connections=50\nfsync=on\n" "$WORK" >> "$pd/postgresql.conf"
  $inst/bin/pg_ctl -D "$pd" -l "$D/server.log" -w -t 120 start > "$D/pgctl.log" 2>&1
  $inst/bin/createdb -h 127.0.0.1 -p 5543 bench >> "$D/pgctl.log" 2>&1
  local b=${PG_BENCH_SECONDS:-60}
  $inst/bin/pgbench -h 127.0.0.1 -p 5543 -i -s 5 bench > "$D/pgbench-init.log" 2>&1; echo "pgbench-init rc=$?" >> "$D/result.txt"
  $inst/bin/pgbench -h 127.0.0.1 -p 5543 -c 8 -j 2 -T "$b" -P 15 bench > "$D/pgbench-tpcb.log" 2>&1; echo "pgbench-tpcb rc=$? $(grep -E '^(tps|number of failed)' "$D/pgbench-tpcb.log" | tr '\n' ' ')" >> "$D/result.txt"
  $inst/bin/pgbench -h 127.0.0.1 -p 5543 -S -c 8 -j 2 -T "$((b/2))" bench > "$D/pgbench-select.log" 2>&1; echo "pgbench-select rc=$? $(grep -E '^tps' "$D/pgbench-select.log" | tr '\n' ' ')" >> "$D/result.txt"
  $inst/bin/pg_ctl -D "$pd" -m fast -w stop >> "$D/pgctl.log" 2>&1; echo "pg_ctl stop rc=$?" >> "$D/result.txt"
  grep -ciE 'terminated by signal|PANIC|could not|FATAL' "$D/server.log" | sed 's/^/server.log errors: /' >> "$D/result.txt"
  { grep -E '^(tps|number of transactions actually processed|number of failed)' "$D"/pgbench-*.log | sed 's#.*/##'; } > "$D/pgbench-summary.txt"
  fin pg "$(grep -c ' FAIL$' "$D/results.txt")"
}

w_node() {
  D=$OUT/node; mkdir -p "$D"; : > "$D/result.txt"
  node --version > "$D/version.txt" 2>&1; echo "cpus=$(nproc)" >> "$D/result.txt"
  cd /opt/rt/node-v18.19.1
  local t0=$SECONDS
  timeout 7200 python3 tools/test.py -J --shell=/usr/bin/node --timeout=120 -p tap \
     'parallel/test-timers-*' 'parallel/test-child-process-*' 'parallel/test-worker-*' 'parallel/test-async-hooks-*' 'parallel/test-signal-*' 'parallel/test-process-*' \
     'parallel/test-cluster-*' 'parallel/test-net-*' 'parallel/test-fs-*' 'parallel/test-stream-*' 'parallel/test-http-*' 'parallel/test-event*' 'parallel/test-vm-*' 'parallel/test-zlib-*' > "$D/node.tap" 2>&1; local rc=$?
  echo "node tools/test.py rc=$rc seconds=$(secs $t0)" >> "$D/result.txt"
  grep -E '^(not )?ok ' "$D/node.tap" | sed -E 's/^ok [0-9]+ ([^ ]+).*# SKIP.*/\1 skip/; s/^ok [0-9]+ ([^ ]+).*/\1 ok/; s/^not ok [0-9]+ ([^ ]+).*/\1 FAIL/' | sort -u > "$D/results.txt"
  fin node "$(grep -c ' FAIL$' "$D/results.txt")"
}

w_java() {
  D=$OUT/java; mkdir -p "$D"; : > "$D/result.txt"
  java -version > "$D/version.txt" 2>&1; echo "cpus=$(nproc) mem_mib=$(awk '/MemTotal/{print int($2/1024)}' /proc/meminfo)" >> "$D/result.txt"
  local mc=$WORK/mc; rm -rf "$mc"; mkdir -p "$mc"; cd "$mc"; cp /opt/rt/server.jar .
  echo 'eula=true' > eula.txt
  printf 'online-mode=false\nlevel-type=minecraft\\:flat\nview-distance=3\nsimulation-distance=3\nspawn-protection=0\nmax-players=10\nserver-port=25599\nenable-rcon=false\nmax-tick-time=-1\nnetwork-compression-threshold=-1\n' > server.properties
  rm -f in.fifo; mkfifo in.fifo; sleep 100000 > in.fifo &
  local keeper=$!
  local t0=$SECONDS
  java -Xms256M -Xmx640M -XX:+UseSerialGC -jar server.jar nogui < in.fifo > "$D/server.log" 2>&1 &
  local jp=$!
  local up=0; for i in $(seq 1 900); do grep -q 'Done (' "$D/server.log" 2>/dev/null && { up=1; break; }; kill -0 $jp 2>/dev/null || break; sleep 1; done
  echo "server-up=$up after=$(secs $t0)s" >> "$D/result.txt"
  if [ $up = 1 ]; then
    cp /dev/stdin bot.js <<'B'
const mineflayer = require('/opt/rt/bot/node_modules/mineflayer');
const N = +process.env.BOTS || 4, SECS = +process.env.SECS || 90;
let joined = 0, kicked = 0, errors = 0, chats = 0, deaths = 0;
for (let i = 0; i < N; i++) {
  const b = mineflayer.createBot({ host: '127.0.0.1', port: 25599, username: 'bot' + i, version: '1.20.4', hideErrors: true });
  b.on('spawn', () => { joined++; });
  b.on('kicked', () => { kicked++; });
  b.on('error', () => { errors++; });
  b.on('death', () => { deaths++; });
  b.on('chat', () => { chats++; });
  const dirs = ['forward', 'back', 'left', 'right'];
  setInterval(() => { try { if (!b.entity) return; const d = dirs[Math.floor(Math.random() * 4)]; b.clearControlStates(); b.setControlState(d, true); b.setControlState('jump', Math.random() < 0.5); b.setControlState('sprint', Math.random() < 0.5); b.look(Math.random() * 6.28, (Math.random() - 0.5) * 1.5); if (Math.random() < 0.2) b.chat('hello ' + Math.floor(Math.random() * 1000)); } catch (e) { errors++; } }, 300 + i * 37);
}
setTimeout(() => { console.log(JSON.stringify({ joined, kicked, errors, chats, deaths })); process.exit(0); }, SECS * 1000);
B
    BOTS=${MC_BOTS:-4} SECS=${MC_SECONDS:-90} timeout $((${MC_SECONDS:-90} + 120)) node bot.js > "$D/bots.json" 2> "$D/bots.err"; echo "bots rc=$? $(cat "$D/bots.json" 2>/dev/null | tr '\n' ' ')" >> "$D/result.txt"
    echo stop > in.fifo; for i in $(seq 1 120); do kill -0 $jp 2>/dev/null || break; sleep 1; done
  fi
  kill -0 $jp 2>/dev/null && { kill $jp; sleep 2; kill -9 $jp 2>/dev/null; echo "server had to be killed" >> "$D/result.txt"; }
  kill $keeper 2>/dev/null
  echo "java total seconds=$(secs $t0)" >> "$D/result.txt"
  { grep -c "Can't keep up" "$D/server.log" | sed 's/^/cant-keep-up: /'; grep -ciE 'Exception|SIGSEGV|hs_err' "$D/server.log" | sed 's/^/exceptions: /'; grep -c 'joined the game' "$D/server.log" | sed 's/^/joined: /'; } >> "$D/result.txt"
  ls hs_err_pid*.log >/dev/null 2>&1 && { cp hs_err_pid*.log "$D/"; echo "JVM crash log present" >> "$D/result.txt"; }
  { echo "server-up $([ $up = 1 ] && echo ok || echo FAIL)"; grep -q '"joined":[1-9]' "$D/bots.json" 2>/dev/null && echo "bots-joined ok" || echo "bots-joined FAIL"; grep -q 'Stopping server\|Saving worlds' "$D/server.log" && echo "clean-stop ok" || echo "clean-stop FAIL"; } | sort > "$D/results.txt"
  fin java "$(grep -c ' FAIL$' "$D/results.txt")"
}

w_net() {
  # Network-parity set (bind/EADDRINUSE aliasing, privileged-port EACCES, listener/datagram semantics): the LKL-only failures of the first hunt, then the full files they came from.
  D=$OUT/net; mkdir -p "$D"; : > "$D/result.txt"; echo "cpus=$(nproc)" >> "$D/result.txt"
  cd "$WORK"; local t0=$SECONDS
  : > "$D/py.log"
  timeout 1500 python3 -m test -v --timeout 300 test_asyncio.test_events -m test_create_server_addr_in_use -m test_create_connection_local_addr_in_use >> "$D/py.log" 2>&1
  timeout 1500 python3 -m test -v --timeout 300 test_multiprocessing_fork test_multiprocessing_forkserver test_multiprocessing_spawn -m test_multiple_bind >> "$D/py.log" 2>&1
  timeout 900 python3 -m test -v --timeout 300 test_ftplib -m test_abort >> "$D/py.log" 2>&1
  timeout 1500 python3 -m test -v --timeout 300 test_ssl -m test_preauth_data_to_tls_client -m test_preauth_data_to_tls_server >> "$D/py.log" 2>&1
  export GOCACHE=$WORK/gocache GOTMPDIR=$WORK/gotmp GOFLAGS=-mod=mod GOPATH=$WORK/gopath; mkdir -p "$GOCACHE" "$GOTMPDIR"
  timeout 1500 go test -short net > "$D/go-net.log" 2>&1; echo "go net rc=$?" >> "$D/result.txt"
  for f in test_ftplib test_ssl test_socket test_asyncio.test_events test_socketserver test_selectors test_asyncio.test_sock_lowlevel; do
    timeout 2400 python3 -m test -v --timeout 600 $f > "$D/full-$f.log" 2>&1; echo "python $f rc=$?" >> "$D/result.txt"
  done
  cd /opt/rt/node-v18.19.1
  timeout 1500 python3 tools/test.py -J --shell=/usr/bin/node --timeout=120 -p tap parallel/test-cluster-bind-privileged-port parallel/test-cluster-shared-handle-bind-privileged-port parallel/test-cluster-bind-twice parallel/test-cluster-eaddrinuse parallel/test-cluster-shared-handle-bind-error 'parallel/test-net-*' 'parallel/test-dgram-*' 'parallel/test-http-*' > "$D/node.tap" 2>&1; echo "node rc=$?" >> "$D/result.txt"
  { grep -hE '^(test_[A-Za-z0-9_]+ \(.*\)).*\.\.\. ' "$D/py.log" "$D"/full-*.log | sed -E 's/^(test_[A-Za-z0-9_]+) \(([^)]*)\).*\.\.\. (ok|FAIL|ERROR|skipped.*|expected failure|unexpected success)$/\2.\1 \3/; s/ skipped.*/ skip/; s/ ERROR$/ FAIL/'
    grep -E '^(--- (FAIL|PASS)|FAIL|ok)' "$D/go-net.log" | awk '$1=="--"{print "go.net."$3" "$2}' | sed 's/FAIL:/FAIL/;s/PASS:/ok/'
    grep -E '^(not )?ok ' "$D/node.tap" | sed -E 's/^ok [0-9]+ ([^ ]+).*# SKIP.*/\1 skip/; s/^ok [0-9]+ ([^ ]+).*/\1 ok/; s/^not ok [0-9]+ ([^ ]+).*/\1 FAIL/'; } | sort -u > "$D/results.txt"
  echo "net seconds=$(secs $t0)" >> "$D/result.txt"
  fin net "$(grep -c ' FAIL$' "$D/results.txt")"
}

w_gocrash() {
  # Go runtime TestCrashDumpsAllThreads alone (SIGQUIT relay across threads), 5 runs, verbose
  D=$OUT/gocrash; mkdir -p "$D"; : > "$D/result.txt"; echo "cpus=$(nproc)" >> "$D/result.txt"
  export GOCACHE=$WORK/gocache GOTMPDIR=$WORK/gotmp GOFLAGS=-mod=mod GOPATH=$WORK/gopath; mkdir -p "$GOCACHE" "$GOTMPDIR"
  cd /usr/lib/go-1.22/src; local t0=$SECONDS
  timeout 1500 go test -run 'TestCrashDumpsAllThreads' -count=5 -v runtime > "$D/go.log" 2>&1; echo "go test rc=$? seconds=$(secs $t0)" >> "$D/result.txt"
  grep -E '^(--- |ok|FAIL)' "$D/go.log" >> "$D/result.txt"
  grep -E '^--- (FAIL|PASS)' "$D/go.log" | awk '{print "gocrash." NR " " $2}' | sed 's/FAIL:/FAIL/;s/PASS:/ok/' | sort -u > "$D/results.txt"
  fin gocrash "$(grep -c ' FAIL$' "$D/results.txt")"
}

w_pysock() {
  D=$OUT/pysock; mkdir -p "$D"; : > "$D/result.txt"; echo "cpus=$(nproc)" >> "$D/result.txt"
  cd "$WORK"; local t0=$SECONDS
  timeout 3000 python3 -m test -v --timeout 600 test_socket test_socketserver test_ssl test_ftplib test_asyncio.test_events test_asyncio.test_sock_lowlevel > "$D/regrtest.log" 2>&1; echo "regrtest rc=$? seconds=$(secs $t0)" >> "$D/result.txt"
  grep -E '^(test_[A-Za-z0-9_]+) \(.*\).* \.\.\. ' "$D/regrtest.log" | sed -E 's/^(test_[A-Za-z0-9_]+) \(([^)]*)\).*\.\.\. (ok|FAIL|ERROR|skipped.*|expected failure|unexpected success)$/\2 \3/; s/ skipped.*/ skip/; s/ ERROR$/ FAIL/' | sort -u > "$D/results.txt"
  grep -c ' FAIL$' "$D/results.txt" | sed 's/^/FAIL count: /' >> "$D/result.txt"
  fin pysock "$(grep -c ' FAIL$' "$D/results.txt")"
}

list=$1; [ "$list" = all-rt ] && list=go,python,pg,node,java
for w in ${list//,/ }; do
  case $w in
    go) w_go ;; python) w_python ;; pg) w_pg ;; node) w_node ;; java) w_java ;; net) w_net ;; gocrash) w_gocrash ;; pysock) w_pysock ;;
    *) echo "unknown workload $w" >&2 ;;
  esac
done
