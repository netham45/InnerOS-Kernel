#!/usr/bin/env python3
"""Extract the PS5 adapter's 10.60 kernel facts into a deterministic fragment.

Run with --check to compare a fresh parse against the committed fragment.
"""
import argparse
import collections
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
BASELINE = '62bc541a997d7ccd7a31bf27dc291d261209c683'
OUT = ROOT / 'ps5/fw/registry.d/core_adapters.json'
TARGET = ROOT / 'core/target/ps5'
LEDGER = ROOT / 'ps5/iface/ps5_bindings.json'


def source_lines(file):
    path = file.relative_to(ROOT).as_posix()
    return subprocess.check_output(['git', 'show', f'{BASELINE}:{path}'], cwd=ROOT, text=True).splitlines()


def struct_layout(lines, tag):
    """Derive the two native records' offsets from their frozen C declarations."""
    widths = {'ps5_u16': 2, 'short': 2, 'ps5_u32': 4,
              'ps5_u64': 8, 'long long': 8}
    opener = f'struct {tag} {{'
    start = next((i for i, text in enumerate(lines) if text.strip() == opener), None)
    if start is None:
        raise ValueError(f'missing {opener}')
    offsets, pos, alignment = {}, 0, 1
    for text in lines[start + 1:]:
        if text.strip() == '};':
            offsets['size'] = (pos + alignment - 1) & -alignment
            return offsets
        declaration = re.match(r'\s*(ps5_u16|short|ps5_u32|ps5_u64|long long)\s+(\w+)\s*;', text)
        if not declaration:
            raise ValueError(f'{tag}: unsupported declaration {text}')
        width = widths[declaration[1]]
        alignment = max(alignment, width)
        pos = (pos + width - 1) & -width
        offsets[declaration[2]] = pos
        pos += width
    raise ValueError(f'unterminated {opener}')
DEFINE = re.compile(r'^\s*#define\s+(\w+)\s+(.+?)\s*(?:/\*|$)')
NUMBER = re.compile(r'^(0x[0-9a-fA-F]+|[0-9]+)(?:ull|ul|u|ll|l)?$', re.I)
BYTES = re.compile(r'^\{\s*((?:0x[0-9a-fA-F]{2}\s*,?\s*)+)\}$')
FILES = sorted(set(TARGET.glob('ps5_ad_*.h')) | {
    TARGET / p for p in ('ps5_abi.h', 'ps5_adapt.h', 'ps5_adapt.c', 'ps5_mm_adapt.h',
                         'ps5_pri.h', 'ps5_ptpool.h', 'ps5_cpu.inc',
                         'ps5_ram.c', 'mm_pte.h', 'ps5_exit.c',
                         'ps5_netprobe.c', 'ps5_mm_selftest.c',
                         'ps5_ad_fdnet.c', 'ps5_ad_bridgenet.c',
                         'ps5_ad_shmkq.c', 'ps5_ad_shmmap.c', 'ps5_epladder.c',
                         'ps5_ram.h', 'ps5_blkprobe.c', 'ps5_proctest.c', 'ps5_prof.c',
                         'ps5_ptpool.c', 'ps5_ad_fpu.c')
} | {ROOT / 'core/host/host_thread.c'})
SKIP = re.compile(r'_(?:H|EINVAL|ENOSYS|EIO|ENOMEM|EACCES|EPROCLIM|MAX|VERIFY_PROLOGUE|LOG_FIRST|LOG_EVERY|SAMPLES|FLOOR|FLOOR_EXT|SLACK|MIN_BYTES|MAX_BYTES|RECORDS|SCRATCH_USE|OFF_ACT|OFF_OLD|CHUNK|NLEVELS|SV_PDES)$|^PS5_(?:ACC_|HALT_BOOST|PTRES_|KVA_GROWTH|DMAP_SW_MAX|LDT_E|FPU_E|SHMMAP_E|FDNET_E|BRIDGENET_E|SHMKQ_E|SIG_.*(?:SCRATCH|OFF_)|WINDOW_NONE)')
POLICY_ONLY = {'PS5_EXIT_RETRY_LOG', 'PS5_GDT_PROLOGUE_LEN',
               'PS5_LDT_PROLOGUE_LEN', 'KQ_MAXEV', 'KQ_NEVENTS'}
