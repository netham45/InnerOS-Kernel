#!/bin/sh
# UNIT host regression only. No guest runtime or production backend argument.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
exec "${PYTHON:-python3}" "$root/tests/native_console_sessions_host.py" "$@"
