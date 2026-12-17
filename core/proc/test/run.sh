#!/bin/sh
# Host test of core/proc (endpoint creation/start/exit/reap, PID 1, SPAWN, WAIT) against a FreeBSD process
# simulator and a mock external-task API.  Runs the 11.4 and 14.4 mock layouts.
# Usage: core/proc/test/run.sh [extra cc flags, e.g. -fsanitize=address,undefined]
#        core/proc/test/run.sh -fsanitize=address -DPROC_TEST_PR_REF_MUTANT          must FAIL: the endpoint holds no reference on its process record (ASan heap-use-after-free: thread start vs kill)
#        core/proc/test/run.sh -fsanitize=address -DPROC_TEST_EXIT1_PREMATURE_MUTANT must FAIL: the mock's exit1 publishes the zombie before starting siblings stop
#        core/proc/test/run.sh --uaf-mutant     the mock models the OLD kernel (a snapshot query on a released handle reads the stale handle): the stale-handle test must fail
#        core/proc/test/run.sh --leak-mutant    builds with AddressSanitizer + a deliberate leak (-DPROC_TEST_LEAK_MUTANT) and requires LeakSanitizer to REPORT
#                                               it: proves the clean ASAN run is not clean because leaks are invisible (LSan on, no suppressions).
#        core/proc/test/run.sh --native-vm-retry the PS5 creation path (LKL_NATIVE_VM_RETRY): fork1 retry, and the PASID storm against a simulated 8-entry GPU IOMMU PASID table (a vmspace made with none free loses a page-table-pool page)
#        core/proc/test/run.sh --pasid-mutant    the same with the old behaviour (no PASID given back, no table read, vmspace_exec retried): the PASID storm test must FAIL on lost pool pages
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${PROC_TEST_OUT:-/tmp/lkl-proc-host-test}
mkdir -p "$out"
if [ "${1:-}" = "--native-vm-retry" ]; then
  cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_VEC_TEST -DLKL_PROC_TEST -DLKL_CORE_TEST=1 -DMOCK_14 \
     -DLKL_NATIVE_VM_RETRY=1 -DPROC_RETRY_TEST_ONLY \
     -I"$root/core/include" -I"$root/core/host" -I"$root/core/vec" -I"$root/core/vec/test" -I"$root/core/mm" -I"$root/core/dev" \
     -I"$root/core/proc" -I"$root/kernel/arch/lkl/include" \
     "$root"/core/proc/proc_*.c "$root"/core/vec/vec_*.c "$root/core/dev/dev_errno.c" "$root/core/host/host_ft.c" "$here/proc_host.c" -lpthread -o "$out/proc_host_native_retry"
  "$out/proc_host_native_retry"
  exit 0
fi
if [ "${1:-}" = "--pasid-mutant" ]; then
  cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_VEC_TEST -DLKL_PROC_TEST -DLKL_CORE_TEST=1 -DMOCK_14 \
     -DLKL_NATIVE_VM_RETRY=1 -DPROC_RETRY_TEST_ONLY -DPROC_TEST_PASID_MUTANT \
     -I"$root/core/include" -I"$root/core/host" -I"$root/core/vec" -I"$root/core/vec/test" -I"$root/core/mm" -I"$root/core/dev" \
     -I"$root/core/proc" -I"$root/kernel/arch/lkl/include" \
     "$root"/core/proc/proc_*.c "$root"/core/vec/vec_*.c "$root/core/dev/dev_errno.c" "$root/core/host/host_ft.c" "$here/proc_host.c" -lpthread -o "$out/proc_host_pasid_mutant"
  if "$out/proc_host_pasid_mutant" > "$out/pasid_mutant.out" 2>&1; then echo "pasid mutant NOT detected (exit 0)"; exit 1; fi
  grep -q "FAIL .*proc_host.c:[0-9]*: .*\(g_pool_leaked\|g_pasid_used\|pasid_fork\)" "$out/pasid_mutant.out" || { echo "pasid mutant failed but not on the PASID / lost-page checks"; tail -5 "$out/pasid_mutant.out"; exit 1; }
  echo "pasid mutant detected: $(grep -m1 'FAIL' "$out/pasid_mutant.out")"
  exit 0