DATA_NAMES = {'PS5_RAW_PT_POOL', 'PS5_RAW_DMAP_IDX_PML4', 'PS5_RAW_DMAP_IDX_PDP', 'PS5_RAW_KERNEL_PMAP', 'PS5_RAW_EXT_STATE_SIZE', 'PS5_TH1_RAW_MAX_THREADS', 'PS5_LDT_RAW_DT_LOCK', 'PS5_LDT_RAW_MAX_LDT', 'PS5_AD_FPU_RAW_XSAVE_ENABLED', 'PS5_AD_FPU_RAW_XCR0_MASK', 'PS5_AD_FPU_RAW_MXCSR_MASK', 'PS5_AD_FPU_RAW_SAVE_CAP'}
# Data-space RAW names outside the common RAW_<name> naming pattern.
DATA_ENDINGS = ('RAW_XSAVE_ENABLED', 'RAW_XCR0_MASK', 'RAW_MXCSR_MASK', 'RAW_SAVE_CAP', 'RAW_MAX_THREADS', 'RAW_MAX_LDT', 'RAW_DT_LOCK', 'RAW_EXT_STATE_SIZE', 'RAW_DMEM_UNITS', 'RAW_DMEM_AVAILABLE', 'RAW_DMAP_IDX_PML4', 'RAW_DMAP_IDX_PDP', 'RAW_KERNEL_PMAP', 'RAW_PT_POOL')
ALIASES = {'PS5_RAW_MTX_LOCK':'mtx_lock_flags_', 'PS5_RAW_MTX_UNLOCK':'mtx_unlock_flags_', 'PS5_FDNET_RAW_MTX_LOCK':'mtx_lock_flags_', 'PS5_FDNET_RAW_MTX_UNLOCK':'mtx_unlock_flags_', 'PS5_SHMKQ_RAW_MTX_LOCK':'mtx_lock_flags_', 'PS5_SHMKQ_RAW_MTX_UNLOCK':'mtx_unlock_flags_', 'PS5_SHMMAP_RAW_MTX_LOCK':'mtx_lock_flags_', 'PS5_SHMMAP_RAW_MTX_UNLOCK':'mtx_unlock_flags_', 'PS5_LDT_RAW_MTX_LOCK':'mtx_lock_flags_', 'PS5_LDT_RAW_MTX_UNLOCK':'mtx_unlock_flags_'}
EXTRA_DEFINES = {
    'ps5_ad_fdnet.c', 'ps5_ad_bridgenet.c', 'ps5_ad_shmkq.c',
    'ps5_ad_shmmap.c', 'ps5_exit.c', 'ps5_netprobe.c', 'ps5_mm_selftest.c',
    'ps5_epladder.c', 'ps5_ram.c', 'ps5_prof.c',
    'ps5_proctest.c', 'ps5_blkprobe.c',
}
EXTRA_PREFIXES = ('TD_', 'SB_', 'FILE_', 'RIGHTS_', 'SHMFD_', 'OBJ_', 'PGO_',
                  'PG_', 'LOCK_WORD_', 'EH_', 'COPYOUT_', 'KERNEL_ONLY_',
                  'KQ_', 'BRIDGE_', 'SOCK_', 'UPCALL_', 'PROC_MTX', 'SO_FLAGS',
                  'PROTO_FLAGS', 'SO_PCB', 'SO_PROTO', 'NP_PROC_', 'NP_FDT_',
                  'PM_RES', 'MSG_SONY_', 'LOCK_STRIPE', 'EL_PROC_', 'EL_VM_',
                  'EL_SIGACTS_', 'EL_G_', 'EL_PASID_', 'PTE_', 'DOMAIN_',
                  'RUNSTATE_', 'SIGPIPE_', 'SO_OPTIONS', 'AF_UNIX_', 'SOCK_DGRAM_',
                  'FALLOC_', 'DTYPE_', 'FFLAG_', 'PR_CONNREQUIRED', 'FGET_',
                  'FWRITE', 'SHM_ANON_', 'O_RDWR_', 'SHM_MODE_', 'SHMFD_SIZE',
                  'EV_', 'NOTE_', 'PQ_', 'NP_PAGE', 'EL_RF', 'EL_P_PID',
                  'EL_WEXITED', 'EL_WNOHANG', 'EL_SIGMAX', 'EL_SIGKILL',
                  'PT_RF', 'PT_P_PID', 'PT_WEXITED', 'PT_WNOHANG', 'BP_O_RDWR')
