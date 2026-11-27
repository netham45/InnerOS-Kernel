#!/bin/sh
# scripts/matrix-ops/prelaunch.sh OWNER : owner-guarded down+reset of slots $MATRIX_SLOT_LIST (default 4 5) with before/after evidence; exit 1 if anything of a slot survives
OWNER=${1:?owner}
set -u
cd "$(dirname "$0")/../.."
for s in ${MATRIX_SLOT_LIST:-4 5}; do python3 scripts/slot_owner_guard.py $s $OWNER || exit 3; done
[ -n "${KVM_KMOD_KEY:-}" ] || export KVM_KMOD_KEY=$HOME/lkl-freebsd/vm/id_ed25519
D=artifacts/hostops-$OWNER; mkdir -p $D
OUT=$D/prelaunch.txt; : > $OUT
fail=0
for s in ${MATRIX_SLOT_LIST:-4 5}; do
  echo "== slot $s BEFORE" >> $OUT
  PID=$(ssh -o ConnectTimeout=8 -o BatchMode=yes kvmhost "pgrep -f '[q]emu-system.*-name klkl-slot$s ' | head -1" 2>/dev/null)
  echo "qemu_pid_before=$PID" >> $OUT
  python3 scripts/kvm-kmod.py down --slot $s --host kvmhost > $D/prelaunch-down-$s.json 2>&1; echo "down rc=$?" >> $OUT
  python3 scripts/kvm-kmod.py reset --slot $s --host kvmhost > $D/prelaunch-reset-$s.json 2>&1; echo "reset rc=$?" >> $OUT
  if ssh -o ConnectTimeout=8 -o BatchMode=yes kvmhost "pgrep -f '[q]emu-system.*-name klkl-slot$s ' >/dev/null"; then echo "SLOT $s STILL HAS A QEMU" >> $OUT; fail=1; fi
  if [ -n "$PID" ] && ssh -o ConnectTimeout=8 -o BatchMode=yes kvmhost "kill -0 $PID 2>/dev/null"; then echo "SLOT $s OLD PID $PID ALIVE" >> $OUT; fail=1; fi
done
echo prelaunch_fail=$fail >> $OUT
exit $fail