fi
if [ "${1:-}" = "--pf-exit-race" ]; then
  cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_VEC_TEST -DLKL_PROC_TEST -DLKL_CORE_TEST=1 -DMOCK_14 \
     -DLKL_PF=1 -DPROC_TEST_PF_EXIT_RACE -fsanitize=address,undefined \
     -I"$root/core/include" -I"$root/core/host" -I"$root/core/vec" -I"$root/core/vec/test" -I"$root/core/mm" -I"$root/core/dev" \
     -I"$root/core/proc" -I"$root/kernel/arch/lkl/include" \
     "$root"/core/proc/proc_*.c "$root"/core/vec/vec_*.c "$root/core/dev/dev_errno.c" "$root/core/host/host_ft.c" "$here/proc_host.c" -lpthread -o "$out/proc_host_pf_exit"
  "$out/proc_host_pf_exit"
  exit 0
fi
if [ "${1:-}" = "--uaf-mutant" ]; then      # the old kernel behaviour for a snapshot of a released handle (PROC_TEST_UAF_MUTANT): the test must FAIL
  cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_VEC_TEST -DLKL_PROC_TEST -DLKL_CORE_TEST=1 -DMOCK_14 -DPROC_TEST_UAF_MUTANT \
     -I"$root/core/include" -I"$root/core/host" -I"$root/core/vec" -I"$root/core/vec/test" -I"$root/core/mm" -I"$root/core/dev" \
     -I"$root/core/proc" -I"$root/kernel/arch/lkl/include" \
     "$root"/core/proc/proc_*.c "$root"/core/vec/vec_*.c "$root/core/dev/dev_errno.c" "$root/core/host/host_ft.c" "$here/proc_host.c" -lpthread -o "$out/proc_host_uaf"
  if "$out/proc_host_uaf" > "$out/uaf.out" 2>&1; then echo "stale-handle mutant NOT detected (exit 0)"; exit 1; fi
  grep -q "stale handle of a released task was dereferenced" "$out/uaf.out" || { echo "stale-handle mutant failed but not on the stale-handle check"; tail -5 "$out/uaf.out"; exit 1; }
  echo "stale-handle mutant detected: $(grep -m1 'stale handle' "$out/uaf.out")"
  exit 0
fi
if [ "${1:-}" = "--leak-mutant" ]; then
  cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_VEC_TEST -DLKL_PROC_TEST -DLKL_CORE_TEST=1 -DMOCK_14 -DPROC_TEST_LEAK_MUTANT -fsanitize=address \
     -I"$root/core/include" -I"$root/core/host" -I"$root/core/vec" -I"$root/core/vec/test" -I"$root/core/mm" -I"$root/core/dev" \
     -I"$root/core/proc" -I"$root/kernel/arch/lkl/include" \
     "$root"/core/proc/proc_*.c "$root"/core/vec/vec_*.c "$root/core/dev/dev_errno.c" "$root/core/host/host_ft.c" "$here/proc_host.c" -lpthread -o "$out/proc_host_mutant"
  if "$out/proc_host_mutant" > "$out/mutant.out" 2>&1; then echo "leak mutant NOT detected (exit 0)"; exit 1; fi
  grep -q "LeakSanitizer.*detected memory leaks\|SUMMARY: AddressSanitizer: .* leaked" "$out/mutant.out" || { echo "leak mutant failed but not as a leak report"; tail -5 "$out/mutant.out"; exit 1; }
  echo "leak mutant detected by LeakSanitizer: $(grep -m1 'SUMMARY' "$out/mutant.out")"
  exit 0
fi
for variant in 11 14; do
  def=; [ $variant = 14 ] && def=-DMOCK_14
  for core_test in 0 1; do
    echo "core/proc host: layout=$variant LKL_CORE_TEST=$core_test"
    cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_VEC_TEST -DLKL_PROC_TEST -DLKL_CORE_TEST=$core_test $def "$@" \
       -I"$root/core/include" -I"$root/core/host" -I"$root/core/vec" -I"$root/core/vec/test" -I"$root/core/mm" -I"$root/core/dev" \
       -I"$root/core/proc" -I"$root/kernel/arch/lkl/include" \
       "$root"/core/proc/proc_*.c "$root"/core/vec/vec_*.c "$root/core/dev/dev_errno.c" "$root/core/host/host_ft.c" "$here/proc_host.c" -lpthread -o "$out/proc_host_${variant}_${core_test}"
    "$out/proc_host_${variant}_${core_test}"
  done
done