OFFSET_OWNERS = {
    'PS5_DESC_FLAGS': ('vm_page', 'flags'),
    'DOMAIN_VALID': ('vm_domain', 'valid'),
    'FILE_COUNT': ('file', 'f_count'),
    'FILE_FLAG': ('file', 'f_flag'),
    'FILE_DATA': ('file', 'f_data'),
    'FILE_TYPE': ('file', 'f_type'),
    'KQ_REFCNT': ('kqueue', 'refcnt'),
    'KQ_STATE': ('kqueue', 'state'),
    'KQ_LOCK': ('kqueue', 'lock_word'),
    'SHMFD_SIZE': ('shmfd', 'size'),
    'SO_OPTIONS': ('socket', 'so_options'),
    'NP_FDT_FLAGS': ('filedesc_table', 'flags'),
    'OBJ_LOCK': ('vm_object', 'lock_word'),
    'OBJ_TYPE': ('vm_object', 'type'),
    'PG_BUSY': ('vm_page', 'busy'),
    'PG_DIRTY': ('vm_page', 'dirty'),
    'PGO_HASPAGE': ('pagerops', 'pgo_haspage'),
    'PGO_UNSWAPPED': ('pagerops', 'pgo_pageunswapped'),
    'PM_RES': ('pmap', 'resident_count'),
    'PROC_MTX': ('proc', 'lock_word'),
    'PS5_PROC_LOCK_WORD': ('proc', 'lock_word'),
    'PG_PHYS': ('vm_page', 'phys_addr'),
    'PG_VALID': ('vm_page', 'valid'),
    'PROTO_FLAGS': ('protosw', 'flags'),
    'SB_FLAGS': ('sockbuf', 'flags'),
    'SB_UPCALL_AR': ('sockbuf', 'upcall_arg'),
    'SB_UPCALL_FN': ('sockbuf', 'upcall_fn'),
    'SHMFD_KMAP': ('shmfd', 'kmappings'),
    'SHMFD_OBJECT': ('shmfd', 'object'),
    'SO_PCB': ('socket', 'so_pcb'),
    'SO_PROTO': ('socket', 'so_proto'),
    'SB_LOCK': ('sockbuf', 'lock_word'),
    'SO_FLAGS10': ('socket', 'flags10'),
    'SO_FLAGS12': ('socket', 'flags12'),
    'PS5_TH1_INFO_TYPE': ('proc_info', 'type'),
    'PS5_SV_FETCH': ('sysentvec', 'sv_fetch_syscall_args'),
    'PS5_T2_FRAME_BELOW_PCB': ('thread', 'frame_below_pcb'),
    'TD_PROC': ('thread', 'td_proc'),
    'TD_RETVAL0': ('thread', 'td_retval'),
    'TD_UCRED': ('thread', 'td_ucred'),
    'SOCKOPT_DIR': ('sockopt', 'dir'),
    'SOCKOPT_LEVEL': ('sockopt', 'level'),
    'SOCKOPT_NAME': ('sockopt', 'name'),
    'SOCKOPT_VAL': ('sockopt', 'val'),
    'SOCKOPT_VALSIZE': ('sockopt', 'valsize'),
    'SOCKOPT_TD': ('sockopt', 'td'),
    'KEVENT_IDENT': ('kevent', 'ident'),
    'KEVENT_FILTER': ('kevent', 'filter'),
    'KEVENT_FLAGS': ('kevent', 'flags'),
    'KEVENT_FFLAGS': ('kevent', 'fflags'),
    'KEVENT_DATA': ('kevent', 'data'),
    'KEVENT_UDATA': ('kevent', 'udata'),
}
INLINE = {
    'ps5_adapt.c': {152: [('thread', 'td_pending_interrupt', '0x47c'), ('thread', 'td_pending_trap', '0x480')],
                    153: [('thread', 'td_copy_gate_a', '0x13c'), ('thread', 'td_copy_gate_b', '0x138')],
                    190: [('vm_page', 'domain', '0x6b')], 202: [('vm_page', 'domain', '0x6b')]},
    'ps5_mm_selftest.c': {80: [('vm_page', 'phys_addr', '0x30')],
                          341: [('vm_page', 'phys_addr', '0x30')],
                          355: [('vm_page', 'phys_addr', '0x30')]},
    'ps5_ram.c': {802: [('pmap', 'resident_count', '0x50')],
                  1097: [('vm_page', 'phys_addr', '0x30')]},
    'ps5_ram_selftest.c': {
        139: [('vm_page', 'phys_addr', '0x30')],
        153: [('vm_page', 'phys_addr', '0x30')],
        155: [('vm_page', 'phys_addr', '0x30')],
    },
    'ps5_proctest.c': {60: [('proc', 'p_pptr', '0xe0'), ('proc', 'p_reaper', '0x100')],
                       63: [('proc', 'state', '0xb8')],
                       73: [('proc', 'p_pptr', '0xe0')]},
}
INLINE_OFFSETS = {
    'ps5_blkprobe.c': {72: [('ucred', 'cr_authid', '0x58')]},
    'ps5_ptpool.c': {500: [('ptpool_node', 'domain', '0x2d')]},
    'ps5_ram.c': {188: [('vm_domain_record', 'end', '8')]},
    'ps5_netprobe.c': {
        488: [('cmsghdr', 'level', '4')],
        489: [('cmsghdr', 'type', '8')],
        490: [('cmsghdr', 'data', '16')],
        514: [('cmsghdr', 'level', '4')],
        515: [('cmsghdr', 'type', '8')],
        519: [('cmsghdr', 'data', '16')],
        520: [('cmsghdr', 'data', '16')],
        526: [('cmsghdr', 'data', '16')],
    },
}
INLINE_SIZES = {
    'ps5_netprobe.c': {
        477: [('cmsghdr_rights', '20')],
        478: [('cmsghdr_rights_space', '24')],
        486: [('cmsghdr_rights_space', '24')],
        491: [('cmsghdr_rights_space', '24')],
        509: [('cmsghdr_header', '12')],
        516: [('cmsghdr_header', '12')],
    },
}
INLINE_LAYOUT = {
    'ps5_ad_fdnet.c': {
        68: [('sockopt', 'dir', '0')], 69: [('sockopt', 'level', '4')],
        70: [('sockopt', 'name', '8')],
        76: [('sockopt', 'size', '0x28')],
        77: [('sockopt', 'val', '0x10'), ('sockopt', 'valsize', '0x18')],
        78: [('sockopt', 'td', '0x20')],
    },
    'ps5_ad_shmkq.c': {
        51: [('kevent', 'ident', '0')],
        58: [('kevent', 'size', '0x20')],
        59: [('kevent', 'filter', '8'), ('kevent', 'flags', '0xa')],
        60: [('kevent', 'fflags', '0xc'), ('kevent', 'data', '0x10')],
        61: [('kevent', 'udata', '0x18')],
    },
}
INLINE_CONST = {
    'ps5_ad_fdnet.c': {
        26: [('kern_sendit_sony_errno', '167')],
        31: [('msg_nosignal_bit', '0x00020000')],
        33: [('so_nosigpipe_bit', '0x800')],
        34: [('accept4_inherit', '1')],
        452: [('socket_send_gate', '0x800000')],
        453: [('socket_send_setflag', '0x10000')],
        464: [('socket_send_clear_mask', '0x7f')],
    },
    'ps5_ad_bridgenet.c': {
        22: [('sock_cloexec_bit', '0x10000000')],
        25: [('o_cloexec_flag', '0x100000')],
        31: [('fionbio_com', '0x8004667e')],
    },
    'ps5_ad_shmkq.c': {
        45: [('kq_closing', '0x10')],
        69: [('ev_oneshot', '0x0010')],
        70: [('ev_clear', '0x0020')],
        71: [('ev_error', '0x4000')],
        73: [('note_trigger', '0x01000000')],
    },
    'ps5_proctest.c': {111: [('ps_cldsigign', '4')]},
    'ps5_ram.c': {802: [('resident_count_per_large_page', '128')]},
    'ps5_ad_fpu.c': {
        96: [('native_mxcsr_default', '0x1f80'), ('native_mxcsr_extended', '0x9fc0')],
        118: [('native_mxcsr_default', '0x1f80'), ('native_mxcsr_extended', '0x9fc0')],
    },
    'mm_proj_target.inc': {383: [('leaf_2m_frame', '0x000fffffffe00000')]},
    'ps5_ad_shmmap.c': {161: [('page_lock_stripe_shift', '15')]},
    'ps5_epladder.c': {486: [('sigstop', '17')], 507: [('sigstop', '17')], 938: [('ps_cldsigign', '4')]},
    'ps5_netprobe.c': {534: [('cmsg_align_mask', '7')]},
    'ps5_prof.c': {235: [('runstate_can_run', '2'), ('runstate_runq', '3')]},
    'ps5_pri.c': {
        186: [('td_flags_lent', '1')],
        272: [('td_flags_lent', '1')],
        382: [('td_flags_lent', '1')],
        494: [('runstate_can_run', '2'), ('runstate_runq', '3')],
        502: [('runstate_can_run', '2'), ('runstate_runq', '3')],
        515: [('td_flags_lent', '1')],
        563: [('td_flags_lent', '1')],
        576: [('runstate_can_run', '2'), ('runstate_runq', '3')],
        583: [('runstate_can_run', '2'), ('runstate_runq', '3')],
        622: [('td_flags_lent', '1')],
        798: [('td_flags_lent', '1')],
    },
}


