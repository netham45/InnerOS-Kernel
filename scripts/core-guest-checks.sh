#!/bin/sh
# Run the in-guest acceptance checks (fixtures/guest-checks/guest-checks.sh) on an assigned slot against a given production blob.
#   usage: scripts/core-guest-checks.sh [--parity-a1|--parity-independent|--parity-safesetid] [--hz-measure] [--native-source FROZEN_SRC] SLOT TIER(11|14) /path/to/lkl-core.bin
# The blob's sibling bundle/ must match it. A private probe-script copy drives
# the existing K5 gate; parity modes additionally upload guarded guest fixtures.
# SafeSetID uses an explicit alternate lsm= boot, not Ubuntu's default list.
# Needs KVM_KMOD_KEY and an exclusively assigned, down/reset slot. Exit 0 needs
# K5 qualification, successful SSH transport, and every required guest check.
set -eu

# A parity run contains baseline, security and (for A1) event sections. Validate
# each complete inventory/summary, not merely the existence of an earlier DONE.
verdict() {
    python3 - "$1" "${2:-baseline}" <<'VERDICT'
import re, sys
from pathlib import Path
mode = sys.argv[2]
sections = [None]
if mode == 'a1':
    sections += [set(('parity_apparmor', 'parity_landlock', 'parity_yama')),
                 set(('parity_fanotify', 'parity_anon_vma', 'parity_proc_connector', 'parity_configfs'))]
elif mode == 'independent':
    sections += [set(('parity_landlock', 'parity_yama'))]
elif mode == 'safesetid':
    sections += [set(('parity_safesetid',))]
elif mode != 'baseline':
    raise SystemExit('unknown guest-check mode')
seen, current, index = set(), {}, 0
for line in Path(sys.argv[1]).read_text().splitlines():
    if line.startswith('GUESTCHK_DONE'):
        match = re.fullmatch(r'GUESTCHK_DONE total=(\d+) fail=(\d+)', line)
        if (not match or index >= len(sections) or not current or
                tuple(map(int, match.groups())) != (len(current), 0) or
                any(value != 'PASS' for value in current.values()) or
                sections[index] is not None and set(current) != sections[index]):
            raise SystemExit('incomplete, failed or inconsistent guest-check section')
        current, index = {}, index + 1
    elif line.startswith('GUESTCHK '):
        match = re.fullmatch(r'GUESTCHK ([A-Za-z0-9_]+) (PASS|FAIL)(?: .*)?', line)
        if not match or index >= len(sections) or match[1] in seen:
            raise SystemExit('malformed, duplicate or unexpected guest check')
        if index == 0 and match[1].startswith('parity_'):
            raise SystemExit('missing baseline guest-check section')
        seen.add(match[1])
        current[match[1]] = match[2]
if current or index != len(sections):
    raise SystemExit('missing final guest-check section')
VERDICT
}
if [ "${1:-}" = "--verdict" ]; then
    [ "$#" -eq 2 ] || [ "$#" -eq 3 ] || exit 2
    verdict "$2" "${3:-baseline}"
    exit $?
fi
mode=baseline
hz_measure=0
native_source=
while :; do
    case "${1:-}" in
        --parity-a1) mode=a1; shift ;;
        --parity-independent) mode=independent; shift ;;
        --parity-safesetid) mode=safesetid; shift ;;
        --hz-measure) hz_measure=1; shift ;;
        --native-source) [ "$#" -ge 2 ] || exit 2; native_source=$2; shift 2 ;;
        *) break ;;
    esac
done

