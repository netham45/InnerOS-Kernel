#!/usr/bin/env python3
"""Host test of the virtio memory-barrier hardening (kernel/arch/lkl/include/asm/barrier.h + core/dev/dev_virtio.c).

1. Store-buffer litmus (two threads; x86 allows the (0,0) outcome without a full fence): with `__sync_synchronize()` between the store and the load
   (what mb()/__smp_mb()/virt_mb() now expand to) the forbidden outcome must NEVER be seen; the mutant (no fence = what the guest compiled to
   before) is run too and its count is printed: seeing it is evidence that the hazard is real on this host, NOT seeing it is not a proof of safety.
2. Source structure: barrier.h makes mb()/__smp_mb() real fences and keeps rmb()/wmb() compiler barriers; dev_virtio.c has a full fence between the
   used->idx store and the used_event load (req_complete) and after set_avail_event (process_queue).  Mutants of both (fence removed) are checked to
   FAIL the structural test.
3. Binary check (optional, LKL_BARRIER_ELF=/path/lkl-core.elf): virtqueue_kick_prepare / virtqueue_poll / virtqueue_enable_cb_delayed contain a
   fence instruction (mfence or a lock-prefixed op).  Without the variable the check is reported as skipped.
Usage: tests/virtio_barrier_host.py [iterations]
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
fails = 0


def check(ok, what):
    global fails
    print(('ok   ' if ok else 'FAIL ') + what)
    if not ok:
        fails += 1


LITMUS = r'''
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
static atomic_int X, Y;
static int r2;
static atomic_long go;
static atomic_int done;
static long iters;
static int use_fence;
#define FENCE() do { if (use_fence) __sync_synchronize(); } while (0)
static void *tb(void *a) { (void)a; for (long i = 1; i <= iters; i++) {
    while (atomic_load_explicit(&go, memory_order_acquire) != i) ;
    atomic_store_explicit(&Y, 1, memory_order_relaxed);
    FENCE();
    r2 = atomic_load_explicit(&X, memory_order_relaxed);
    atomic_store_explicit(&done, 1, memory_order_release); }
  return 0; }
int main(int argc, char **argv)
{
    pthread_t b; long both0 = 0;
    use_fence = argc > 1 && atoi(argv[1]); iters = argc > 2 ? atol(argv[2]) : 1000000;
    /* The coordinator also runs participant A, so the two participants can
       share a 2-CPU runner without a third thread busy-spinning. */
    if (pthread_create(&b, 0, tb, 0) != 0)
        return 1;
    for (long i = 1; i <= iters; i++) {
        atomic_store_explicit(&X, 0, memory_order_relaxed);
        atomic_store_explicit(&Y, 0, memory_order_relaxed);
        atomic_store_explicit(&done, 0, memory_order_relaxed);
        atomic_store_explicit(&go, i, memory_order_release);
        atomic_store_explicit(&X, 1, memory_order_relaxed);
        FENCE();
        int r1 = atomic_load_explicit(&Y, memory_order_relaxed);
        while (!atomic_load_explicit(&done, memory_order_acquire)) ;
        if (r1 == 0 && r2 == 0) both0++;
    }
    pthread_join(b, 0);
    printf("%ld\n", both0);
    return 0;
}
'''

iters = int(sys.argv[1]) if len(sys.argv) > 1 else 400000
with tempfile.TemporaryDirectory() as td:
    src = Path(td) / 'sb.c'
    src.write_text(LITMUS)
    exe = Path(td) / 'sb'
    cc = subprocess.run(['cc', '-O2', '-pthread', str(src), '-o', str(exe)], capture_output=True, text=True)
    check(cc.returncode == 0, 'litmus builds: ' + cc.stderr[:200])
    if cc.returncode == 0:
        with_fence = int(subprocess.run([str(exe), '1', str(iters)], capture_output=True, text=True, timeout=600).stdout.strip() or '-1')
        no_fence = int(subprocess.run([str(exe), '0', str(iters)], capture_output=True, text=True, timeout=600).stdout.strip() or '-1')
        check(with_fence == 0, 'store-buffer litmus WITH a full fence: forbidden (0,0) outcome seen %d times in %d rounds (must be 0)' % (with_fence, iters))
        print('info mutant (no fence): forbidden outcome seen %d times in %d rounds (%s)' %
              (no_fence, iters, 'the hazard is real on this host' if no_fence > 0 else 'not observed here: evidence only, not a proof of safety'))

# ---- structure of barrier.h -------------------------------------------------------------------------------------------------------------------
bar = (ROOT / 'kernel/arch/lkl/include/asm/barrier.h').read_text()
code = '\n'.join(l for l in bar.splitlines() if l.startswith('#define') or l.startswith('#include'))
check(re.search(r'#define __mb\(\)\s+__sync_synchronize\(\)', code) is not None, 'barrier.h: __mb() is a real full fence')
check(re.search(r'#define __smp_mb\(\)\s+__sync_synchronize\(\)', code) is not None, 'barrier.h: __smp_mb() (virt_mb, virtio weak_barriers) is a real full fence')
check(re.search(r'#define __rmb\(\)\s+asm volatile\(""\s*:::\s*"memory"\)', code) is not None, 'barrier.h: rmb stays a compiler barrier (x86 TSO)')
check(re.search(r'#define __wmb\(\)\s+asm volatile\(""\s*:::\s*"memory"\)', code) is not None, 'barrier.h: wmb stays a compiler barrier (x86 TSO)')
check('#include <asm-generic/barrier.h>' in code, 'barrier.h: includes the generic header after the arch definitions')


def req_complete_ok(text):
    i = text.find('__atomic_store_n((au16 *)&q->used->idx')
    j = text.find('get_used_event(q)', i)
    return i >= 0 and j > i and '__atomic_thread_fence(__ATOMIC_SEQ_CST)' in text[i:j]


def process_queue_ok(text):
    i = text.find('set_avail_event(q, get_avail_idx(q));')
    return i >= 0 and '__atomic_thread_fence(__ATOMIC_SEQ_CST)' in text[i:i + 700].split('}')[0] + '}'


dv = (ROOT / 'core/dev/dev_virtio.c').read_text()
check(req_complete_ok(dv), 'dev_virtio.c: full fence between the used->idx store and the used_event load')
check(process_queue_ok(dv), 'dev_virtio.c: full fence after set_avail_event (before the avail idx is re-tested)')
store = dv.index('__atomic_store_n((au16 *)&q->used->idx')
mut1 = dv[:store] + dv[store:].replace('    __atomic_thread_fence(__ATOMIC_SEQ_CST);\n', '', 1)
check(mut1 != dv and not req_complete_ok(mut1), 'mutant: removing the req_complete fence FAILS the structural check')
mut2 = dv.replace('            __atomic_thread_fence(__ATOMIC_SEQ_CST);\n        }\n    }\n}', '        }\n    }\n}', 1)
check(mut2 != dv and not process_queue_ok(mut2), 'mutant: removing the process_queue fence FAILS the structural check')

# ---- binary check (optional) -----------------------------------------------------------------------------------------------------------------
elf = os.environ.get('LKL_BARRIER_ELF')
if elf and Path(elf).exists():
    # (virtqueue_enable_cb_prepare itself has no fence by design in this kernel: the virtio_mb() sits in virtqueue_poll / enable_cb_delayed)
    for fn in ('virtqueue_kick_prepare', 'virtqueue_poll', 'virtqueue_enable_cb_delayed'):
        out = subprocess.run(['objdump', '-d', '-M', 'intel', '--disassemble=' + fn, elf], capture_output=True, text=True).stdout
        n = len(re.findall(r'\bmfence\b|\block (add|or|xor|and)\b|\bxchg\b', out))
        check(n > 0, '%s contains a full-fence instruction (%d found) in %s' % (fn, n, elf))
else:
    print('skip binary check (set LKL_BARRIER_ELF=/path/lkl-core.elf)')

print('virtio_barrier_host: %d failures' % fails)
sys.exit(1 if fails else 0)
