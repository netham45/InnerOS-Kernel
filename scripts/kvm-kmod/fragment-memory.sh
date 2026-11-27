#!/bin/sh
# Guest-only interface. Pins belong to the caller until explicit release.
set -u
PATH=/sbin:/bin:/usr/sbin:/usr/bin
LC_ALL=C
export PATH LC_ALL

usage()
{
    echo 'usage: fragment-memory.sh {prepare|status|release} [--mib N] [--free-every N] [--coverage 0|1]' >&2
    exit 2
}
fail()
{
    echo "KLKL_FRAGMENT_ERROR $*" >&2
    exit 1
}
step()
{
    name=$1
    shift
    "$@"
    rc=$?
    printf 'KLKL_FRAGMENT_STATUS %s %s\n' "$name" "$rc"
    return "$rc"
}
block()
{
    name=$1
    shift
    printf 'KLKL_FRAGMENT_BEGIN %s\n' "$name"
    "$@"
    rc=$?
    printf '\nKLKL_FRAGMENT_END %s %s\n' "$name" "$rc"
    return "$rc"
}
status()
{
    status_rc=0
    if kldstat -q -n klkl_fragment; then
        echo 'KLKL_FRAGMENT_LOADED 1'
    else
        echo 'KLKL_FRAGMENT_LOADED 0'
        status_rc=1
    fi
    block module sysctl -n debug.klkl_fragment.status || status_rc=1
    block v_free_count sysctl -n vm.stats.vm.v_free_count || status_rc=1
    block page_size sysctl -n hw.pagesize || status_rc=1
    block phys_free sysctl -n vm.phys_free || status_rc=1
    return "$status_rc"
}

[ "$#" -gt 0 ] || usage
action=$1
shift
case "$action" in prepare|status|release) ;; *) usage ;; esac
mib=3584
free_every=4
coverage=1
while [ "$#" -gt 0 ]; do
    [ "$#" -ge 2 ] || usage
    case "$1" in
        --mib) mib=$2 ;;
        --free-every) free_every=$2 ;;
        --coverage) coverage=$2 ;;
        *) usage ;;
    esac
    shift 2
done
for value in "$mib" "$free_every"; do
    case "$value" in ''|*[!0-9]*) usage ;; esac
done
[ "$mib" -gt 0 ] && [ "$free_every" -ge 2 ] || usage
case "$coverage" in 0|1) ;; *) usage ;; esac
[ "$(uname -s)" = FreeBSD ] || fail 'FreeBSD is required'
[ "$(id -u)" = 0 ] || fail 'root is required'

case "$action" in
    prepare)
        if kldstat -q -n klkl_fragment; then
            fail 'klkl_fragment is already loaded; release explicitly before preparing again'
        fi
        # The fixture and this script are synced by the host harness together.
        directory=$(CDPATH= cd -- "$(dirname -- "$0")/fixtures/memory_fragment" && pwd) || exit 1
        step build su -m builder -c "make -C '$directory' LKL_CORE_TEST=1" || exit 1
        [ -s "$directory/klkl_fragment.ko" ] || fail 'fixture build produced no module'
        step kenv_mib kenv "debug.klkl_fragment.mib=$mib" || exit 1
        step kenv_free_every kenv "debug.klkl_fragment.free_every=$free_every" || exit 1
        step kenv_coverage kenv "debug.klkl_fragment.coverage=$coverage" || exit 1
        step load kldload "$directory/klkl_fragment.ko"
        load_rc=$?
        sweep_rc=0
        if [ "$load_rc" -eq 0 ] && [ "$coverage" -eq 1 ]; then
            step sweep sysctl debug.klkl_fragment.sweep=1
            sweep_rc=$?
        fi
        # Never roll back a successfully or partially loaded fixture here.
        status
        status_rc=$?
        [ "$load_rc" -eq 0 ] && [ "$sweep_rc" -eq 0 ] && [ "$status_rc" -eq 0 ]
        ;;
    status)
        status
        ;;
    release)
        if kldstat -q -n klkl_fragment; then
            step unload kldunload klkl_fragment
            release_rc=$?
        else
            echo 'KLKL_FRAGMENT_STATUS unload not_loaded'
            release_rc=0
        fi
        if kldstat -q -n klkl_fragment; then
            echo 'KLKL_FRAGMENT_LOADED 1'
            release_rc=1
        else
            echo 'KLKL_FRAGMENT_LOADED 0'
        fi
        block v_free_count sysctl -n vm.stats.vm.v_free_count || release_rc=1
        block page_size sysctl -n hw.pagesize || release_rc=1
        block phys_free sysctl -n vm.phys_free || release_rc=1
        exit "$release_rc"
        ;;
esac