def extract():
    ledger = json.loads(LEDGER.read_text())['records']
    by_value = collections.defaultdict(list)
    for row in ledger:
        if row.get('status') == 'proven':
            value = row.get('address') or row.get('offset') or row.get('value')
            if isinstance(value, (str, int)):
                try:
                    by_value[int(value, 0) if isinstance(value, str) else value].append(row)
                except ValueError:
                    pass
    records = {}
    for file in FILES:
        for line, text in enumerate(source_lines(file), 1):
            match = DEFINE.match(text)
            if not match:
                continue
            symbol, expression = match.groups()
            if not (symbol.startswith('PS5_') or symbol in ('DOMAIN_BASE', 'DOMAIN_STRIDE', 'DOMAIN_VALID', 'DOMAIN_RECSZ', 'HOST_PCB_RSP', 'USER_END', 'LEAF_2M_FRAME', 'LEAF_1G_FRAME') or (file.name in EXTRA_DEFINES and symbol.startswith(EXTRA_PREFIXES))):
                continue
            if file.name == 'ps5_abi.h' and not symbol.startswith(('PS5_RAW_', 'PS5_TD_', 'PS5_PROC_', 'PS5_SV_', 'PS5_TEXT_FETCH', 'PS5_CFI_TABLE', 'PS5_DMEM_')):
                continue
            if file.name == 'ps5_ram.h' and symbol != 'PS5_DESC_BYTES':
                continue
            if (SKIP.search(symbol) and symbol not in ('EL_VM_MAX', 'PS5_TH1_EPROCLIM')) or symbol.endswith('_H') or symbol in POLICY_ONLY:
                continue
            literal = NUMBER.fullmatch(expression.strip())
            byte_match = BYTES.fullmatch(expression.strip())
            shift = re.fullmatch(r'\(1(?:u|ull) << (\d+)\)', expression.strip())
            if not (literal or byte_match or shift):
                continue
            if byte_match:
                kind, space, value = 'bytes', 'none', ''.join(f'{int(x,16):02x}' for x in re.findall(r'0x[0-9a-fA-F]{2}', byte_match[1]))
            else:
                number = int(literal[1], 0) if literal else 1 << int(shift[1])
                if 'RAW' in symbol or symbol.startswith('EL_G_') or symbol in ('PS5_TEXT_FETCH_THUNK', 'PS5_BRIDGENET_SOCKETOPS', 'PS5_SHMKQ_THUNK_KEVENT_COPYOUT', 'PS5_SHMKQ_THUNK_TABLE', 'PS5_FDNET_UPCALL_TABLE', 'PS5_SHMMAP_DATA_PAGER_OPS', 'PS5_SHMMAP_DATA_PAGE_LOCKS', 'PS5_SHMMAP_CFI_HASPAGE', 'PS5_SHMMAP_CFI_UNSWAPPED', 'DOMAIN_BASE'):
                    if symbol == 'PS5_RAW_DMEM_AVAILABLE':
                        kind, space = 'func', 'text'
                    elif symbol.startswith('EL_G_') or symbol in DATA_NAMES or (symbol.endswith(DATA_ENDINGS) and symbol != 'PS5_RAW_DMEM_AVAILABLE') or '_DATA_' in symbol or symbol in ('PS5_BRIDGENET_SOCKETOPS', 'DOMAIN_BASE', 'PS5_RAW_DMAP_PML4_IDX', 'PS5_RAW_DMAP_PDP_IDX', 'PS5_RAW_DMEM_UNITS'):
                        kind, space = 'data', 'data'
                    elif 'TABLE' in symbol or '_CFI_' in symbol:
                        kind, space = 'cfi_table', 'text'
                    else:
                        kind, space = 'func', 'text'
                elif any(word in symbol for word in ('_SIZE', '_BYTES', '_STRIDE', '_RECSZ', '_CHUNK', '_PAGE', '_GROUP', '_SLOT')):
                    kind, space = 'size', 'none'
                elif symbol != 'PS5_TH1_INFO_TYPE_SPECIAL' and (symbol.startswith('EL_') or any(word in symbol for word in ('_TD_', '_PROC_', '_PCB_', '_P_', '_SB_', '_OFF', '_LOCK_WORD', '_PML4', '_DOMAIN', '_POOL_', '_NODE_', '_INFO_TYPE')) or symbol == 'HOST_PCB_RSP'):
                    kind, space = 'off', 'none'
                else:
                    kind, space = 'const', 'none'
                value = hex(number)
            if symbol in OFFSET_OWNERS:
                kind, space = 'off', 'none'
            rows = by_value.get(int(value, 16), []) if kind != 'bytes' else []
            candidates = [r for r in rows if ((kind == 'func' and r['kind'] == 'function') or (kind == 'data' and r['kind'] == 'symbol') or (kind == 'off' and r['kind'] == 'kabi_offset') or (kind == 'size' and r['kind'] == 'size'))]
            hint = ALIASES.get(symbol)
            if hint:
                candidates = [r for r in candidates if r['id'].endswith(hint)]
            elif kind in ('func', 'data') and len(candidates) != 1:
                candidates = []  # Do not assign an unrelated equal-address ledger row.
            elif kind == 'off':
                suffix = symbol.lower().split('_')
                candidates = [r for r in candidates if r['id'].split('.')[-1].lower().replace('_', '') in ''.join(suffix) or ''.join(suffix[-2:]) in r['id'].lower().replace('_', '')]
            else:
                candidates = []  # Equal numeric values do not establish equal layout semantics.
            if len(candidates) == 1:
                ident = candidates[0]['id']
            else:
                stem = symbol.lower().removeprefix('ps5_')
                stem = stem.replace('_raw_', '_').replace('_raw', '').removeprefix('raw_')
                prefix = {'func':'func', 'data':'data', 'off':'off', 'size':'size', 'const':'const', 'bytes':'bytes', 'cfi_table':'cfi.table'}[kind]
                ident = 'ps5.' + prefix + '.' + stem
            if kind in ('func', 'data') and not candidates:
                ident = next((prior for prior, row in records.items()
                              if row['kind'] == kind and row['value'] == value), ident)
            if symbol == 'PS5_TEXT_FETCH_THUNK':
                ident = 'ps5.func.fetch_syscall_args_thunk'
            if symbol == 'PS5_SHMMAP_DATA_PAGE_LOCKS':
                ident = 'symbol.pa_lock'
            if symbol == 'EL_PROC_ZOMBIE':
                ident, kind = 'ps5.const.proc_zombie', 'const'
            if symbol == 'EL_PASID_NQ':
                ident, kind = 'ps5.const.pasid_nq', 'const'
            if symbol == 'AF_UNIX_DOMAIN':
                ident, kind = 'ps5.const.af_unix_domain', 'const'
            if symbol in ('EV_ONESHOT_V', 'EV_CLEAR_V', 'EV_ERROR_V', 'NOTE_TRIGGER_V'):
                ident = 'ps5.const.' + symbol.lower().removesuffix('_v')
            if symbol == 'PS5_TH1_EPROCLIM':
                ident = 'ps5.const.th1_eproclim'
            if symbol.startswith(('EL_PROC_', 'EL_VM_', 'EL_SIGACTS_', 'EL_PASID_')) and kind == 'off':
                pieces = symbol.lower().split('_')
                owner = {'proc':'proc', 'vm':'vmspace', 'sigacts':'sigacts',
                         'pasid':'pasid'}[pieces[1]]
                ident = 'ps5.off.' + owner + '.' + '_'.join(pieces[2:])
            if symbol in OFFSET_OWNERS:
                owner, field = OFFSET_OWNERS[symbol]
                ident = ('kabi.offset.vm_page.phys_addr' if (owner, field) == ('vm_page', 'phys_addr')
                         else f'ps5.off.{owner}.{field}')
            if symbol == 'FILE_DATA':
                ident = 'kabi.offset.file.f_data'
            if symbol in ('PS5_DESC_STRIDE', 'PS5_DESC_BYTES'):
                ident = 'kabi.size.vm_page'
            if symbol == 'PS5_SIG_ACTSIZE':
                ident, kind = 'kabi.size.sigaction', 'size'
            if symbol in ('TD_PROC', 'TD_RETVAL0', 'TD_UCRED'):
                ident = {'TD_PROC': 'kabi.offset.thread.td_proc',
                         'TD_RETVAL0': 'kabi.offset.thread.td_retval',
                         'TD_UCRED': 'kabi.offset.thread.td_ucred'}[symbol]
            if symbol in ('PS5_FDNET_UPCALL_THUNKS', 'PS5_SHMKQ_THUNKS'):
                ident = 'ps5.const.upcall_thunks'
            if symbol.startswith(('EL_RF', 'PT_RF', 'EL_P_PID', 'PT_P_PID',
                                  'EL_WEXITED', 'PT_WEXITED', 'EL_WNOHANG',
                                  'PT_WNOHANG', 'EL_SIGMAX', 'EL_SIGKILL')):
                ident = 'ps5.const.' + symbol.split('_', 1)[1].lower()
                if symbol == 'EL_SIGMAX':
                    ident = 'ps5.const.sigrtmax'
                kind = 'const'
            if symbol == 'BP_O_RDWR':
                ident, kind = 'ps5.const.o_rdwr_flag', 'const'
            if symbol in ('PS5_P_PID', 'PS5_P_ALL'):
                ident, kind = 'ps5.const.' + symbol.removeprefix('PS5_').lower(), 'const'
            if symbol == 'PS5_SV_FETCH':
                ident = 'kabi.offset.sysentvec.sv_fetch_syscall_args'
            if symbol == 'PG_SZ':
                ident = 'ps5.const.vm_page_size'
            if symbol == 'NP_PAGE':
                ident, kind = 'ps5.const.vm_page_size', 'const'
            if symbol == 'RUNSTATE_RUNNING':
                ident = 'helpers.thread.running_state'
            if ident in records and (records[ident]['kind'], records[ident]['value']) != (kind, value):
                raise ValueError(f'conflicting semantic ID {ident}: {symbol}')
            consumer = {'path':file.relative_to(ROOT).as_posix(), 'line':line, 'symbol':symbol}
            if ident not in records:
                owner = (ident.split('.')[2] if ident.startswith('kabi.offset.') else
                         ident.split('.')[2] if ident.startswith('kabi.size.') else
                         ident.split('.')[2] if kind in ('off', 'size') else None)
                records[ident] = dict(id=ident, kind=kind, space=space, value=value,
                                      struct=owner, consumers=[], origin='sony' if any(w in symbol for w in ('CFI_', 'CPUMODE', 'PT_POOL', 'DOMAIN_', 'SHMMAP_CFI', 'UPCALL', 'SHMKQ_THUNK', 'TH1_INFO', 'DMEM_', 'PASID_', 'PROC_P570', 'PROC_P3C0', 'PROC_GATE', 'SO_FLAGS')) else 'fb',
                                      boot_variant=any(w in symbol for w in ('DMAP_IDX', 'MAX_THREADS')), notes='')
            records[ident]['consumers'].append(consumer)
    for name, sites in INLINE.items():
        file = TARGET / name
        lines = source_lines(file)
        for line, facts in sites.items():
            for owner, field, value in facts:
                if value not in lines[line - 1]:
                    raise ValueError(f'{name}:{line}: expected {value}')
                ident = ('kabi.offset.vm_page.phys_addr' if owner == 'vm_page' and field == 'phys_addr'
                         else 'inline.struct.proc.p_pptr' if (owner, field) == ('proc', 'p_pptr')
                         else f'ps5.off.{owner}.{field}')
                if ident not in records:
                    records[ident] = dict(id=ident, kind='off', space='none', value=value,
                                          struct=owner, consumers=[], origin='sony',
                                          boot_variant=False, notes='')
                if records[ident]['value'] != value:
                    raise ValueError(f'{name}:{line}: incompatible {ident}')
                records[ident]['consumers'].append(dict(path=file.relative_to(ROOT).as_posix(),
                                                        line=line, symbol=field))
    for name, sites in INLINE_OFFSETS.items():
        file = TARGET / name
        lines = source_lines(file)
        for line, facts in sites.items():
            for owner, field, value in facts:
                if value not in lines[line - 1]:
                    raise ValueError(f'{name}:{line}: expected {value}')
                ident = f'ps5.off.{owner}.{field}'
                if ident not in records:
                    records[ident] = dict(id=ident, kind='off', space='none', value=hex(int(value, 0)),
                                          struct=owner, consumers=[], origin='fb' if owner == 'cmsghdr' else 'sony',
                                          boot_variant=False, notes='')
                if int(records[ident]['value'], 16) != int(value, 0):
                    raise ValueError(f'{name}:{line}: incompatible {ident}')
                records[ident]['consumers'].append(dict(path=file.relative_to(ROOT).as_posix(),
                                                        line=line, symbol=field))
    for name, sites in INLINE_SIZES.items():
        file = TARGET / name
        lines = source_lines(file)
        for line, facts in sites.items():
            for field, value in facts:
                if value not in lines[line - 1]:
                    raise ValueError(f'{name}:{line}: expected {value}')
                ident = f'ps5.size.{field}'
                if ident not in records:
                    records[ident] = dict(id=ident, kind='size', space='none', value=hex(int(value, 0)),
                                          struct='cmsghdr', consumers=[], origin='fb',
                                          boot_variant=False, notes='')
                if int(records[ident]['value'], 16) != int(value, 0):
                    raise ValueError(f'{name}:{line}: incompatible {ident}')
                records[ident]['consumers'].append(dict(path=file.relative_to(ROOT).as_posix(),
                                                        line=line, symbol=field))
    for name, sites in INLINE_LAYOUT.items():
        file = TARGET / name
        lines = source_lines(file)
        layout = {owner: struct_layout(lines, {'sockopt': 'fdnet_sockopt',
                                               'kevent': 'shmkq_kevent'}[owner])
                  for facts in sites.values() for owner, _, _ in facts}
        for line, facts in sites.items():
            for owner, field, value in facts:
                text = lines[line - 1]
                if layout[owner].get(field) != int(value, 0):
                    raise ValueError(f'{name}:{line}: derived {owner}.{field} != {value}')
                if value not in text and not (field in text and field != 'size'):
                    raise ValueError(f'{name}:{line}: expected {field}={value}')
                kind = 'size' if field == 'size' else 'off'
                ident = f'ps5.{kind}.{owner}' + ('' if field == 'size' else f'.{field}')
                if ident not in records:
                    records[ident] = dict(id=ident, kind=kind, space='none', value=hex(int(value, 0)),
                                          struct=owner, consumers=[], origin='sony',
                                          boot_variant=False, notes='')
                if int(records[ident]['value'], 16) != int(value, 0):
                    raise ValueError(f'{name}:{line}: incompatible {ident}')
                records[ident]['consumers'].append(dict(path=file.relative_to(ROOT).as_posix(),
                                                        line=line, symbol=field))
    for name, sites in INLINE_CONST.items():
        file = TARGET / name
        lines = source_lines(file)
        for line, facts in sites.items():
            for field, value in facts:
                if value not in lines[line - 1]:
                    raise ValueError(f'{name}:{line}: expected {value}')
                ident = f'ps5.const.{field}'
                if ident not in records:
                    records[ident] = dict(id=ident, kind='const', space='none', value=hex(int(value, 0)),
                                          struct=None, consumers=[], origin='fb' if field in ('sigstop', 'runstate_can_run', 'runstate_runq', 'td_flags_lent', 'cmsg_align_mask') else 'sony',
                                          boot_variant=False, notes='')
                records[ident]['consumers'].append(dict(path=file.relative_to(ROOT).as_posix(),
                                                        line=line, symbol=field))
    bound_file = ROOT / 'ps5/fw/registry.d/core_bound.json'
    if bound_file.exists():
        bound = {row['id']: row for row in json.loads(bound_file.read_text())['records']}
        by_address = collections.defaultdict(list)
        for other in bound.values():
            if other['kind'] in ('func', 'data', 'cfi_table'):
                by_address[(other['kind'], other['value'])].append(other)
        for ident, row in list(records.items()):
            matches = by_address.get((row['kind'], row['value']), [])
            if len(matches) != 1 or matches[0]['id'] == ident:
                continue
            canonical = matches[0]['id']
            if canonical in records:
                records[canonical]['consumers'].extend(row['consumers'])
            else:
                row['id'] = canonical
                records[canonical] = row
            del records[ident]
        for ident, row in records.items():
            if ident in bound:
                other = bound[ident]
                for key in ('kind', 'space', 'value', 'struct'):
                    if row[key] != other[key]:
                        raise ValueError(f'incompatible shared fact {ident}: {key}: {row[key]} != {other[key]}')
                for key in ('origin', 'boot_variant'):
                    row[key] = other[key]
    for ident, aliases in {
        'ps5.data.dmap_pml4_idx': ['ps5.data.dmap_pml4_slot'],
        'ps5.data.dmap_pdp_idx': ['ps5.data.dmap_pdpt_slot'],
        'symbol.pa_lock': ['ps5.data.shmmap_data_page_locks'],
    }.items():
        if ident in records:
            records[ident]['aliases'] = aliases
    return {'schema':1, 'area':'core_adapters', 'records':sorted(records.values(), key=lambda r:r['id'])}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true', help='reparse sources and compare with saved fragment')
    args = parser.parse_args()
    result = extract()
    rendered = json.dumps(result, indent=2) + '\n'
    if args.check:
        if not OUT.exists() or OUT.read_text() != rendered:
            print(f'mismatch: {OUT}', file=sys.stderr)
            return 1
    else:
        OUT.parent.mkdir(parents=True, exist_ok=True)
        OUT.write_text(rendered)
    print(dict(sorted(collections.Counter(r['kind'] for r in result['records']).items())))
    return 0


if __name__ == '__main__':
    sys.exit(main())
