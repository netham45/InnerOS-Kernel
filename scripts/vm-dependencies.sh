#!/bin/sh
# Run as root inside the disposable guest, never on the development host.
set -eu
[ "$(uname -s)" = FreeBSD ] || exit 1
[ "$(id -u)" -eq 0 ] || exit 1
export ASSUME_ALWAYS_YES=yes
pkg bootstrap -y
pkg install -y binutils gcc gnubc gmake gsed coreutils bison flex python argp-standalone git pkgconf rsync
pkg info
cc --version
gcc --version
gmake --version
