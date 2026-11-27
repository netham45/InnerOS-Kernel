#!/bin/sh
# Native browser-console proof with the canonical static Linux PTY fixture.
# The unchanged client requires real native tty geometry, never a fake marker.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
exec sh "$root/scripts/probe-ubuntu-session-stack-pid1.sh" --probe console-server "$@"
