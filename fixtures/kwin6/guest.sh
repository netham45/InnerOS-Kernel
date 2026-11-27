#!/bin/sh
# Guest side of scripts/core-kwin6.py.  STOCK guest: no Mesa/Vulkan/GBM/EGL environment variable, no drirc.  The only things set are where the sockets are:
#   OUTER   the compositor the bridge connects to (ps5wl on FreeBSD), an absolute socket path
#   NESTED  the nested KWin's own socket name inside XDG_RUNTIME_DIR
# Usage: guest.sh up | vkcube N | capture OUT.ppm | info | down
OUTER=${OUTER:-/run/lkl-bridge/ps5wl-0}
NESTED=${NESTED:-kwtest}
export XDG_RUNTIME_DIR=/tmp/kw6rt
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
case "$1" in
up)
    pkill -x kwin_wayland 2>/dev/null; sleep 1
    rm -f /tmp/kwin6.log
    # one session bus for KWin (its own, started here) so that supportInformation can be asked over D-Bus
    ( WAYLAND_DISPLAY="$OUTER" dbus-run-session -- sh -c "kwin_wayland --no-lockscreen --no-global-shortcuts --socket $NESTED --width 1280 --height 720 -- sleep 3000 & \
        echo \$DBUS_SESSION_BUS_ADDRESS > $XDG_RUNTIME_DIR/bus; wait" > /tmp/kwin6.log 2>&1 & )
    for i in $(seq 1 60); do [ -S "$XDG_RUNTIME_DIR/$NESTED" ] && break; sleep 1; done
    sleep 3
    [ -S "$XDG_RUNTIME_DIR/$NESTED" ] && echo "nested-up" || echo "nested-FAILED"
    ;;
info)
    export DBUS_SESSION_BUS_ADDRESS=$(cat "$XDG_RUNTIME_DIR/bus" 2>/dev/null)
    dbus-send --session --print-reply --dest=org.kde.KWin /KWin org.kde.KWin.supportInformation > /tmp/kwin6-support.txt 2>&1
    echo "dbus-send rc=$? bus=$DBUS_SESSION_BUS_ADDRESS bytes=$(wc -c < /tmp/kwin6-support.txt)"
    sed 's/^   *string "//; s/"$//' /tmp/kwin6-support.txt | grep -E "Compositing Type|OpenGL renderer|Driver|OpenGL vendor|OpenGL version|Renderer|Compositing is active|Operation Mode|KWin version|Output backend|Name:|rror|not " | head -24
    ;;
vkcube)
    shift
    WAYLAND_DISPLAY="$NESTED" timeout 120 vkcube --wsi wayland --c "${1:-300}" > /tmp/vkcube.out 2>&1
    echo "vkcube rc=$?"; head -3 /tmp/vkcube.out
    ;;
vkcube-bg)
    ( WAYLAND_DISPLAY="$NESTED" vkcube --wsi wayland > /tmp/vkcube-bg.out 2>&1 & )
    sleep 8; echo started
    ;;
capture)
    WAYLAND_DISPLAY="$OUTER" /tmp/wlc/wl_capture "$2"
    ;;
down)
    pkill -x vkcube 2>/dev/null; pkill -x kwin_wayland 2>/dev/null; echo down
    ;;
esac
