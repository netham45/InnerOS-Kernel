#!/usr/bin/env python3
"""Host-only source assertions and executable BOOT/frontend PF allow-list tests."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
REC = (ROOT / 'core/target/ps5/ps5_pf.c').read_text()
BOOT = (ROOT / 'core/entry/boot.c').read_text()
RECIPE = (ROOT / 'ps5/app/ps5wl_boot_core.c').read_text()
LOG = (ROOT / 'core/host/host_log_layout.h').read_text()


def constant(source, name):
    return int(re.search(r'^#define ' + name + r' (\d+)u?\b', source, re.M).group(1))


def function(source, name):
    start = re.search(r'(?m)^static int ' + name + r'\(', source).start()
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

def public_int_function(source, name):
    start = re.search(r'(?m)^int\n' + name + r'\(', source).start()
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



records = constant(REC, 'PF_RECORDS')
banks = constant(REC, 'PF_BANKS')
tasks = constant(REC, 'PF_TASKS')
paths = constant(REC, 'PF_PATHS')
lines = constant(ROOT.joinpath('core/include/lkl_pf.h').read_text(), 'PF_MAX_LINES')
log_entries = constant(LOG, 'LKL_PF_LOG_ENTRIES')
assert banks * records * 48 <= 24 * 1024  # old: 2 * 131072 * 48 = 12,582,912
assert log_entries * 128 <= 256 * 1024  # old PF log: 2 MiB
assert 'pf_stream(bank, 0)' in REC and 'pf_stream(bank, 1)' in REC
assert 'pf_claim_ring(&bank->records' in REC
assert 'priority != 767u' in ROOT.joinpath('core/target/ps5/ps5_pri.c').read_text()
assert 'sizeof(pf) + sizeof(dump) + sizeof(cpu_snapshot)' in REC
# Conservative static storage bound includes snapshots, path tables, resolver,
# native thread clocks, sampler PC metadata, and the dedicated PF transport.
closed = tasks + 1 + lines
static_bound = (banks * (records * 48 + lines * 48 + records + 0x70a * 4 +
                         paths * (4096 + 16) + 3 * tasks * 16 + 1024) +
                closed * 48 + 2 * tasks * 168 +
                2 * (records + closed) * 12 +
                3 * (records + closed) * 4 + lines * 4 +
                8192 * 48 + lines * 24 + log_entries * 128 + 128 * 1024)
assert static_bound < 5 * 1024 * 1024, static_bound

fixture = '''
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#define LKL_EINVAL EINVAL
#define PF_CORE_REC 1u
#define PF_CORE_PROF 2u
#define PF_CORE_COORD 4u
''' + function(BOOT, 'pf_parse_cmdline') + '\n' + function(RECIPE, 'core_pf_arg') + r'''
#define PF_COUNT_MASK ((UINT64_C(1) << 31) - 1)
#define PF_EPOCH(w) (((uint64_t)(w) + 1) << 32)
#define LKL_PF_CORE_REC 1u
#define LKL_PF_CORE_PROF 2u
static unsigned enabled;
struct pf_bank { struct { uint64_t tickets; } records; };
static struct pf_bank bank;
static int pf_sample_window(uint64_t t, uint64_t *w) { *w = t; return !!t; }
static struct pf_bank *pf_bank_for(uint64_t w) { (void)w; return &bank; }
static int lkl_pf_core_enabled(unsigned bit) { return !!(enabled & bit); }
''' + public_int_function(REC, 'lkl_pf_on') + r'''
int main(void)
{
    unsigned mask;
    char buf[64];
    assert(!pf_parse_cmdline("quiet foo=1", &mask) && mask == 7);
    assert(!pf_parse_cmdline("pf=", &mask) && mask == 0);
    assert(!pf_parse_cmdline("quiet pf=core_rec,core_coord x=1", &mask) && mask == 5);
    assert(!pf_parse_cmdline("pf=core_prof,core_prof", &mask) && mask == 2);
    assert(pf_parse_cmdline("pf=core_rec,", &mask) == EINVAL);
    assert(pf_parse_cmdline("pf=core_unknown", &mask) == EINVAL);
    assert(core_pf_arg(buf, sizeof(buf), NULL) == 0);
    assert(core_pf_arg(buf, sizeof(buf), "core_recc") == -EINVAL);
    assert(core_pf_arg(buf, sizeof(buf), "core_rec,,gpud") == -EINVAL);
    assert(core_pf_arg(buf, sizeof(buf), "gpud,") == -EINVAL);
    assert(core_pf_arg(buf, sizeof(buf), "") == 4 && !strcmp(buf, " pf="));
    assert(core_pf_arg(buf, sizeof(buf), "radv,core_coord,gpud,core_rec,venus") == 23);
    assert(!strcmp(buf, " pf=core_rec,core_coord"));
    assert(!pf_parse_cmdline(buf, &mask) && mask == 5);
    bank.records.tickets = PF_EPOCH(7);
    enabled = LKL_PF_CORE_REC;
    assert(lkl_pf_on(7));
    enabled = LKL_PF_CORE_PROF;
    assert(lkl_pf_on(7));
    enabled = 0;
    assert(!lkl_pf_on(7));
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='core-pf-safe-') as directory:
    source = Path(directory) / 'pf.c'
    binary = Path(directory) / 'pf'
    source.write_text(fixture)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print(f'core_pf_safe_host: passed (producer={banks * records * 48}, static_bound={static_bound})')
