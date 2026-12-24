#!/usr/bin/env python3
"""PS5 P0 table checker (plan section 6, step P0; offline, nothing runs on a console).

Given a JSON file with the PS5 kernel addresses (struct lkl_kimports) and structure offsets / sizes / constants
(struct lkl_kabi) taken from the user's kernel dump, check every field the CURRENT headers require:

  core/include/lkl_kimports.h   LKL_KIMPORTS_VERSION, LKL_KIMPORTS_REQUIRED / LKL_KIMPORTS_OPTIONAL
  core/include/lkl_kabi.h       LKL_KABI_VERSION, LKL_KABI_OFFSETS / _OPTIONAL_OFFSETS / _SIZES / _CONSTS

The headers are parsed, not copied, so the checker follows the contract automatically.  Findings are ERRORS (the table
cannot be loaded: missing / zero / out-of-range / implausible values) or WARNINGS (values that differ from what both
FreeBSD 11.4 and 14.4 have, or that look suspicious: confirm them against the dump).

Exit status: 0 no errors (warnings allowed unless --strict), 1 errors (or warnings with --strict), 2 usage / unreadable
input.  Input format: docs/PS5_TABLE_CHECK.md.  Example input: tools/ps5-table-check.template-11.4.json
(a real native FreeBSD 11.4 table, for the format only: its numbers are NOT PS5 values).
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ABSENT = 0xffffffff
DEFAULT_KERNEL_RANGE = (0xffffffff80000000, 0xffffffffffffffff)

# Constants that are legitimately 0 on some FreeBSD versions / by design.
ZERO_OK_CONSTS = {
    'M_EXEC',       # 11.x: no such malloc flag, the kernel heap is executable
    'SRQ_HOLDTD',   # 11.x: sched_add never unlocks the thread lock
    'UTICK_NS',     # 0 = utime accounting off
    'SO_RCV',       # 14.x: enum sb_which { SO_RCV, SO_SND } = 0, 1
    'LDT_MAX',      # machdep.max_ldt_segment (read at load time): 0 = unknown, the core assumes nothing about the native LDT size
}
# Constants that must be a small set of values on every FreeBSD amd64 kernel (11.4 and 14.4 agree): a mismatch is a warning.
EXPECT_CONSTS = {
    'T_PAGEFLT': {12},
    'SY_THR_STATIC': {1},
    'TF_HASSEGS': {1},
    'PS_NOCLDWAIT': {1},
    'SA_NODEFER': {0x10},
    'P_HADTHREADS': {0x80},
    'PCATCH': {0x100},
    'MAXCOMLEN': {19},
    'UIO_SYSSPACE': {1},
    'TDP_EXECVMSPC': {0x40000000},
    'LDT_MAX': {512},       # the stock machdep.max_ldt_segment of 11.4 and 14.4 (a read-only boot tunable: a different value is legitimate, confirm against the dump)
}
SELECTOR_CONSTS = ('UFSSEL', 'UGSSEL', 'UCODESEL', 'UDATASEL')          # amd64 user selectors: RPL 3
# Pointer / 64-bit valued fields: the offset must be 8-byte aligned.
POINTER_FIELDS = {
    'proc': {'p_sysent', 'p_vmspace', 'p_emuldata', 'p_sigacts', 'p_ucred', 'p_threads', 'p_siglist', 'p_handler'},
    'thread': {'td_frame', 'td_pcb', 'td_emuldata', 'td_proc', 'td_lock', 'td_kstack', 'td_ucred', 'td_retval', 'td_sa'},
    'pcb': {'pcb_fsbase', 'pcb_gsbase', 'pcb_onfault', 'pcb_save'},
    'sysentvec': {'sv_table', 'sv_sendsig', 'sv_fetch_syscall_args', 'sv_set_syscall_retval', 'sv_minuser', 'sv_maxuser',
                  'sv_trap', 'sv_onexit', 'sv_ontdexit', 'sv_onexec', 'sv_thread_detach'},
    'sysent': {'sy_call'},
    'trapframe': {'tf_rdi', 'tf_rsi', 'tf_rdx', 'tf_rcx', 'tf_r8', 'tf_r9', 'tf_rax', 'tf_rbx', 'tf_rbp', 'tf_r10', 'tf_r11',
                  'tf_r12', 'tf_r13', 'tf_r14', 'tf_r15', 'tf_addr', 'tf_rip', 'tf_rflags', 'tf_rsp'},
    'file': {'f_data'},
    'uio': {'uio_iov', 'uio_offset', 'uio_resid', 'uio_td'},
    'vm_page': {'phys_addr'},
    'pcpu': {'pc_curthread'},
    'syscall_args': {'callp', 'args'},
    'ksiginfo': {'ksi_addr'},
}
# Fields that legitimately share an offset inside one struct (markers / unions / first-member aliases).
ALIAS_OK = {
    ('thread', 'td_endzero', 'td_startcopy'),
    ('thread', 'td_endcopy', 'td_pcb'),             # td_endcopy marks the end of the copied area = the first member after it
    ('mtx', 'lock_object', 'mtx_lock'),
}
# Known PS5 values (plan section 6 P0): a mismatch under --target ps5 is a warning.
KNOWN_PS5 = {'proc.p_vmspace': 0x200, 'proc.p_sysent': 0xa00}
UNSIZED_WARN = 0x1800       # offsets in structs the table gives no size for (proc, thread, pcb, ...)
UNSIZED_ERROR = 0x4000


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', text)


def macro_body(text, name):
    """Text of `#define NAME(X) \\ ...` up to the first line that does not end in a backslash."""
    m = re.search(r'#define\s+' + re.escape(name) + r'\(X\)\s*\\\n', text)
    if not m:
        raise SystemExit('header contract changed: macro %s not found' % name)
    body = []
    for line in text[m.end():].split('\n'):
        body.append(line)
        if not line.rstrip().endswith('\\'):
            break
    return strip_comments('\n'.join(body).replace('\\\n', '\n'))


def parse_headers(include_dir):
    kimp = (include_dir / 'lkl_kimports.h').read_text()
    kabi = (include_dir / 'lkl_kabi.h').read_text()
    h = {}
    h['kimports_version'] = int(re.search(r'#define\s+LKL_KIMPORTS_VERSION\s+(\d+)u', kimp).group(1))
    h['kabi_version'] = int(re.search(r'#define\s+LKL_KABI_VERSION\s+(\d+)u', kabi).group(1))
    # kimports lists are one-line macros (`#define LKL_KIMPORTS_OPTIONAL(X) X(printf)  /* ... */`)
    one = re.search(r'#define\s+LKL_KIMPORTS_OPTIONAL\(X\)([^\n]*)', kimp)
    h['kimports_optional'] = re.findall(r'X\((\w+)\)', strip_comments(one.group(1)))
    h['kimports_required'] = re.findall(r'X\((\w+)\)', macro_body(kimp, 'LKL_KIMPORTS_REQUIRED'))
    h['kimports_loader'] = re.findall(r'X\((\w+)\)', re.search(r'#define\s+LKL_KIMPORTS_LOADER\(X\)([^\n]*)', kimp).group(1))
    h['kabi_offsets'] = re.findall(r'X\((\w+),\s*(\w+)\)', macro_body(kabi, 'LKL_KABI_OFFSETS'))
    h['kabi_optional'] = re.findall(r'X\((\w+),\s*(\w+)\)', macro_body(kabi, 'LKL_KABI_OPTIONAL_OFFSETS'))
    h['kabi_cap_stack_syscall_args'] = int(re.search(
        r'#define\s+LKL_KABI_CAP_STACK_SYSCALL_ARGS\s+(0x[0-9a-fA-F]+)u', kabi).group(1), 16)
    h['kabi_sizes'] = re.findall(r'X\((\w+)\)', macro_body(kabi, 'LKL_KABI_SIZES'))
    h['kabi_consts'] = re.findall(r'X\((\w+)\)', macro_body(kabi, 'LKL_KABI_CONSTS'))
    # Loader-supplied imports: not kernel symbols (docs/KERNEL_LKL_KPI.md "both tiers" thunks and the loader-owned malloc type);
    # on the PS5 the loader image provides them, so their address need not be in the kernel range.
    supplied = {n for n in ('m_lkl', 'page_block_alloc', 'page_block_free', 'free_soname', 'solisten_upcall_set')}
    h['loader_supplied'] = supplied
    return h


def to_int(value):
    if value is None:
        return None
    if isinstance(value, bool):
        raise ValueError('boolean')
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        return int(value.strip(), 0)
    raise ValueError('not an integer: %r' % (value,))


class Report:
    def __init__(self):
        self.errors = []
        self.warnings = []

    def error(self, where, msg):
        self.errors.append({'where': where, 'message': msg})

    def warn(self, where, msg):
        self.warnings.append({'where': where, 'message': msg})


def check(table, h, target, rep):
    rng = DEFAULT_KERNEL_RANGE
    if 'kernel_range' in table:
        try:
            lo, hi = (to_int(x) for x in table['kernel_range'])
            rng = (lo, hi)
        except Exception as e:                                  # noqa: BLE001
            rep.error('kernel_range', 'unreadable: %s' % e)
    # ---- versions -------------------------------------------------------------------------------------------------
    for key, want in (('kimports_version', h['kimports_version']), ('kabi_version', h['kabi_version'])):
        got = table.get(key)
        if got is None:
            rep.error(key, 'missing (the headers require version %d)' % want)
        else:
            try:
                if to_int(got) != want:
                    rep.error(key, 'table is version %s, the current header requires %d: regenerate the table' % (got, want))
            except ValueError as e:
                rep.error(key, str(e))
    # ---- imports --------------------------------------------------------------------------------------------------
    imports = table.get('kimports')
    if not isinstance(imports, dict):
        rep.error('kimports', 'missing or not an object {name: address}')
        imports = {}
    required = h['kimports_required']
    optional = h['kimports_optional']
    seen_addr = {}
    for name in required + optional:
        is_opt = name in optional
        if name not in imports or imports[name] is None:
            if not is_opt:
                rep.error('kimports.' + name, 'required import missing')
            continue
        try:
            addr = to_int(imports[name])
        except ValueError as e:
            rep.error('kimports.' + name, str(e))
            continue
        if addr == 0:
            if not is_opt:
                rep.error('kimports.' + name, 'zero address (a NULL required import jumps to address 0 inside the kernel)')
            continue
        if name in h['loader_supplied']:
            if addr < rng[0] or addr > rng[1]:
                if addr >= 1 << 64 or addr < 0:
                    rep.error('kimports.' + name, 'not a 64-bit address: 0x%x' % addr)
                else:
                    rep.warn('kimports.' + name, 'loader-supplied object at 0x%x is outside the kernel range [0x%x, 0x%x]: '
                             'fine only if it lives in the loader image' % (addr, rng[0], rng[1]))
            continue
        if addr < rng[0] or addr > rng[1]:
            rep.error('kimports.' + name, 'address 0x%x is outside the kernel range [0x%x, 0x%x]' % (addr, rng[0], rng[1]))
            continue
        seen_addr.setdefault(addr, []).append(name)
    for addr, names in seen_addr.items():
        if len(names) > 1:
            rep.warn('kimports', 'imports %s share address 0x%x (aliases or a copy-paste error: confirm in the dump)'
                     % (', '.join(sorted(names)), addr))
    known = set(required + optional)
    for name in imports:
        if name not in known:
            rep.warn('kimports.' + name, 'not a field of the current lkl_kimports.h (stale entry?)')
    # ---- kabi -----------------------------------------------------------------------------------------------------
    kabi = table.get('kabi')
    if not isinstance(kabi, dict):
        rep.error('kabi', 'missing or not an object {offsets, sizes, consts}')
        return
    try:
        capabilities = to_int(kabi.get('capabilities'))
        if capabilities is None:
            raise ValueError('capability bitmask absent')
        if capabilities < 0 or capabilities > 0xffffffff or (
                capabilities & ~h['kabi_cap_stack_syscall_args']):
            rep.error('kabi.capabilities', 'unknown KABI capability bit')
    except ValueError:
        capabilities = None
        rep.error('kabi.capabilities', 'missing or invalid KABI capability bitmask')
    offsets = kabi.get('offsets') or {}
    sizes = kabi.get('sizes') or {}
    consts = kabi.get('consts') or {}
    for sect, val in (('offsets', offsets), ('sizes', sizes), ('consts', consts)):
        if not isinstance(val, dict):
            rep.error('kabi.' + sect, 'not an object')
    if not (isinstance(offsets, dict) and isinstance(sizes, dict) and isinstance(consts, dict)):
        return
    size_vals = {}
    for s in h['kabi_sizes']:
        key = s
        if key not in sizes or sizes[key] is None:
            rep.error('kabi.sizes.' + s, 'missing')
            continue
        try:
            v = to_int(sizes[key])
        except ValueError as e:
            rep.error('kabi.sizes.' + s, str(e))
            continue
        if v <= 0 or v > 0x10000:
            rep.error('kabi.sizes.' + s, 'implausible sizeof %d' % v)
            continue
        size_vals[s] = v
    for s in sizes:
        if s not in h['kabi_sizes']:
            rep.warn('kabi.sizes.' + s, 'not a size of the current lkl_kabi.h (stale entry?)')
    optional_set = {'%s.%s' % p for p in h['kabi_optional']}
    if capabilities is not None and not (capabilities & h['kabi_cap_stack_syscall_args']):
        try:
            td_sa = to_int(offsets.get('thread.td_sa'))
        except ValueError:
            td_sa = ABSENT
        if td_sa == ABSENT:
            rep.error('kabi.offsets.thread.td_sa',
                      'embedded syscall-args capability requires native td_sa offset')
    by_struct = {}
    for s, f in h['kabi_offsets'] + h['kabi_optional']:
        key = '%s.%s' % (s, f)
        is_opt = key in optional_set
        val = offsets.get(key)
        if val is None:
            if not is_opt:
                rep.error('kabi.offsets.' + key, 'required offset missing')
            continue
        try:
            off = to_int(val)
        except ValueError as e:
            rep.error('kabi.offsets.' + key, str(e))
            continue
        if off == ABSENT:
            if not is_opt:
                rep.error('kabi.offsets.' + key, 'ABSENT (0xffffffff) but the field is required')
            continue
        if off < 0 or off > 0xffff:
            rep.error('kabi.offsets.' + key, 'implausible offset %d' % off)
            continue
        if s in size_vals:
            if off >= size_vals[s]:
                rep.error('kabi.offsets.' + key, 'offset 0x%x is outside sizeof(struct %s) = 0x%x' % (off, s, size_vals[s]))
                continue
        elif off > UNSIZED_ERROR:
            rep.error('kabi.offsets.' + key, 'offset 0x%x is implausibly large for struct %s' % (off, s))
            continue
        elif off > UNSIZED_WARN:
            rep.warn('kabi.offsets.' + key, 'offset 0x%x is unusually large for struct %s: confirm against the dump' % (off, s))
        if f in POINTER_FIELDS.get(s, ()) and off % 8 != 0:
            rep.error('kabi.offsets.' + key, 'offset 0x%x of a pointer/64-bit field is not 8-byte aligned' % off)
        if target == 'ps5' and key in KNOWN_PS5 and off != KNOWN_PS5[key]:
            rep.warn('kabi.offsets.' + key, 'plan section 6 lists the known PS5 value 0x%x, the table has 0x%x'
                     % (KNOWN_PS5[key], off))
        by_struct.setdefault(s, {}).setdefault(off, []).append(f)
    for s, offs in by_struct.items():
        for off, fields in offs.items():
            if len(fields) > 1:
                ok = any(set(fields) >= set(alias[1:]) and alias[0] == s for alias in ALIAS_OK)
                if not ok:
                    rep.warn('kabi.offsets', 'struct %s: %s share offset 0x%x (copy-paste error?)'
                             % (s, ', '.join(sorted(fields)), off))
    for key in offsets:
        if key not in {'%s.%s' % p for p in h['kabi_offsets'] + h['kabi_optional']}:
            rep.warn('kabi.offsets.' + key, 'not a field of the current lkl_kabi.h (stale entry?)')
    for c in h['kabi_consts']:
        if c not in consts or consts[c] is None:
            rep.error('kabi.consts.' + c, 'missing')
            continue
        try:
            v = to_int(consts[c])
        except ValueError as e:
            rep.error('kabi.consts.' + c, str(e))
            continue
        if v < 0 or v > 0xffffffff:
            rep.error('kabi.consts.' + c, 'not a 32-bit value: %d' % v)
            continue
        if v == 0 and c not in ZERO_OK_CONSTS:
            rep.error('kabi.consts.' + c, 'zero (only %s may legitimately be 0)' % ', '.join(sorted(ZERO_OK_CONSTS)))
            continue
        if c in EXPECT_CONSTS and v not in EXPECT_CONSTS[c]:
            rep.warn('kabi.consts.' + c, '0x%x differs from FreeBSD 11.4/14.4 (%s): confirm against the dump'
                     % (v, '/'.join('0x%x' % e for e in sorted(EXPECT_CONSTS[c]))))
        if c in SELECTOR_CONSTS and (v & 3) != 3:
            rep.warn('kabi.consts.' + c, '0x%x is not a ring-3 selector (low bits != 3)' % v)
        if c == 'LKL_KICK_SIG' and not 1 <= v <= 127:
            rep.error('kabi.consts.' + c, 'signal number %d out of range 1..127' % v)
    for c in consts:
        if c not in h['kabi_consts']:
            rep.warn('kabi.consts.' + c, 'not a constant of the current lkl_kabi.h (stale entry?)')


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('table', type=Path, help='JSON table (see docs/PS5_TABLE_CHECK.md)')
    ap.add_argument('--headers', type=Path, default=ROOT / 'core' / 'include', help='directory with lkl_kimports.h/lkl_kabi.h')
    ap.add_argument('--target', choices=('ps5', 'native'), help='override the table\'s "target" (ps5 enables the known-value checks)')
    ap.add_argument('--strict', action='store_true', help='warnings fail too')
    ap.add_argument('--json', action='store_true', help='machine-readable report on stdout')
    args = ap.parse_args(argv)
    try:
        table = json.loads(args.table.read_text())
        h = parse_headers(args.headers)
    except (OSError, ValueError, SystemExit) as e:
        print('ps5-table-check: %s' % e, file=sys.stderr)
        return 2
    if not isinstance(table, dict):
        print('ps5-table-check: the table must be a JSON object', file=sys.stderr)
        return 2
    target = args.target or table.get('target', 'ps5')
    rep = Report()
    check(table, h, target, rep)
    total = len(h['kimports_required']) + len(h['kabi_offsets']) + len(h['kabi_sizes']) + len(h['kabi_consts'])
    result = {'target': target, 'kimports_version': h['kimports_version'], 'kabi_version': h['kabi_version'],
              'required_fields': total, 'errors': rep.errors, 'warnings': rep.warnings,
              'ok': not rep.errors and not (args.strict and rep.warnings)}
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print('ps5-table-check: target %s, headers kimports v%d / kabi v%d, %d required fields'
              % (target, h['kimports_version'], h['kabi_version'], total))
        for e in rep.errors:
            print('  ERROR   %-44s %s' % (e['where'], e['message']))
        for w in rep.warnings:
            print('  WARNING %-44s %s' % (w['where'], w['message']))
        print('  %d error(s), %d warning(s): %s' % (len(rep.errors), len(rep.warnings), 'OK' if result['ok'] else 'GAPS'))
    return 0 if result['ok'] else 1


if __name__ == '__main__':
    sys.exit(main())
