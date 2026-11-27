#!/bin/sh
# Native PID-1 diagnostic. See --help for sealed blob, slot and seed inputs.
# The authenticated stock image is copied in the assigned VM, never modified.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
exec sh "$root/scripts/probe-ubuntu-session-stack-pid1.sh" --probe first-boot "$@"
