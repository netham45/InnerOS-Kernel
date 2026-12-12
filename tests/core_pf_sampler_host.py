#!/usr/bin/env python3
"""Host tests for the PF PC sampler self-report and the printer byte budget.

The real vec_pf_entry (core/vec/vec_internal.h) and the real pacing/eviction
helpers of core/target/ps5/ps5_pf.c are compiled against small models.
"""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
VEC = (ROOT / 'core/vec/vec_internal.h').read_text()
REC = (ROOT / 'core/target/ps5/ps5_pf.c').read_text()
PROC = (ROOT / 'core/proc/proc_core.c').read_text()
KINDS = (ROOT / 'core/include/lkl_pf_kinds_cpu.h').read_text()


def block(source, start_pat, end_pat):
    start = re.search(start_pat, source, re.M).start()
    end = source.index(end_pat, start)
    return source[start:end]


def function(source, name):
    start = re.search(r'(?m)^(?:static (?:inline )?)?[a-z_ 0-9*]+\n?' + name + r'\(', source).start()
    opening = source.index('{', start)
    depth = 0
    for pos in range(opening, len(source)):
        if source[pos] == '{':
            depth += 1
        elif source[pos] == '}':
            depth -= 1
            if not depth:
                return source[start:pos + 1]
    raise AssertionError(f'unterminated {name}')


# The sampler thread must not read any native register state.
sampler = function(PROC, 'lkl_proc_pf_sample')
assert 'tf_rip' not in sampler and 'TD_FRAME' not in sampler and 'TF64' not in sampler
assert 'pf_sample_req' in sampler and 'in_entry' in sampler
assert 'self-report' in KINDS or 'self-reported' in KINDS
entry = function(VEC, 'vec_pf_entry')
assert 'pf_sample_req' in entry and 'TF64(tf, tf_rip)' in entry

# Values transcribed by hand from the pf51 console capture (window 5828, kvmhost
# /root/pf/pf51/pf51.log). This checks bit arithmetic only; it does not decode the
# capture. The console core still ran the pre-fix sampler: its PC row was a=0
# b=0x810 (flags 16, CPU 8) and its PC_STATE b held a RIP. The self-report encoding
# sets bits 1 and 32 and a non-zero RIP, so the two cannot be confused.
OLD_PC = dict(a=0x0, b=0x810, c=0x190dd000003d7)
OLD_PC_STATE = dict(a=0x0, b=0x7f882362f680, c=0x7fff13ad1738)
assert OLD_PC['a'] == 0 and (OLD_PC['b'] & 33) != 33 and (OLD_PC['b'] & 1) == 0
assert OLD_PC_STATE['a'] == 0

pc_fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int32_t s32;
typedef u16 __attribute__((__may_alias__)) a16;
typedef u32 __attribute__((__may_alias__)) a32;
typedef u64 __attribute__((__may_alias__)) a64;
typedef void * __attribute__((__may_alias__)) aptr;
#define FLD64(base, off) (*(a64 *)((u8 *)(base) + (off)))
#define FLD32(base, off) (*(a32 *)((u8 *)(base) + (off)))
#define TF64(tf, f) FLD64((tf), VK->trapframe_##f)
#define LKL_VEC_TASK_SIZE 0x800000000000ull
#define LKL_PF_CPU_PC 0x100
#define LKL_PF_CPU_PC_STATE 0x105
#define LKL_PF_CPU_PC_ENTRY 0x104
struct { unsigned long trapframe_tf_rip, trapframe_tf_cs, trapframe_tf_rsp, thread_td_oncpu; }
    kabi = { 0, 8, 16, 24 };
