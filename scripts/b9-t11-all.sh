#!/bin/sh
# usage: b9-t11-all.sh TAG [TIER...]   (default tiers: 11 11.0): the route-K gate for debian13, fedora43, arch on each FreeBSD 11.x tier, slot 4 (Ia32Exec2 must own it), one after the other.
# Outputs artifacts/distro/t11/b9-DISTRO-TIER-TAG.jsonl and a one-line verdict per run in artifacts/distro/t11/verdicts-TAG.txt.
cd "$(dirname "$0")/.." || exit 1
TAG=$1; shift
TIERS=${*:-"11 11.0"}
OUT=/home/netham45/lkl-kernel/artifacts/distro/t11; mkdir -p $OUT
for T in $TIERS; do
  python3 scripts/slot_owner_guard.py 4 Ia32Exec2 || exit 3
  python3 scripts/kvm-kmod.py reset --slot 4 --host kvmhost >/dev/null 2>&1      # the slot is bound to one tier until it is reset
  for D in ${DISTROS:-debian13 fedora43 arch}; do
    python3 scripts/slot_owner_guard.py 4 Ia32Exec2 || exit 3
    B9_DISTRO=$D B9_ROUTE=kms python3 scripts/core-b9-t11.py desktop --slot 4 --tier $T --blob build/core-test/lkl-core.bin --output $OUT/b9-$D-$T-$TAG.jsonl > /tmp/b9-$D-$T-$TAG.log 2>&1
    echo "$D tier $T rc=$? $(python3 scripts/b9_summ.py $OUT/b9-$D-$T-$TAG.jsonl | grep -c '^FAIL') failed rows" >> $OUT/verdicts-$TAG.txt
  done
done
