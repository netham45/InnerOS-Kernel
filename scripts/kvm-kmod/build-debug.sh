#!/bin/sh
# Invoked as root only inside the disposable FreeBSD debug-tier guest.
# Inputs: DEBUG_TIER=14d|11d|14m, SOURCE_SHA256, JOBS (default 2), and
# /tmp/klkl-src.txz. The controller owns rebooting and sealing the image.
set -eu
PATH=/sbin:/bin:/usr/sbin:/usr/bin
export PATH
LC_ALL=C
export LC_ALL

fail()
{
    printf 'build-debug: %s\n' "$*" >&2
    exit 1
}

[ "$(uname -s)" = FreeBSD ] || fail 'FreeBSD is required'
[ "$(id -u)" = 0 ] || fail 'root is required'
[ "$(uname -m)" = amd64 ] || fail 'an amd64 guest is required'
: "${DEBUG_TIER:?DEBUG_TIER is required}" "${SOURCE_SHA256:?SOURCE_SHA256 is required}"
JOBS=${JOBS:-2}
case "$DEBUG_TIER" in
    14d|14m) base_tier=14 ;;
    11d) base_tier=11 ;;
    *) fail 'DEBUG_TIER must be 14d, 11d or 14m' ;;
esac
case "$JOBS" in
    ''|*[!0-9]*) fail 'JOBS must be a positive integer' ;;
esac
[ "$JOBS" -gt 0 ] || fail 'JOBS must be a positive integer'
case "$SOURCE_SHA256" in
    *[!0-9a-f]*) fail 'SOURCE_SHA256 must be a lowercase SHA256 digest' ;;
esac
[ "${#SOURCE_SHA256}" -eq 64 ] || fail 'SOURCE_SHA256 must contain 64 hex digits'
archive=/tmp/klkl-src.txz
[ -f "$archive" ] || fail "missing source archive: $archive"
actual_source_sha256=$(sha256 -q "$archive")
[ "$actual_source_sha256" = "$SOURCE_SHA256" ] || fail 'source archive checksum mismatch'

cc --version
freebsd-version -kru
running_release=$(uname -r)
userland_release=$(freebsd-version -u)
# Compare release branches, not patch levels: kernel and userland patch levels
# can legitimately differ even within an official release image.
source_release=$(tar -xJOf "$archive" usr/src/sys/conf/newvers.sh | awk -F '"' '
    /^REVISION=/ { revision = $2 }
    /^BRANCH=/ { branch = $2 }
    END { if (revision != "" && branch != "") print revision "-" branch }
')
source_base=${source_release%-p*}
case "$source_base" in
    "$base_tier".[0-9]*-RELEASE) ;;
    *) fail "source release does not match $DEBUG_TIER: $source_release" ;;
esac
[ "${running_release%-p*}" = "$source_base" ] ||
    fail "running kernel $running_release does not match source $source_release"
[ "${userland_release%-p*}" = "$source_base" ] ||
    fail "userland $userland_release does not match source $source_release"

