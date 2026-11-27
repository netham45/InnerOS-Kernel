#!/bin/sh
# B9 session command (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.2 and decision C4): a nested Plasma 5.27 Wayland session.
# scripts/core-b9.py starts it the way the controller does, through the ctl op SPAWN of
#   systemd-run --uid=<user> -p PAMName=login --collect --setenv=WAYLAND_DISPLAY=/run/lkl-bridge/wayland-0 --setenv=XDG_SESSION_TYPE=wayland \
#       --setenv=XDG_SESSION_CLASS=user --setenv=XDG_SESSION_DESKTOP=KDE /bin/sh this-script
# so PAM/logind give it the session, XDG_RUNTIME_DIR and the user manager, and WAYLAND_DISPLAY names the OUTER compositor (the bridge socket).  startplasma-wayland starts KWin,
# which finds WAYLAND_DISPLAY and runs as a Wayland client of the outer compositor (its Wayland backend) and serves plasmashell and every other application on its own socket
# in $XDG_RUNTIME_DIR.  The first lines of the log are what the gate reads: XDG_SESSION_ID (pam_systemd) is the logind session to judge and to terminate.
exec >/tmp/session.log 2>&1
set -x
ulimit -c unlimited                 # a crash of KWin/plasmashell keeps its core in the apport report (the gate unpacks it and prints a backtrace)
env | sort
id
exec startplasma-wayland
