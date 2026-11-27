#!/bin/sh
# Run only in the named disposable guest. The workstation runner uploads this
# script, both static helpers, the two Python drivers and guest-checks.sh together.
set -u
[ "$#" -eq 3 ] || { echo "usage: $0 a1|independent|safesetid EXPECTED_HOSTNAME DIRECTORY" >&2; exit 2; }
mode=$1 expected=$2 directory=$3
case "$mode" in a1|independent|safesetid) ;; *) exit 2 ;; esac
[ "$(uname -s)" = Linux ] && [ "$(uname -r)" = 6.12.0 ] && [ "$(hostname)" = "$expected" ] && [ "$(id -u)" -ne 0 ] || {
    echo 'requires the ordinary user in the explicitly named disposable Linux6.12 guest' >&2
    exit 2
}
status=0
owned_securityfs=0
cleanup() {
    original=$?
    if [ "$owned_securityfs" -eq 1 ]; then
        sudo -n umount /sys/kernel/security || original=1
    fi
    trap - 0
    exit "$original"
}
trap cleanup 0
trap 'exit 1' HUP INT TERM
# securityfs is a normal facility under test, not a security override. Never
# cover or unmount another filesystem; restore only a mount created by this run.
if mountpoint -q /sys/kernel/security; then
    [ "$(findmnt -n -o FSTYPE --target /sys/kernel/security)" = securityfs ] || {
        echo 'another filesystem occupies /sys/kernel/security' >&2
        exit 1
    }
else
    sudo -n mount -t securityfs securityfs /sys/kernel/security || exit 1
    owned_securityfs=1
fi
sh "$directory/guest-checks.sh" || status=1
case "$mode" in
    a1)
        sudo -n python3 "$directory/parity-security.py" --expected-guest-hostname "$expected" \
            --fixture "$directory/parity_security" --cases apparmor,landlock,yama || status=1
        sudo -n python3 "$directory/parity-events.py" --expected-guest-hostname "$expected" \
            --fixture "$directory/parity_events" || status=1 ;;
    independent)
        sudo -n python3 "$directory/parity-security.py" --expected-guest-hostname "$expected" \
            --fixture "$directory/parity_security" --cases landlock,yama || status=1 ;;
    safesetid)
        sudo -n python3 "$directory/parity-security.py" --expected-guest-hostname "$expected" \
            --fixture "$directory/parity_security" --cases safesetid || status=1 ;;
esac
exit "$status"