#define VK (&kabi)
struct lkl_ktask {
    struct { u32 tid; } native;
    s32 linux_tgid, linux_tid;
    u64 pf_entry_stamp, pf_entry_rip, pf_entry_rsp, pf_sample_req;
    u32 pf_syscall_count;
};
static u64 now_ns = 5000000000ull;
static int active = 1, target;
static uint8_t td[64];
static u64 rec_n, rec_kind[8], rec_a[8], rec_b[8], rec_c[8];
static int lkl_pf_active(void) { return active; }
static u64 lkl_pf_now_ns(void) { return now_ns; }
static int lkl_pf_on(u64 t) { (void)t; return 1; }
static int lkl_pf_target_for(const struct lkl_ktask *kt) { (void)kt; return target; }
static void *vec_curthread(void) { return td; }
static void lkl_pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                       uint64_t a, uint64_t b, uint64_t c)
{
    (void)tid; (void)t0; (void)t1;
    rec_kind[rec_n] = kind; rec_a[rec_n] = a; rec_b[rec_n] = b; rec_c[rec_n] = c; rec_n++;
}
''' + entry + r'''
int main(void)
{
    struct lkl_ktask kt;
    u64 tf[3];

    memset(&kt, 0, sizeof(kt));
    kt.linux_tid = 77; kt.linux_tgid = 70; kt.native.tid = 100123;
    *(a32 *)(td + 24) = 3;
    tf[0] = 0x7ff12345; tf[1] = 0x43; tf[2] = 0x7ffe0000;

    /* no request: nothing is reported (target filter off) */
    vec_pf_entry(&kt, tf, LKL_PF_CPU_PC_ENTRY, 0);
    assert(rec_n == 0 && kt.pf_entry_rip == 0x7ff12345);

    /* request 2000 ns ago: valid PC with a real RIP, plus the RSP/age record */
    kt.pf_sample_req = now_ns - 2000;
    vec_pf_entry(&kt, tf, LKL_PF_CPU_PC_ENTRY, 0);
    assert(rec_n == 2 && kt.pf_sample_req == 0);
    assert(rec_kind[0] == LKL_PF_CPU_PC && rec_a[0] == 0x7ff12345);
    assert((rec_b[0] & 33) == 33 && ((rec_b[0] >> 8) & 0xff) == 4);
    assert(rec_c[0] == ((u64)100123 << 32 | 70));
    assert(rec_kind[1] == LKL_PF_CPU_PC_STATE && rec_a[1] == 0x7ffe0000 && rec_b[1] == 2000);

    /* the request is consumed once */
    rec_n = 0;
    vec_pf_entry(&kt, tf, LKL_PF_CPU_PC_ENTRY, 0);
    assert(rec_n == 0);

    /* a request older than one second belongs to an earlier window: dropped */
    kt.pf_sample_req = now_ns - 2000000000ull;
    vec_pf_entry(&kt, tf, LKL_PF_CPU_PC_ENTRY, 0);
    assert(rec_n == 0 && kt.pf_sample_req == 0);

    /* a kernel-mode frame is never a user sample; the request stays pending */
    kt.pf_sample_req = now_ns - 10;
    tf[1] = 0x20;
    vec_pf_entry(&kt, tf, LKL_PF_CPU_PC_ENTRY, 0);
    assert(rec_n == 0 && kt.pf_sample_req != 0);
    tf[1] = 0x43; tf[0] = 0;
    vec_pf_entry(&kt, tf, LKL_PF_CPU_PC_ENTRY, 0);
    assert(rec_n == 0 && kt.pf_sample_req != 0);

    /* capture off: no answer, request untouched */
    tf[0] = 0x1000; active = 0;
    vec_pf_entry(&kt, tf, LKL_PF_CPU_PC_ENTRY, 0);
    assert(rec_n == 0 && kt.pf_sample_req != 0);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='core-pf-pc-') as directory:
    src = Path(directory) / 'pc.c'
    exe = Path(directory) / 'pc'
    src.write_text(pc_fixture)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-fsanitize=address,undefined', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

constants = '\n'.join(re.findall(r'(?m)^#define (?:PF_BUDGET_BPS|PF_BUDGET_BURST|PF_LINE_COST_MIN|PF_HOLD_MS|PF_RECORDS|'
                                 r'PF_CPU_RESERVED|PF_EVENT_RECORDS|PF_KIND_LIMIT|PF_COUNT_MASK)\b.*', REC))
