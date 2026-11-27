#!/bin/sh
# scripts/matrix-ops/watch.sh CONTROLLER_PID INDEX_GLOB_PREFIX BASELINE_FAILURES : exits on a NEW failed row or when the controller exits
INTERVAL=${WATCH_INTERVAL:-30}
PID=$1; D="$2*-run-*"; f0=${3:-0}
cnt() { grep -l "\"qualified\": false" $D/*/result.json 2>/dev/null | wc -l; }
while kill -0 $PID 2>/dev/null; do
  sleep $INTERVAL
  f=$(cnt)
  [ "$f" -gt "$f0" ] && { echo NEW_FAILURE; break; }
done
echo rows=$(ls $D/*/result.json 2>/dev/null | wc -l) failed=$(grep -l '"qualified": false' $D/*/result.json 2>/dev/null | sed 's|.*/\([^/]*\)/result.json|\1|' | tr '\n' ' ')
kill -0 $PID 2>/dev/null && echo controller_running || echo controller_exited