work=$(mktemp -d /tmp/klkl-debug.XXXXXX)
stage=
make_conf_tmp=
loader_conf_tmp=
metadata_tmp=
cleanup()
{
    status=$?
    trap - EXIT HUP INT TERM
    # Do not lose the previous source tree if the replacement rename failed.
    if [ -n "$stage" ] && [ -e "$stage/previous-src" ] &&
        [ ! -e /usr/src ] && [ ! -L /usr/src ]; then
        mv "$stage/previous-src" /usr/src || status=1
    fi
    if [ -n "$stage" ]; then
        # A failed restoration must leave the only remaining source tree intact.
        if [ ! -e "$stage/previous-src" ] || [ -e /usr/src ] || [ -L /usr/src ]; then
            rm -rf "$stage"
        fi
    fi
    [ -z "$make_conf_tmp" ] || rm -f "$make_conf_tmp"
    [ -z "$loader_conf_tmp" ] || rm -f "$loader_conf_tmp"
    [ -z "$metadata_tmp" ] || rm -f "$metadata_tmp"
    rm -rf "$work"
    exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p /var/db
rm -f /var/db/klkl-debug-kernel.json

source_complete()
{
    tree=$1
    for file in Makefile Makefile.inc1 share/mk/src.opts.mk \
        usr.sbin/config/config.y sys/conf/kmod.mk sys/amd64/conf/GENERIC; do
        [ -f "$tree/$file" ] || return 1
    done
    for directory in contrib include lib usr.bin; do
        [ -d "$tree/$directory" ] || return 1
    done
}

source_marker=/usr/src/.klkl-debug-source-sha256
recorded_source_sha256=
if [ -f "$source_marker" ]; then
    recorded_source_sha256=$(cat "$source_marker")
fi
if [ "$recorded_source_sha256" != "$SOURCE_SHA256" ] || ! source_complete /usr/src; then
    # Replace rather than overlay a partial tree or a different release, so old
    # source files cannot survive the cutover. Extract the entire usr/src tree.
    stage=$(mktemp -d /usr/.klkl-debug-src.XXXXXX)
    tar -xJf "$archive" -C "$stage" usr/src
    source_complete "$stage/usr/src" || fail 'archive did not contain full usr/src'
    printf '%s\n' "$SOURCE_SHA256" > "$stage/usr/src/.klkl-debug-source-sha256"
    if [ -e /usr/src ] || [ -L /usr/src ]; then
        mv /usr/src "$stage/previous-src"
    fi
    mv "$stage/usr/src" /usr/src
    rm -rf "$stage"
    stage=
fi

cat > /usr/src/sys/amd64/conf/KLKLDEBUG <<'EOF'
include GENERIC
ident KLKLDEBUG
# Remove inherited instances before adding each option exactly once.
nooptions WITNESS
nooptions INVARIANTS
nooptions INVARIANT_SUPPORT
nooptions DEADLKRES
options WITNESS
options INVARIANTS
options INVARIANT_SUPPORT
options DEADLKRES
EOF
kernel_ident=KLKLDEBUG
for_required_options='WITNESS INVARIANTS INVARIANT_SUPPORT DEADLKRES'
options_json='"WITNESS", "INVARIANTS", "INVARIANT_SUPPORT", "DEADLKRES"'
if [ "$DEBUG_TIER" = 14m ]; then
    kernel_ident=KLKLMEMGUARD
    cat > /usr/src/sys/amd64/conf/KLKLMEMGUARD <<'EOF'
include KLKLDEBUG
ident KLKLMEMGUARD
options DEBUG_MEMGUARD
EOF
    for_required_options="$for_required_options DEBUG_MEMGUARD"
    options_json="$options_json, \"DEBUG_MEMGUARD\""
    # Loader tunable names contain dots; sysrc only accepts shell identifiers.
    loader_conf_tmp=$(mktemp /boot/loader.conf.klkl-memguard.XXXXXX)
    cp -p /boot/loader.conf "$loader_conf_tmp"
    awk '!/^[[:space:]]*vm[.]memguard[.]desc[[:space:]]*=/' \
        /boot/loader.conf > "$loader_conf_tmp"
    printf '\nvm.memguard.desc="lkl"\n' >> "$loader_conf_tmp"
    mv -f "$loader_conf_tmp" /boot/loader.conf
    loader_conf_tmp=
fi

cd /usr/src
make -j"$JOBS" buildkernel KERNCONF="$kernel_ident" NO_MODULES=yes
make installkernel KERNCONF="$kernel_ident" NO_MODULES=yes
[ -s /boot/kernel/kernel ] || fail 'installed kernel is missing'
kernel_sha256=$(sha256 -q /boot/kernel/kernel)

# Ask the source makefile for its configured object root; do not assume either
# the FreeBSD 11 legacy layout or the FreeBSD 14 unified object-directory layout.
object_root=$(make -V MAKEOBJDIRPREFIX)
[ -n "$object_root" ] && [ -d "$object_root" ] || fail 'kernel object root is missing'
find "$object_root" -type d -name "$kernel_ident" -print > "$work/object-dirs"
object_dir=
while IFS= read -r candidate; do
    [ -s "$candidate/kernel" ] && [ -s "$candidate/opt_global.h" ] &&
        [ -f "$candidate/Makefile" ] || continue
    # A stale build tree must not be selected merely because its name matches.
    cmp -s "$candidate/kernel" /boot/kernel/kernel || continue
    candidate_ident=$(make -C "$candidate" -V KERN_IDENT)
    [ "$candidate_ident" = "$kernel_ident" ] || continue
    [ -z "$object_dir" ] || fail 'multiple object directories match the installed kernel'
    object_dir=$(realpath "$candidate")
done < "$work/object-dirs"
[ -n "$object_dir" ] || fail "cannot find the installed $kernel_ident kernel object directory"
# These constrained values can be embedded directly in make.conf and JSON.
case "$object_dir" in
    /*) ;;
    *) fail 'kernel object directory is not absolute' ;;
esac
case "$object_dir" in
    *[!a-zA-Z0-9_./+-]*) fail 'kernel object directory contains unsupported characters' ;;
esac
for option in $for_required_options; do
    case "$option" in
        DEADLKRES) header=$object_dir/opt_watchdog.h ;;
        DEBUG_MEMGUARD) header=$object_dir/opt_vm.h ;;
        *) header=$object_dir/opt_global.h ;;
    esac
    [ -f "$header" ] || fail "missing generated header: $header"
    grep -Eq "^#define[[:space:]]+$option[[:space:]]+1([[:space:]]|$)" "$header" ||
        fail "generated kernel headers do not enable $option"
done

# Keep every unrelated make.conf line, replacing only our own managed block.
make_conf_tmp=$(mktemp /etc/make.conf.klkl-debug.XXXXXX)
if [ -e /etc/make.conf ]; then
    cp -p /etc/make.conf "$make_conf_tmp"
    awk '
        $0 == "# BEGIN KLKLDEBUG KERNBUILDDIR" { managed = 1; next }
        $0 == "# END KLKLDEBUG KERNBUILDDIR" { managed = 0; next }
        !managed { print }
    ' /etc/make.conf > "$make_conf_tmp"
else
    chmod 644 "$make_conf_tmp"
fi
printf '\n# BEGIN KLKLDEBUG KERNBUILDDIR\nKERNBUILDDIR= %s\n# END KLKLDEBUG KERNBUILDDIR\n' \
    "$object_dir" >> "$make_conf_tmp"
mv -f "$make_conf_tmp" /etc/make.conf
make_conf_tmp=

metadata_tmp=$(mktemp /var/db/klkl-debug-kernel.json.XXXXXX)
cat > "$metadata_tmp" <<EOF
{
  "base_tier": "$base_tier",
  "source_sha256": "$actual_source_sha256",
  "kernel_sha256": "$kernel_sha256",
  "kernel_ident": "$kernel_ident",
  "object_dir": "$object_dir",
  "options": [$options_json],
  "exit_status": 0,
  "timed_out": false
}
EOF
chmod 644 "$metadata_tmp"
mv -f "$metadata_tmp" /var/db/klkl-debug-kernel.json
metadata_tmp=
cat /var/db/klkl-debug-kernel.json
