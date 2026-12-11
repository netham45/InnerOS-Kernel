#!/usr/bin/env python3
"""Compile the real PF admission and sampling-drop routines against tiny host banks."""
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / 'core/target/ps5/ps5_pf.c').read_text()


def routine(name):
    match = re.search(r'(?m)^(?:static )?(?:int|void)\n' + name +
                      r'\([^;]*?\)\n\{', SOURCE)
    if not match:
        raise AssertionError(f'PF routine missing: {name}')
    start = match.start()
    brace = match.end() - 1
    depth = 0
    for index in range(brace, len(SOURCE)):
        if SOURCE[index] == '{':
            depth += 1
        elif SOURCE[index] == '}':
            depth -= 1
            if depth == 0:
                return SOURCE[start:index + 1]
    raise AssertionError(f'PF routine unterminated: {name}')


fixture = r'''
#include <assert.h>
#include <stdint.h>
#define PF_CLOSED (UINT64_C(1) << 31)
#define PF_COUNT_MASK (PF_CLOSED - 1)
#define PF_EPOCH(w) (((w) + 1) << 32)
#define LKL_PF_CORE_REC 1u
static unsigned enabled = 1;
static int lkl_pf_core_enabled(unsigned bit) { return !!(enabled & bit); }
struct pf_admission { uint64_t tickets; unsigned finished; };
struct pf_bank { struct pf_admission paths; unsigned thinned; };
static struct pf_bank bank;
static int pf_sample_window(uint64_t t, uint64_t *w) { *w = t; return t != 0; }
static struct pf_bank *pf_bank_for(uint64_t w) { (void)w; return &bank; }
''' + routine('pf_claim') + '\n' + routine('lkl_pf_sample_drop') + r'''
int main(void)
{
    bank.paths.tickets = PF_EPOCH(UINT64_C(7));
    lkl_pf_sample_drop(7, 2);
    assert(bank.thinned == 2 && bank.paths.finished == 1);
    assert((bank.paths.tickets & PF_COUNT_MASK) == 1);
    enabled = 0;
    lkl_pf_sample_drop(7, 5);
    assert(bank.thinned == 2 && bank.paths.finished == 1);
    enabled = 1;

    /* A producer delayed until the same bank is recycled must not alter it. */
    bank.paths.tickets = PF_EPOCH(UINT64_C(9));
    lkl_pf_sample_drop(7, 5);
    assert(bank.thinned == 2 && bank.paths.finished == 1);

    /* A sealed bank also rejects unadmitted metadata producers. */
    bank.paths.tickets = PF_EPOCH(UINT64_C(7)) | PF_CLOSED;
    lkl_pf_sample_drop(7, 5);
    assert(bank.thinned == 2 && bank.paths.finished == 1);
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='core-pf-admission-') as temp:
    cfile = Path(temp) / 'admission.c'
    binary = Path(temp) / 'admission'
    cfile.write_text(fixture)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cfile), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('core_pf_admission_host: passed')