constants = '\n'.join('#define ' + line for line in re.findall(
    r'(?m)^#define ((?:PF_BUDGET_BPS|PF_BUDGET_BURST|PF_LINE_COST_MIN|PF_HOLD_MS|PF_RECORDS|PF_CPU_RESERVED|'
    r'PF_EVENT_RECORDS|PF_KIND_LIMIT)\b.*)', REC))
budget_fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define PF_TSC_KHZ 1596300
#define PF_COUNT_MASK ((UINT64_C(1) << 31) - 1)
''' + constants + r'''
#define PF_BANK_READY 2
static uint64_t fake_tsc;
static uint64_t pf_tsc(void) { return fake_tsc; }
struct lkl_pf_record { uint64_t t0, t1; uint32_t kind, tid; uint64_t a, b, c; };
struct pf_admission { uint64_t tickets; unsigned finished; };
struct pf_bank {
    struct pf_admission records, cpu_records;
    struct lkl_pf_record row[PF_RECORDS];
    unsigned char ready[PF_RECORDS];
    unsigned overflow[PF_KIND_LIMIT];
    unsigned consumed, cpu_consumed;
};
''' + block(REC, r'^static struct \{\n    uint64_t last_tsc;', 'struct pf_output') + '\n' + \
    function(REC, 'pf_discard') + r'''
static struct pf_bank bank;
int main(void)
{
    /* 20 simulated seconds, the printer asking for 1000-byte lines every
     * millisecond: the wire never exceeds budget * time + one burst. */
    uint64_t sent = 0;
    for (unsigned ms = 0; ms < 20000; ms++) {
        fake_tsc = (uint64_t)(ms + 1) * PF_TSC_KHZ;
        while (pf_tokens() > 0) {
            pf_spend(1000);
            sent += 1000;
        }
    }
    assert(sent <= (uint64_t)PF_BUDGET_BPS * 20 + PF_BUDGET_BURST + 1000);
    /* The frontend relay is a 256-line ring regardless of line length, and
     * thr/path metadata lines are ~100 bytes. Drain a full burst with 100-byte
     * lines: one burst plus one 50 ms pump read stays under half the ring. */
    {
        unsigned lines = 0;
        fake_tsc += 600ull * 1000 * PF_TSC_KHZ;
        (void)pf_tokens();
        while (pf_tokens() > 0) { pf_spend(100); lines++; }
        assert(lines <= PF_BUDGET_BURST / PF_LINE_COST_MIN + 1);
        assert(lines + PF_BUDGET_BPS / 20 / PF_LINE_COST_MIN < 256 / 2);
    }
    assert(sent >= (uint64_t)PF_BUDGET_BPS * 20 * 95 / 100);

    /* A long idle gap refills at most one burst. */
    fake_tsc += 600ull * 1000 * PF_TSC_KHZ;
    assert(pf_tokens() <= PF_BUDGET_BURST);

    /* Eviction frees the ring and accounts every row under its own kind. */
    memset(&bank, 0, sizeof(bank));
    bank.records.tickets = ((uint64_t)1 << 32) | 6;
    bank.cpu_records.tickets = ((uint64_t)1 << 32) | 2;
    for (unsigned i = 0; i < 4; i++) { bank.row[i].kind = 0x10 + (i & 1); bank.ready[i] = 1; }
    bank.row[4].kind = 0x20;   /* row 4 is still being written by a producer */
    bank.row[PF_EVENT_RECORDS].kind = 0x30; bank.ready[PF_EVENT_RECORDS] = 1;
    bank.row[PF_EVENT_RECORDS + 1].kind = 0x30; bank.ready[PF_EVENT_RECORDS + 1] = 1;
    assert(pf_discard(&bank, 0) == 4 && bank.consumed == 4);
    assert(bank.overflow[0x10] == 2 && bank.overflow[0x11] == 2 && bank.overflow[0x20] == 0);
    assert(pf_discard(&bank, 0) == 0);
    assert(pf_discard(&bank, 1) == 2 && bank.cpu_consumed == 2 && bank.overflow[0x30] == 2);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='core-pf-budget-') as directory:
    src = Path(directory) / 'budget.c'
    exe = Path(directory) / 'budget'
    src.write_text(budget_fixture)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-fsanitize=address,undefined', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('core_pf_sampler_host: passed')
