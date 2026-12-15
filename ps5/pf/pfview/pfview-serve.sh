#!/bin/sh
# Start/stop the pfview web page on kvmhost. Restart-safe: `start` stops a running instance first.
#   sh /root/pfview/src/pf/pfview/pfview-serve.sh start|stop|restart|status
ROOT=${PFVIEW_ROOT:-/root/pfview}
PORT=${PFVIEW_PORT:-8650}
PIDFILE=$ROOT/serve.pid
LOG=$ROOT/serve.log
SRC=${PFVIEW_SRC:-$ROOT/src/pf}

running() { [ -f "$PIDFILE" ] && kill -0 "$(cat "$PIDFILE")" 2>/dev/null; }

stop() {
    if running; then
        pid=$(cat "$PIDFILE")
        kill "$pid"
        for _ in 1 2 3 4 5 6 7 8 9 10; do kill -0 "$pid" 2>/dev/null || break; sleep 0.3; done
        kill -0 "$pid" 2>/dev/null && kill -9 "$pid"
    fi
    rm -f "$PIDFILE"
}

start() {
    stop
    cd "$SRC" || exit 1
    PYTHONUNBUFFERED=1 setsid nohup python3 -m pfview serve --port "$PORT" --root "$ROOT" \
        >>"$LOG" 2>&1 </dev/null &
    echo $! >"$PIDFILE"
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        if python3 -c "import socket,sys; socket.create_connection(('127.0.0.1', $PORT), 1)" 2>/dev/null; then
            echo "pfview serving on port $PORT (pid $(cat "$PIDFILE")), log $LOG"
            return 0
        fi
        sleep 0.3
    done
    echo "pfview did not come up; see $LOG" >&2
    return 1
}

case "$1" in
    start|restart) start ;;
    stop) stop; echo stopped ;;
    status) if running; then echo "running pid $(cat "$PIDFILE")"; else echo "not running"; exit 1; fi ;;
    *) echo "usage: $0 start|stop|restart|status" >&2; exit 2 ;;
esac