[ $# -eq 3 ] || { echo "usage: $0 SLOT TIER(11|14) /path/to/lkl-core.bin" >&2; exit 2; }
slot=$1 tier=$2 blob=$3
repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
[ -f "$blob" ] && [ -d "$(dirname -- "$blob")/bundle" ] || { echo "missing blob or its sibling bundle/: $blob" >&2; exit 2; }
sha8=$(sha256sum "$blob" | cut -c1-8)
out=$repo/artifacts/guest-checks-$slot-$tier-$sha8-$mode-$(date -u +%Y%m%dT%H%M%SZ)-$$
root=$(mktemp -d "${TMPDIR:-/tmp}/guest-checks-root.XXXXXX")
trap 'rm -rf "$root"' EXIT
mkdir -p "$out"
rsync -a --exclude build --exclude artifacts --exclude .git "$repo"/ "$root"/
if [ -n "$native_source" ]; then
    [ -f "$native_source/.private-source.json" ] || { echo "missing frozen native source snapshot: $native_source" >&2; exit 2; }
    # Native loader/controller must match this KABI10 blob even if later
    # build-target work changes the live loader while these VMs are running.
    for scope in kmod/lkl_loader tools/lklctl core/include include src/lkl; do
        [ -d "$native_source/$scope" ] || { echo "incomplete frozen native source: $scope" >&2; exit 2; }
        rsync -a --delete "$native_source/$scope/" "$root/$scope/"
    done
fi
mkdir -p "$root/build/gc" "$root/artifacts"
cp "$blob" "$root/build/gc/lkl-core.bin"
cp -r "$(dirname -- "$blob")/bundle" "$root/build/gc/bundle"
if [ "$mode" != baseline ]; then
    [ "$(uname -s)" = Linux ] || { echo "build Linux fixtures on the workstation" >&2; exit 2; }
    for fixture in parity_security parity_events; do
        cc -std=gnu11 -O2 -static -Wall -Wextra "$root/fixtures/$fixture.c" -o "$root/build/gc/$fixture"
    done
    cp "$root/fixtures/guest-checks/"*.py "$root/build/gc/"
    cp "$root/fixtures/guest-checks/guest-checks.sh" "$root/fixtures/guest-checks/parity-a1.sh" "$root/build/gc/"
fi
python3 - "$root/scripts/probe-ubuntu-network-package.sh" <<'PY'
import sys
p = sys.argv[1]; s = open(p).read(); old = 'final_status=$status\n'
new = old + '''if [ "$ready_status" -eq 0 ] && [ -n "${LKL_GUEST_CHECKS_OUT:-}" ]; then
    set +e
    checks_status=0
    guest_directory=
    if [ "${LKL_GUEST_CHECKS_MODE:-baseline}" = baseline ]; then
        ssh -T -J "$jump" -p "$host_port" -i "$key" -o BatchMode=yes -o IdentitiesOnly=yes -o StrictHostKeyChecking=no \\
            -o UserKnownHostsFile=/dev/null -o ConnectTimeout=30 "$guest_user"@127.0.0.1 "sh -s" <fixtures/guest-checks/guest-checks.sh >"$LKL_GUEST_CHECKS_OUT" 2>&1
        checks_status=$?
    else
        guest_directory=$(ssh -T -J "$jump" -p "$host_port" -i "$key" -o BatchMode=yes -o IdentitiesOnly=yes -o StrictHostKeyChecking=no \\
            -o UserKnownHostsFile=/dev/null -o ConnectTimeout=30 "$guest_user"@127.0.0.1 'mktemp -d /tmp/lkl-parity-a1.XXXXXXXX')
        checks_status=$?
        case "$guest_directory" in
            /tmp/lkl-parity-a1.*)
                case "${guest_directory#/tmp/lkl-parity-a1.}" in
                    ''|*[!a-zA-Z0-9]*) checks_status=1; guest_directory= ;;
                esac ;;
            *) checks_status=1; guest_directory= ;;
        esac
        if [ "$checks_status" -eq 0 ]; then
            tar -C build/gc -cf - parity_security parity_events parity-security.py parity-events.py guest-checks.sh parity-a1.sh | \\
                ssh -T -J "$jump" -p "$host_port" -i "$key" -o BatchMode=yes -o IdentitiesOnly=yes -o StrictHostKeyChecking=no \\
                -o UserKnownHostsFile=/dev/null -o ConnectTimeout=30 "$guest_user"@127.0.0.1 "tar -xf - -C '$guest_directory'"
            checks_status=$?
        fi
        if [ "$checks_status" -eq 0 ]; then
            ssh -T -J "$jump" -p "$host_port" -i "$key" -o BatchMode=yes -o IdentitiesOnly=yes -o StrictHostKeyChecking=no \\
                -o UserKnownHostsFile=/dev/null -o ConnectTimeout=30 "$guest_user"@127.0.0.1 \\
                "sh '$guest_directory/parity-a1.sh' '$LKL_GUEST_CHECKS_MODE' lkl-ubuntu '$guest_directory'" >"$LKL_GUEST_CHECKS_OUT" 2>&1
            checks_status=$?
        fi
        if [ -n "$guest_directory" ]; then
            ssh -T -J "$jump" -p "$host_port" -i "$key" -o BatchMode=yes -o IdentitiesOnly=yes -o StrictHostKeyChecking=no \\
                -o UserKnownHostsFile=/dev/null -o ConnectTimeout=30 "$guest_user"@127.0.0.1 "rm -rf -- '$guest_directory'" || checks_status=1
        fi
    fi
    printf '%s\\n' "$checks_status" >"$LKL_GUEST_CHECKS_STATUS"
    set -e
fi
if [ "$ready_status" -eq 0 ] && [ -n "${LKL_HZ_MEASURE_OUT:-}" ]; then
    set +e
    python3 "$root/scripts/parity-hz-measure.py" --host "$jump" --slot "$LKL_HZ_SLOT" \\
        --tier "$LKL_HZ_TIER" --port "$host_port" --key "$key" --out "$LKL_HZ_MEASURE_OUT"
    measure_status=$?
    printf '%s\\n' "$measure_status" >"$LKL_HZ_MEASURE_STATUS"
    set -e
fi
'''
assert s.count(old) == 1, "probe script layout changed: update this patch"
open(p, 'w').write(s.replace(old, new, 1))
PY
status=0
(
    cd "$root"
    set --
    if [ "$mode" = safesetid ]; then
        set -- --cmdline 'loglevel=7 ds=nocloud;s=file:///var/lib/cloud/seed/nocloud/ lsm=landlock,lockdown,yama,integrity,safesetid,apparmor'
    fi
    LKL_GUEST_CHECKS_OUT=$out/guest-checks.txt LKL_GUEST_CHECKS_STATUS=$out/guest-checks.status LKL_GUEST_CHECKS_MODE=$mode \
    LKL_HZ_MEASURE_OUT=$([ "$hz_measure" -eq 1 ] && printf '%s' "$out/hz-measure") \
    LKL_HZ_MEASURE_STATUS=$out/hz-measure.status LKL_HZ_SLOT=$slot LKL_HZ_TIER=$tier \
        python3 scripts/core-k5.py network-package --slot "$slot" --tier "$tier" \
        --blob build/gc/lkl-core.bin --output "$out/core-k5.jsonl" "$@"
) || status=$?
echo "blob sha256: $(sha256sum "$blob" | cut -d' ' -f1)" >"$out/blob.txt"
grep -E "^GUESTCHK(_DONE| )" "$out/guest-checks.txt" || true
verdict "$out/guest-checks.txt" "$mode" || status=1
[ -f "$out/guest-checks.status" ] && [ "$(cat "$out/guest-checks.status")" = 0 ] || status=1
if [ "$hz_measure" -eq 1 ]; then
    [ -f "$out/hz-measure.status" ] && [ "$(cat "$out/hz-measure.status")" = 0 ] || status=1
fi
echo "ledger: $out/core-k5.jsonl  checks: $out/guest-checks.txt  exit=$status"
exit "$status"
