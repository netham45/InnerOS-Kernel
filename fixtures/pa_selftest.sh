#!/bin/sh
# pa_selftest.sh - native self-test of fixtures/pa_peer.c against fixtures/pa_client.c on the workstation (Linux), warning-free build of every audio fixture included.
# usage: fixtures/pa_selftest.sh [WORKDIR]   (default: a fresh mktemp -d, removed at the end)
# Every client run prints its JSON line; the script exits non-zero at the first run whose "ok" or whose expected pattern is not as wanted, or when a build warns.
# With REAL_PA_SOCKET=/path/to/pulse/native (a real PulseAudio with a null sink named lkl) the same client modes are also run against it, for comparison.
set -u
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$(mktemp -d)}
own=0; [ $# -eq 0 ] && own=1
mkdir -p "$work/d" "$work/rec" || exit 2
peerpid=
fail=0
stop() { [ -n "$peerpid" ] && kill "$peerpid" 2>/dev/null; wait "$peerpid" 2>/dev/null; peerpid=; }
start() { stop; rm -rf "$work/d/pulse" "$work/rec"/*; mkdir -p "$work/rec"; "$work/pa_peer" --listen "$work/d/pulse/native" --log "$work/peer.log" --record "$work/rec" "$@" >"$work/peer.out" 2>&1 & peerpid=$!; i=0; while [ ! -S "$work/d/pulse/native" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done; }
# run WANT_OK [PATTERN] -- ARGS...   (PATTERN is a grep -E over the JSON line)
run() { want=$1; shift; pat=; if [ "${1:-}" != "--" ]; then pat=$1; shift; fi; [ "${1:-}" = "--" ] && shift
  out=$("$work/pa_client" "$work/d/pulse/native" "$@") ; echo "$out" | cut -c1-260
  case "$out" in *'"ok":true'*) got=true;; *) got=false;; esac
  [ "$want" = any ] || [ "$got" = "$want" ] || { echo "UNEXPECTED ok=$got for: $*" >&2; fail=1; }
  [ -z "$pat" ] || echo "$out" | grep -Eq "$pat" || { echo "PATTERN '$pat' missing for: $*" >&2; fail=1; }; }
stats() { kill -USR1 "$peerpid" 2>/dev/null; sleep 0.3; grep '"ev":"stats"' "$work/peer.log" | tail -n 1; }
expect_stat() { s=$(stats); echo "$s" | grep -Eq "$1" || { echo "STATS PATTERN '$1' missing: $s" | cut -c1-600 >&2; fail=1; }; }
for tool in peer client; do
  out=$(gcc -std=gnu11 -O2 -g -Wall -Wextra -o "$work/pa_$tool" "$here/pa_$tool.c" 2>&1) || { echo "$out"; exit 2; }
  [ -z "$out" ] || { echo "WARNINGS in pa_$tool.c:"; echo "$out"; fail=1; }
done
out=$(gcc -std=gnu11 -O2 -g -static -fno-pie -no-pie -Wall -Wextra -o "$work/snd_probe" "$here/snd_probe.c" 2>&1) || { echo "$out"; exit 2; }
[ -z "$out" ] || { echo "WARNINGS in snd_probe.c:"; echo "$out"; fail=1; }
oracle=$("$work/pa_peer" --tone-sha256)
# the oracle: the same bytes from C (peer), the checker accepts them, and a corrupted copy does not
"$work/pa_peer" --write-raw "$work/tone.raw"; "$work/pa_peer" --write-wav "$work/tone.wav"
[ "$(sha256sum < "$work/tone.raw" | cut -d' ' -f1)" = "$oracle" ] || { echo "oracle digest mismatch" >&2; fail=1; }
[ "$(wc -c < "$work/tone.wav")" = 384044 ] || { echo "wav size" >&2; fail=1; }
"$work/pa_peer" --check-tone "$work/tone.raw" | grep -q '"ok":true' || { echo "check-tone rejects the oracle" >&2; fail=1; }
{ head -c 400 /dev/zero; cat "$work/tone.raw"; head -c 1200 /dev/zero; } > "$work/tone.padded"
"$work/pa_peer" --check-tone "$work/tone.padded" | grep -q '"ok":true.*"lead_frames":100,"trail_frames":300' || { echo "check-tone rejects padded silence" >&2; fail=1; }
{ head -c 100000 "$work/tone.raw"; printf '\001'; tail -c +100002 "$work/tone.raw"; } > "$work/tone.bad"
"$work/pa_peer" --check-tone "$work/tone.bad" | grep -q '"ok":false' || { echo "check-tone accepts a corrupted stream" >&2; fail=1; }
head -c 383996 "$work/tone.raw" > "$work/tone.short"
"$work/pa_peer" --check-tone "$work/tone.short" | grep -q '"ok":false' || { echo "check-tone accepts a short stream" >&2; fail=1; }
echo "oracle sha256 $oracle"
# 1. the protocol and the bit-exact round trip
start; run true '"server_name":"pulseaudio"' -- handshake; run true '"ev_started":1,"ev_underflow":0' -- selftest
expect_stat '"streams_live":0,'; expect_stat '"bytes_total":384000,'; expect_stat '"violations":0,'; expect_stat "\"last_sha256\":\"$oracle\""
f=$(ls "$work/rec"/pcm-*.raw | tail -n 1); "$work/pa_peer" --check-tone "$f" | cut -c1-200 | tee "$work/check.out"; grep -q '"ok":true' "$work/check.out" || fail=1
# 2. flow control: small buffers (the REQUEST numbers), fast and stalling sinks
start; run true '"minreq":3840' -- play 1 --tlength-ms 100 --minreq-ms 20
expect_stat '"requests_sent":(1[5-9]|[2-9][0-9]),.*"underflows":0'
start --pace fast; run true -- selftest --tlength-ms 100 --minreq-ms 20
start --pace stall:1200; run true '"eagains":[1-9]' -- stall
start; run true '"ev_started":2,"ev_underflow":1' -- underflow
# 3. leaks: many streams on one connection, many abandoned connections
start; run true -- many 100; run true -- conns 60; sleep 0.5; expect_stat '"streams_live":0,'; expect_stat '"conns_live":0,'; expect_stat '"streams_created":16[0-9],'
# 4. the peer dies: idle / streaming / starting / draining
for kind in idle stream start drain; do start; run true '"detected_as":"(eof|error)"' -- lost $kind "$peerpid"; done
# 5. a refusing and a mute server, a client that misbehaves
start --refuse-auth; run true -- refused
start --no-reply auth; run true -- noreply 800
start; for kind in frame shm packet cmd server-cmd misaligned unknown-channel; do run true -- bad $kind; done
expect_stat '"violations":[5-9]'
start --strict; run false -- unsupported
# 6. the rest of the client commands
start; run true -- latency; run true -- bufattr; run true '"subscribe":0' -- unsupported
# 7. server-initiated events
start --underflow-at 48000,150; run true '"ev_underflow":1' -- events 1
start --suspend-at 48000,100; run true '"ev_suspended_true":1,"ev_suspended_false":1' -- events 1
start --move-at 48000; run true '"ev_moved":1' -- events 1
start --killed-at 48000; run false '"ev_killed":1' -- events 1
# 8. scripted death and garbage
start --kill-after-bytes 96000; run false -- play 2; sleep 0.3; kill -0 "$peerpid" 2>/dev/null && { echo "peer survived --kill-after-bytes" >&2; fail=1; }
tail -c +1 "$work/peer.log" | grep -q '"action":"kill-self"' || { echo "no kill-self record" >&2; fail=1; }
start --kill-after-played 96000; run false -- play 2; sleep 0.3; kill -0 "$peerpid" 2>/dev/null && { echo "peer survived --kill-after-played" >&2; fail=1; }
for at in auth create data drain delete; do start --die-at $at; run false -- play 1; sleep 0.3; kill -0 "$peerpid" 2>/dev/null && { echo "peer survived --die-at $at" >&2; fail=1; }; done
for kind in frame packet reply zero; do start --garbage-after 20000,$kind; run any -- play 1; sleep 0.2; expect_stat '"garbage_sent":1'; done
peerpid=
stop
# 9. snd_probe against a mock ALSA PCM (LD_PRELOAD shim fixtures/snd_mock.c): the probe's own logic, every mode, without a sound card
out=$(gcc -shared -fPIC -Wall -Wextra -o "$work/snd_mock.so" "$here/snd_mock.c" -ldl 2>&1) || { echo "$out"; exit 2; }
[ -z "$out" ] || { echo "WARNINGS in snd_mock.c:"; echo "$out"; fail=1; }
out=$(gcc -std=gnu11 -O2 -g -Wall -Wextra -o "$work/snd_probe_dyn" "$here/snd_probe.c" 2>&1) || { echo "$out"; exit 2; }
[ -z "$out" ] || { echo "WARNINGS in snd_probe.c (dynamic build):"; echo "$out"; fail=1; }
mock() { LD_PRELOAD="$work/snd_mock.so" SND_MOCK_PCM="$work/mock.pcm" SND_MOCK_DOWN="$work/mock.down" "$work/snd_probe_dyn" "$@"; }
mrun() { want=$1; pat=$2; shift 2; rm -f "$work/mock.down"; out=$(mock "$@"); echo "MOCK: $(echo "$out" | cut -c1-230)"
  case "$out" in *'"ok":true'*) got=true;; *) got=false;; esac
  [ "$got" = "$want" ] || { echo "MOCK UNEXPECTED ok=$got for: $*" >&2; fail=1; }
  [ -z "$pat" ] || echo "$out" | grep -Eq "$pat" || { echo "MOCK PATTERN '$pat' missing for: $*" >&2; fail=1; }; }
mrun true '"open_errno":0,.*"ok":true' cards; mrun true '"rate_min":48000' info; mrun true '"refused":14' params
mrun true '"frames_written":96000,"xruns":0' tone 2; "$work/pa_peer" --check-tone "$work/mock.pcm" | grep -q '"ok":true' || { echo "mock tone is not bit-exact" >&2; fail=1; }
mrun true '"frames_written":48000' tone 1 --period-frames 480 --buffer-frames 1920; "$work/pa_peer" --check-tone "$work/mock.pcm" --frames 48000 | grep -q '"ok":true' || { echo "mock small-buffer tone is not bit-exact" >&2; fail=1; }
mrun true '"all_ok":1' tryplay 5000; mrun true '"write_in_xrun_errno":32' xrun; mrun true '"state_after_drop":"SETUP"' drop; mrun true '"failed_cycles":0' loop 30
# the server is down: a start fails in bounded time (EIO), tryplay is ok (it ended) but not all_ok
touch "$work/mock.down"; out=$(mock tryplay 5000); echo "MOCK(down): $(echo "$out" | cut -c1-200)"; echo "$out" | grep -q '"all_ok":0' || { echo "tryplay against a dead server reports success" >&2; fail=1; }; rm -f "$work/mock.down"
# hot: the controller's part played by this script: ready -> server dies -> go -> (probe records) down_done -> server returns -> go2 -> final row
hotcase() { kind=$1; rm -f /tmp/snd.go /tmp/snd.go2 "$work/mock.down" "$work/hot.out"
  mock hot $kind ${2:-} > "$work/hot.out" 2>&1 & hp=$!
  i=0; until grep -q '"event":"ready"' "$work/hot.out" 2>/dev/null || [ $i -ge 100 ]; do sleep 0.1; i=$((i+1)); done
  touch "$work/mock.down"; sleep 0.5; mock go >/dev/null
  i=0; until grep -q '"event":"down_done"' "$work/hot.out" 2>/dev/null || [ $i -ge 600 ]; do sleep 0.1; i=$((i+1)); done
  rm -f "$work/mock.down"; mock go2 >/dev/null; wait $hp; line=$(grep '"ok"' "$work/hot.out" | tail -n 1); echo "MOCK hot $kind: $(echo "$line" | cut -c1-420)"
  echo "$line" | grep -q '"ok":true' && echo "$line" | grep -q '"recover_same_fd_ok":1' && echo "$line" | grep -q '"recover_new_fd_ok":1' || { echo "MOCK hot $kind failed" >&2; fail=1; }; }
for kind in idle streaming starting draining; do hotcase $kind; hotcase $kind reopen; done
rm -f /tmp/snd.go /tmp/snd.go2
# 10. real PulseAudio, when given
if [ -n "${REAL_PA_SOCKET:-}" ]; then
  for m in "handshake" "selftest" "underflow" "latency" "bufattr" "unsupported" "bad frame" "bad misaligned" "many 5"; do
    out=$("$work/pa_client" "$REAL_PA_SOCKET" $m); echo "REAL: $(echo "$out" | cut -c1-200)"
    case "$out" in *'"ok":true'*) ;; *) echo "REAL PulseAudio disagrees with the client expectation: $m" >&2; fail=1;; esac
  done
  # parity: the same client attributes against the real server and the peer must give the same numbers, the same frame sequence and (within jitter) the same flow
  field() { echo "$1" | grep -o "\"$2\":[0-9-]*" | head -n 1 | cut -d: -f2; }
  frames() { grep '^<' "$1" | awk '{ cmd = substr($2, 43, 8); if (cmd != "0000003d") print cmd, length($2) / 2 }'; }
  start
  for attrs in "" "--tlength-ms 100 --minreq-ms 20" "--tlength-ms 40 --minreq-ms 10 --prebuf-ms 20" "--nformats 0 --tlength-ms 200" "--maxlength-ms 500 --tlength-ms 300"; do
    rm -f "$work/tr_real" "$work/tr_peer"
    r=$("$work/pa_client" "$REAL_PA_SOCKET" play 1 $attrs --trace "$work/tr_real"); p=$("$work/pa_client" "$work/d/pulse/native" play 1 $attrs --trace "$work/tr_peer")
    for k in maxlength tlength prebuf minreq initial_missing sink_latency_us format channels rate ev_started ev_underflow bytes_sent; do
      [ "$(field "$r" $k)" = "$(field "$p" $k)" ] || { echo "PARITY $k differs for [$attrs]: real=$(field "$r" $k) peer=$(field "$p" $k)" >&2; fail=1; }
    done
    rr=$(field "$r" ev_requests); pr=$(field "$p" ev_requests); d=$((rr - pr)); [ $d -lt 0 ] && d=$((-d))
    [ $d -le 3 ] || { echo "PARITY request count differs for [$attrs]: real=$rr peer=$pr" >&2; fail=1; }
    [ "$(frames "$work/tr_real")" = "$(frames "$work/tr_peer")" ] || { echo "PARITY frame sequence differs for [$attrs]" >&2; frames "$work/tr_real" > "$work/f_real"; frames "$work/tr_peer" > "$work/f_peer"; diff "$work/f_real" "$work/f_peer" >&2; fail=1; }
    echo "PARITY [$attrs] real: tlength=$(field "$r" tlength) minreq=$(field "$r" minreq) lat=$(field "$r" sink_latency_us) requests=$rr total=$(field "$r" play_total_ms) ms   peer: requests=$pr total=$(field "$p" play_total_ms) ms"
  done
  stop
fi
[ $own -eq 1 ] && rm -rf "$work"
[ $fail -eq 0 ] && echo "pa self-test OK" || { echo "pa self-test FAILED" >&2; exit 1; }
