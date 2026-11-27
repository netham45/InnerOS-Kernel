#!/bin/sh
# Validate the RFB presenter against a live VKMS scanout and uinput.
#
# scripts/core-k5.py rfb supplies the native lklctl FRAME_READ presenter and
# readiness command. There is no hosted device backend or silent fallback.
set -eu

port=${LKL_RFB_PORT:-5902}
: "${LKL_RFB_RUNTIME_COMMAND:?set the explicit native lklctl rfb command (core-k5.py rfb)}"
: "${LKL_RFB_READY_COMMAND:?set the native presenter readiness command (core-k5.py rfb)}"
artifacts=${LKL_RFB_ARTIFACTS:-artifacts}
runtime_log=$artifacts/lkl-drm-rfb-runtime.log
record=$artifacts/lkl-drm-rfb.json
png=$artifacts/lkl-drm-rfb-2.png

case $port in
    ''|*[!0-9]*) echo 'LKL_RFB_PORT must be numeric' >&2; exit 2 ;;
esac
[ "$port" -ge 1 ] && [ "$port" -le 65535 ] || {
    echo 'LKL_RFB_PORT must be between 1 and 65535' >&2
    exit 2
}
ready_timeout=${LKL_RFB_READY_TIMEOUT_SECONDS:-90}
case $ready_timeout in
    ''|*[!0-9]*) echo 'LKL_RFB_READY_TIMEOUT_SECONDS must be numeric' >&2; exit 2 ;;
esac
mkdir -p "$artifacts"

LKL_RFB_PORT=$port sh -c "$LKL_RFB_RUNTIME_COMMAND" >"$runtime_log" 2>&1 &
runtime_pid=$!
cleanup()
{
    kill "$runtime_pid" 2>/dev/null || true
    wait "$runtime_pid" 2>/dev/null || true
}
trap cleanup EXIT HUP INT TERM

set +e
if [ -n "${LKL_RFB_READY_COMMAND:-}" ]; then
    ready_deadline=$(($(date +%s) + ready_timeout))
    until sh -c "$LKL_RFB_READY_COMMAND" >/dev/null 2>&1; do
        kill -0 "$runtime_pid" 2>/dev/null || break
        [ "$(date +%s)" -lt "$ready_deadline" ] || break
        sleep 1
    done
fi
python3 scripts/probe-ubuntu-desktop-rfb.py \
    --host 127.0.0.1 --port "$port" --captures 2 --inject-input \
    --output "$png" --record "$record" --timeout 30
client_status=$?
wait "$runtime_pid"
runtime_status=$?
set -e
trap - EXIT HUP INT TERM

printf 'RFB_CLIENT_STATUS=%s\nRFB_RUNTIME_STATUS=%s\n' \
    "$client_status" "$runtime_status"
[ "$client_status" -eq 0 ] && [ "$runtime_status" -eq 0 ]
