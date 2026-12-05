#!/usr/bin/env python3
"""Extract the 10.60 loader and interface firmware operands into registry fragments."""
import argparse
import collections
import json
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOADER = Path.home() / 'inneros/InnerOS-Loader'
HEX = re.compile(r'0x[0-9a-fA-F]+')
LEDGER = json.loads((ROOT / 'ps5/iface/ps5_bindings.json').read_text())
BY_VALUE = collections.defaultdict(list)
for row in LEDGER['records']:
    number = row.get('address') or row.get('offset') or row.get('value')
    if isinstance(number, str) and number.startswith('0x'):
        BY_VALUE[int(number, 16)].append(row)


def lines(path):
    path = Path(path)
    try:
        relative = path.relative_to(ROOT).as_posix()
    except ValueError:
        return path.read_text().splitlines()
    if relative.startswith(('ps5/iface/', 'ps5/loader-patches/')):
        return subprocess.run(['git', 'show', '62bc541a997d7ccd7a31bf27dc291d261209c683:' + relative], cwd=ROOT,
                              check=True, capture_output=True, text=True).stdout.splitlines()
    return path.read_text().splitlines()


def record(identifier, kind, value, path, line, symbol, struct=None, origin='fb', boot=False, notes=''):
    return dict(id=identifier, kind=kind, space=('text' if kind in ('func', 'cfi_table', 'cfi_route') else 'data' if kind == 'data' else 'none'),
                value=value, struct=struct, consumers=[dict(path=path, line=line, symbol=symbol)],
                origin=origin, boot_variant=boot, notes=notes)


def add(out, identifier, kind, number, path, line, symbol, **kw):
    value = number if isinstance(number, (dict, str)) else ('0x%x' % (number & ((1 << 64) - 1)))
    if identifier in out:
        old = out[identifier]
        if (old['value'], old['kind']) != (value, kind):
            raise ValueError(f'conflicting {identifier}: {old["value"]} vs {value} at {path}:{line}')
        consumer = dict(path=path, line=line, symbol=symbol)
        if consumer not in old['consumers']:
            old['consumers'].append(consumer)
    else:
        out[identifier] = record(identifier, kind, value, path, line, symbol, **kw)


def literal(line, pattern):
    found = re.search(pattern, line)
    if not found:
        raise ValueError(f'missing operand: {line}')
    return int(found.group(1), 0)


def source(out, file, symbol, identifier, kind, pattern=r'(0x[0-9a-fA-F]+|\d+)[uUlL]*\b', **kw):
    for n, text in enumerate(lines(LOADER / file), 1):
        if symbol in text:
            add(out, identifier, kind, literal(text.split('/*')[0], pattern), 'InnerOS-Loader/' + file, n, symbol, **kw)
            return
    raise ValueError(f'missing {file}:{symbol}')


def ledger_id(name, value):
    candidates = BY_VALUE.get(value, ())
    for row in candidates:
        ident = row['id']
        if ident.lower().split('.')[-1] == name.lower() or ident.lower().endswith('.' + name.lower()):
            return ident
    return None


def loader():
    out = {}
    header = 'include/firmware_profile1060.h'
    for macro, kind in [('FIRMWARE','fw'), ('SOC_ID','fw'), ('CPU_COUNT','const'), ('SYSCALL_COUNT','const')]:
        source(out, header, '#define FW1060_' + macro + ' ', 'loader.profile.' + macro.lower(), kind,
               r'\s(0x[0-9a-fA-F]+|\d+)[uUlL]*\b', origin='sony')
    profile = 'firmware_profile1060.c'
    fields = {
        'proc_p_sysent_offset': ('off','kabi.offset.proc.p_sysent','proc'),
        'sysent_offset': ('data','loader.profile.sysent_offset',None),
        'sysent_size': ('size','kabi.size.sysent','sysent'),
        'sy_call_offset': ('off','kabi.offset.sysent.sy_call','sysent'),
        'sysentvec_offset': ('data','loader.profile.sysentvec_offset',None),
        'sysentvec_size': ('size','loader.profile.sysentvec_size','sysentvec'),
        'sysentvec_table_offset': ('off','kabi.offset.sysentvec.sv_table','sysentvec'),
        'router_uap_syscall_backoff': ('off','loader.profile.router_uap_syscall_backoff','syscall_args'),
        'temporary_thunk_offset': ('func','loader.profile.temporary_thunk_offset',None),
        'temporary_landing_offset': ('func','loader.profile.temporary_landing_offset',None),
        'malloc_offset': ('func','kimports.malloc',None),
        'free_offset': ('func','kimports.free',None),
        'malloc_type_offset': ('data','ps5.data.M_TEMP',None),
        'malloc_nowait': ('const','ps5.const.M_NOWAIT',None),
        'malloc_waitok': ('const','ps5.const.M_WAITOK',None),
        'malloc_zero': ('const','ps5.const.M_ZERO',None),
        'thread_retval0_offset': ('off','kabi.offset.thread.td_retval','thread'),
        'all_core_guest_tlb_offset': ('func','loader.profile.all_core_guest_tlb_offset',None),
        'all_core_instruction_offset': ('func','loader.profile.all_core_instruction_offset',None),
    }
    for n, text in enumerate(lines(LOADER / profile), 1):
        m = re.match(r'\s*\.(\w+)\s*=\s*(0x[\da-fA-F]+|\d+)[uUlL]*\b', text)
        if m and m[1] in fields:
            kind, ident, struct = fields[m[1]]
            val = int(m[2], 0)
            note = ''
            if m[1] in ('sysent_offset','sysentvec_offset'):
                val += 0xcc0000
                note = 'Profile is DATA_BASE-relative; add 0xcc0000 for raw image offset (ps5/KNOWN_FACTS.md:55).'
            add(out, ident, kind, val, 'InnerOS-Loader/' + profile, n, m[1], struct=struct, notes=note)
        if '.router_path_offsets' in text:
            sequence = HEX.findall(text + lines(LOADER / profile)[n])
            for i, raw in enumerate(sequence):
                add(out, f'loader.profile.router_path_{i}', 'func', int(raw, 16), 'InnerOS-Loader/' + profile, n + (i == 3), 'router_path_offsets', origin='sony')
        if '.thunk_offset' in text or '.landing_offset' in text:
            if n >= 31 and n <= 62:
                index = sum('.thunk_offset' in x for x in lines(LOADER / profile)[30:n]) - 1
                field = 'thunk' if '.thunk_offset' in text else 'landing'
                add(out, f'loader.profile.cfi_pair_{index}_{field}', 'func', int(HEX.search(text)[0], 16), 'InnerOS-Loader/' + profile, n, field, origin='sony')
        if ('.thunk_bytes' in text or '.temporary_thunk_bytes' in text) and '{' in text:
            index = sum('.thunk_offset' in x for x in lines(LOADER / profile)[30:n]) - 1
            ident = 'loader.profile.temporary_thunk_bytes' if n == 28 else f'loader.profile.cfi_pair_{index}_thunk_bytes'
            raw = re.findall(r'0x([\da-fA-F]{2})', text)
            add(out, ident, 'bytes', ''.join(raw).lower(), 'InnerOS-Loader/' + profile, n, 'thunk_bytes', origin='sony')
        if '.landing_bytes = CC32' in text or '.temporary_landing_bytes = CC32' in text:
            index = sum('.thunk_offset' in x for x in lines(LOADER / profile)[30:n]) - 1
            ident = 'loader.profile.temporary_landing_bytes' if n == 29 else f'loader.profile.cfi_pair_{index}_landing_bytes'
            add(out, ident, 'bytes', 'cc' * 32, 'InnerOS-Loader/' + profile, n, 'landing_bytes', origin='sony', notes='CC32 defined at firmware_profile1060.c:5-9.')
    for file, key, ident, struct in [('include/paging.h','KERNEL_OFFSET_PROC_P_VMSPACE','kabi.offset.proc.p_vmspace','proc'),
                                    ('include/paging.h','KERNEL_OFFSET_VMSPACE_VM_PMAP','helpers.vm_map.pmap','vm_map'),
                                    ('include/paging.h','KERNEL_OFFSET_PMAP_PM_PML4','ps5.off.pmap.pm_pml4','pmap')]:
        source(out, file, key + ' ', ident, 'off', r'\s(0x[\da-fA-F]+)', struct=struct,
               notes=('vm_map is vmspace member 0; +0x1d8 is the pmap pointer, not embedded vmspace.vm_pmap +0x2e8 (docs/PS5_FW_DISCOVERY_PLAN.md:238).' if ident == 'helpers.vm_map.pmap' else ''))
    for file, terms in [('loader_runtime_support1060.inc', [('proc0 + 0x200','kabi.offset.proc.p_vmspace','proc'),('vmspace + 0x1d8','helpers.vm_map.pmap','vm_map')]),
                        ('loader_bootstrap1060.inc',[('pmap + 0x20','ps5.off.pmap.pm_pml4','pmap'),('pmap + 0x28','ps5.off.pmap.pm_cr3','pmap'),('file_data + 0x10','loader.profile.pipe_file_buffer','pipe')])]:
        for n, text in enumerate(lines(LOADER / file),1):
            for term, ident, struct in terms:
                if term in text:
                    add(out, ident, 'off', int(HEX.search(term)[0],16),'InnerOS-Loader/'+file,n,term,struct=struct)
                    if ident == 'loader.profile.pipe_file_buffer':
                        # 10.60 pipe resize: store buffer at +0x10 and its uint32
                        # capacity at +0x0c (raw 0x80f4e1/0x80f4e5).
                        image = Path.home() / 'ps5_kernel/kernel_1060.bin'
                        with image.open('rb') as kernel:
                            kernel.seek(0x80f4e1)
                            witness = kernel.read(8)
                        if witness != bytes.fromhex('488943104489730c'):
                            raise ValueError('10.60 pipe buffer/capacity layout witness changed')
                        add(out, 'loader.profile.pipe_buffer_capacity', 'off', 0xc,
                            'InnerOS-Loader/'+file,n,'pipe_buffer.capacity',struct='pipe',
                            notes='Capacity is inferred from the 10.60 image, not a pre-cutover literal: pipe resize at raw 0x80f4e1 stores buffer at +0x10, and 0x80f4e5 stores uint32 capacity at +0x0c; this source line consumes the same pipe object.')
    patches = {'10-ack-channel': [('0x3425d70','loader.profile.allproc','data')],
               '40-core-mode': [('CORE_DATA_HZ_OFFSET','kimports.hz','data'),('CORE_DATA_MP_NCPUS_OFFSET','kimports.mp_ncpus','data'),('CORE_DATA_TICKS_OFFSET','kimports.ticks','data')],
               '92-sync-pmap-arg': [('0x8e2ef0','loader.profile.all_core_guest_tlb_offset','func')],
               '93-bootstrap-harden': [('0x8e2ef0','loader.profile.all_core_guest_tlb_offset','func')],
               '99zzzz-layout-reload': [('RP_PMAP_INVALIDATE_4K_OFFSET','loader.profile.pmap_invalidate_4k','func')]}
    for name, entries in patches.items():
        path = ROOT / f'ps5/loader-patches/standalone-{name}.patch'
        for n, text in enumerate(lines(path),1):
            if not text.startswith('+') or text.startswith('+++'):
                continue
            for marker, ident, kind in entries:
                if marker in text and HEX.search(text):
                    add(out,ident,kind,literal(text,r'(0x[\da-fA-F]+)'),str(path.relative_to(ROOT)),n,marker,
                        boot=ident == 'kimports.ticks')
    return out


def iface():
    out = {}
    path = ROOT / 'ps5/iface/runtime/cfi_route.h'
    names = ('ext_free','soupcall','sysent','sv_trap','sv_retval')
    for n, text in enumerate(lines(path),1):
        if 40 <= n <= 44:
            vals = [int(v,16) for v in HEX.findall(text.split('/*')[0])]
            if len(vals) != 4:
                raise ValueError(f'route at {n}')
            add(out,'ps5.cfi.route.iface.'+names[n-40],'cfi_route',dict(zip(('table','entries','thunk','landing'),map(lambda v:f'0x{v:x}',vals))),str(path.relative_to(ROOT)),n,names[n-40],origin='sony')
    known = {'PS5_ROUTE_KERNEL_PMAP_OFFSET':('ps5.data.kernel_pmap','data'),
             'PS5_ROUTE_DMAP_PML4_SLOT_OFFSET':('ps5.data.dmap_pml4_slot','data'),
             'PS5_ROUTE_DMAP_PDPT_SLOT_OFFSET':('ps5.data.dmap_pdpt_slot','data'),
             'PS5_ROUTE_PMAP_ROOT_FIELD':('ps5.off.pmap.pm_pml4','off'),
             'PS5_ROUTE_PMAP_INVALIDATE_ALL':('loader.profile.all_core_guest_tlb_offset','func'),
             'PS5_ROUTE_ALL_CORE_INSTRUCTION':('loader.profile.all_core_instruction_offset','func')}
    for n,text in enumerate(lines(path),1):
        for macro,(ident,kind) in known.items():
            if text.startswith('#define '+macro+' '):
                add(out,ident,kind,literal(text,r'\s(0x[\da-fA-F]+|\d+)[uUlL]*\b'),str(path.relative_to(ROOT)),n,macro,
                    struct='pmap' if kind=='off' else None,origin='sony' if kind=='const' else 'fb',boot='DMAP_' in macro)
    golden = next(image for image in json.loads((ROOT/'ps5/fw/corpus.json').read_text())['images']
                  if image['golden'] and image['name'] == '10.60')
    envelope = {'0x3c8c000':('ps5.const.kernel_image_bytes',int(golden['size'])),
                '0xcc0000':('ps5.const.kernel_text_bytes',int(golden['text_end'],0))}
    for file in sorted((ROOT/'ps5/iface/families').glob('*.h')):
        for n,text in enumerate(lines(file),1):
            m = re.match(r'#define (PS5_THUNK_\w+_OFFSET)\s+(0x[\da-fA-F]+)',text)
            if m:
                add(out,'ps5.func.'+m[1][4:].lower(),'func',int(m[2],16),str(file.relative_to(ROOT)),n,m[1],origin='sony')
            if file.name == 'function_vm.h' and text.startswith('#define PS5_VM_PAGE_SIZE '):
                add(out,'ps5.const.vm_page_size','const',literal(text,r'(0x[\da-fA-F]+)'),str(file.relative_to(ROOT)),n,'PS5_VM_PAGE_SIZE',origin='sony')
            if '0x10000' in text and ('flags' in text or file.name == 'layout_sync.h') and not text.lstrip().startswith(('*','/*','//')):
                add(out,'ps5.const.lock_initialized','const',0x10000,str(file.relative_to(ROOT)),n,'lock_object.flags')
            # Direct ABI operands in the fixture bodies (not builder -D macros).
            direct_constants = {
                '0x3454f8e9': ('ps5.const.malloc_type_magic', 'malloc_type.ks_magic'),
                '0x20000': ('ps5.const.thread_create_bound', 'thread_create.flags'),
                '0x20080': ('ps5.const.sosend_kernel_flags', 'sosend.flags'),
                '0x100000': ('ps5.const.openat_kernel_flags', 'openat.flags'),
                '0x20000000': ('ps5.const.socket_nonblock_flag', 'socket.flags'),
            }
            code = text.split('/*')[0].split('//')[0]
            for raw,(ident,value) in envelope.items():
                if re.search(r'(?<![\da-fA-F])'+raw+r'(?![\da-fA-F])',code,flags=re.I):
                    if int(raw,16) != value:
                        raise ValueError(f'{file}:{n}: literal differs from golden image envelope')
                    add(out,ident,'const',value,str(file.relative_to(ROOT)),n,ident,
                        origin='sony',notes='Golden 10.60 image extent from ps5/fw/corpus.json; resolved from the image context, not a fixed ABI constant.')
            for raw,(ident,symbol) in direct_constants.items():
                if raw == '0x20000' and file.name != 'function_proc_thread.h':
                    continue
                if re.search(r'(?<![\da-fA-F])'+raw+r'(?![\da-fA-F])',code,flags=re.I):
                    add(out,ident,'const',int(raw,16),str(file.relative_to(ROOT)),n,symbol)
            if file.name == 'function_misc.h' and 'error >= 0x20000' in code:
                add(out,'ps5.const.fpu_owned_none','const',0x20000,str(file.relative_to(ROOT)),n,'fpugetregs.owned_none')
                add(out,'ps5.const.fpu_owned_pcb','const',0x20002,str(file.relative_to(ROOT)),n,'fpugetregs.owned_pcb')
            if file.name == 'function_misc.h' and 'wait6(td,' in text and '0x11' in text:
                add(out,'ps5.const.wait6_nohang_wexited','const',0x11,str(file.relative_to(ROOT)),n,'wait6.options')
            if file.name == 'function_misc.h' and ('0x020000000000000' in code or '0x0400000000000000' in code):
                cap_rights = {
                    '0x0200000000000003':'cap_read_write',
                    '0x0200000000000002':'cap_write',
                    '0x0200000000000001':'cap_read',
                    '0x0400000000000000':'cap_index_tag',
                }
                for raw,name in cap_rights.items():
                    if raw.lower() in code.lower():
                        add(out,'ps5.const.'+name,'const',int(raw,16),str(file.relative_to(ROOT)),n,name)
            # Observed FreeBSD/Sony ABI bits in live native call sites.
            if file.name == 'function_file_vfs.h':
                if re.search(r'\b0x400\b',code):
                    add(out,'ps5.const.namei_hasbuf','const',0x400,str(file.relative_to(ROOT)),n,'cn_flags.HASBUF')
                if '0xffffffdf' in code:
                    value = next(row['value'] for row in LEDGER['records'] if row['id'] == 'loader.NDF_ONLY_PNBUF')
                    add(out,'loader.NDF_ONLY_PNBUF','const',int(value),str(file.relative_to(ROOT)),n,'NDF_ONLY_PNBUF')
                if '0xe8' in code and ('for (n' in code or 'n <' in code):
                    add(out,'ps5.off.nameidata.guard_tail_start','off',0xe8,str(file.relative_to(ROOT)),n,'nameidata.fixture_tail',
                        struct='nameidata',notes='Fixture starts its tail canary after the nameidata bytes it initializes.')
                if '((void *)nd, 0, 0x40' in code:
                    add(out,'ps5.const.ndinit_flags','const',0x40,str(file.relative_to(ROOT)),n,'NDINIT.flags')
                if 'PS5_BINDING_INLINE_STRUCT_VNODE_V_TYPE_FIELD_OFFSET) == 4' in code:
                    add(out,'ps5.const.vchr','const',4,str(file.relative_to(ROOT)),n,'vnode.v_type.VCHR')
            if file.name == 'function_sync.h' and re.search(r'\b0x11\b',code) and 's.word' in code:
                add(out,'ps5.const.sx_shared_word','const',0x11,str(file.relative_to(ROOT)),n,'sx.sx_lock')
            if file.name == 'function_socket.h':
                if '0x4004667f' in code:
                    add(out,'ps5.const.FIONREAD','const',0x4004667f,str(file.relative_to(ROOT)),n,'FIONREAD')
                if '0x41' in code and ('events' in code or 'sopoll' in code or '(so, 0x41' in code):
                    add(out,'ps5.const.poll_read_events','const',0x41,str(file.relative_to(ROOT)),n,'sopoll.events')
                if ('PS5_BINDING_HELPERS_FILE_F_FLAG_FIELD_OFFSET), 2, 4)' in code or
                    'PS5_BINDING_HELPERS_FILE_F_TYPE_FIELD_OFFSET) == 2' in code):
                    add(out,'ps5.const.dtype_socket','const',2,str(file.relative_to(ROOT)),n,'file.f_type.DTYPE_SOCKET')
            flag_sites = {
                '0x101': ('ps5.const.malloc_nowait_zero','malloc.flags'),
                '0x102': ('ps5.const.malloc_waitok_zero','malloc.flags'),
            }
            for raw,(ident,symbol) in flag_sites.items():
                if re.search(r'(?<![\da-fA-F])'+raw+r'(?![\da-fA-F])',code,flags=re.I):
                    add(out,ident,'const',int(raw,16),str(file.relative_to(ROOT)),n,symbol)
            if 'pause' in code or (file.name in ('function_socket.h','function_time.h','function_sync.h','layout_signal.h')
                                   and any(token in code for token in ('"ifaceio"', 'wall == 3', '"ifaceslp"', '0x100);'))):
                for raw,ident in [('0x100','ps5.const.pause_hardclock'),
                                  ('0x800','ps5.const.pause_catch')]:
                    if re.search(r'(?<![\da-fA-F])'+raw+r'(?![\da-fA-F])',code,flags=re.I):
                        add(out,ident,'const',int(raw,16),str(file.relative_to(ROOT)),n,'pause.flags')
            if file.name == 'function_vm.h':
                vm_operands = {
                    '0x203': ('ps5.const.pmap_enter_flags','const',None),
                    '0x260': ('ps5.const.vm_alloc_flags','const',None),
                    '0x7fffffffe0': ('ps5.const.pte_for_va_mask','const',None),
                }
                for raw,(ident,kind,owner) in vm_operands.items():
                    if re.search(r'(?<![\da-fA-F])'+raw+r'(?![\da-fA-F])',code,flags=re.I):
                        add(out,ident,kind,int(raw,16),str(file.relative_to(ROOT)),n,ident,struct=owner,origin='sony')
                if 'alloc_zero ==' in code and '0x40' in code:
                    add(out,'ps5.const.vm_alloc_zero','const',0x40,str(file.relative_to(ROOT)),n,'alloc_zero')
                if '0x200 | alloc_zero | alloc_wired' in code:
                    add(out,'ps5.const.vm_alloc_nobusy','const',0x200,str(file.relative_to(ROOT)),n,'vm_page_alloc_contig.flags')
                if 'alloc_wired ==' in code and '0x20' in code:
                    add(out,'ps5.const.vm_alloc_wired','const',0x20,str(file.relative_to(ROOT)),n,'alloc_wired')
                if 'PS5_BINDING_HELPERS_VM_PAGE_LOCK_STRIPES_DATA_OFFSET' in code and '* 0x40' in code:
                    add(out,'ps5.size.vm_page_lock_stripe','size',0x40,str(file.relative_to(ROOT)),n,'vm_page_lock_stripe',struct='vm_page_lock_stripe',origin='sony')
                    add(out,'ps5.off.vm_page_lock_stripe.lock','off',0x18,str(file.relative_to(ROOT)),n,'vm_page_lock_stripe.lock',struct='vm_page_lock_stripe',origin='sony')
    clone = ROOT/'ps5/iface/runtime/clone_extension.h'
    native = {'IFACE_CLONE_NATIVE_VECTOR_BYTES':('loader.profile.sysentvec_size','size','sysentvec'),
              'IFACE_CLONE_NATIVE_SENDSIG_FIELD_OFFSET':('kabi.offset.sysentvec.sv_sendsig','off','sysentvec')}
    for n,text in enumerate(lines(clone),1):
        for macro,(ident,kind,owner) in native.items():
            if text.startswith('#define '+macro+' '):
                add(out,ident,kind,literal(text,r'(0x[\da-fA-F]+)'),str(clone.relative_to(ROOT)),n,macro,struct=owner)
    wait = ROOT/'ps5/iface/runtime/callback_wait.h'
    for n,text in enumerate(lines(wait),1):
        if 'pause_sbt(' in text and re.search(r'\b0x100\b',text):
            add(out,'ps5.const.pause_hardclock','const',0x100,str(wait.relative_to(ROOT)),n,'pause.flags')
    # Mirror build_iface_module.py:89-230. The approved family manifests select
    # executable typed cases; their supporting_bindings supply additional
    # compiler -D operands that are not themselves dispatched cases.
    approved = json.loads((ROOT/'ps5/iface/approved_families.json').read_text())['families']
    proofs = {row['id']: row for row in LEDGER['records']}
    proofs.update({f'helpers.{name}': dict(row, id=f'helpers.{name}')
                   for name,row in LEDGER['helpers'].items()})
    macros = {}
    def bind(macro, proof):
        if proof['status'] != 'proven':
            return
        address = proof.get('address')
        if address and proof.get('address_space') in ('text','data'):
            kind = 'func' if proof['address_space'] == 'text' else 'data'
            number = int(address, 0)
        elif isinstance(proof.get('offset'), int):
            kind, number = 'off', proof['offset']
        elif isinstance(proof.get('value'), (int,str)):
            try:
                number = int(proof['value'], 0) if isinstance(proof['value'], str) else proof['value']
            except ValueError:
                return
            kind = 'size' if proof['id'].startswith('kabi.size.') else 'const'
        else:
            return
        previous = macros.get(macro)
        if previous and previous != (proof['id'],kind,number):
            raise ValueError(f'colliding generated macro: {macro}')
        macros[macro] = proof['id'],kind,number
    direct = ('kimports.nanouptime','kimports.nanotime','kimports.arc4rand',
              'symbol.hz','kimports.hz','symbol.tick_sbt','symbol.stathz',
              'kimports.mp_ncpus','symbol.mp_ncpus')
    for ident in direct:
        proof = proofs[ident]
        stem = re.sub(r'[^A-Za-z0-9]+','_',ident).strip('_').upper()
        bind('PS5_BINDING_'+stem+'_'+proof['address_space'].upper()+'_OFFSET',proof)
    bind('PS5_IFACE_RETVAL0_OFFSET', proofs['kabi.offset.thread.td_retval'])
    invariants = {'pcpu_curthread':'kabi.offset.pcpu.pc_curthread',
                  'proc_pid':'kabi.offset.proc.p_pid','thread_proc':'kabi.offset.thread.td_proc',
                  'thread_frame':'kabi.offset.thread.td_frame',
                  **{f'tf_{reg}':f'kabi.offset.trapframe.tf_{reg}'
                     for reg in ('cs','rdi','rsi','rdx','r10','r8','r9')}}
    for family,ident in invariants.items():
        bind('PS5_LAYOUT_'+family.upper()+'_OFFSET',proofs[ident])
    for name in ('copyin','copyout'):
        bind('PS5_WITNESS_'+name.upper()+'_TEXT_OFFSET',proofs['kimports.'+name])
    for family in approved:
        document = json.loads((ROOT/'ps5/iface/cases'/f'{family}.json').read_text())
        for case in document['cases']:
            proof = proofs[case['id']]
            execution = case['execution']
            if execution not in ('call','live_object','static_only'):
                continue
            macro = case.get('macro')
            if macro:
                if execution == 'static_only':
                    if proof.get('offset') is not None:
                        bind(macro+'_FIELD_OFFSET',proof)
                    if proof.get('value') is not None:
                        bind(macro+'_VALUE',proof)
                else:
                    if proof.get('address'):
                        bind(macro+'_'+proof['address_space'].upper()+'_OFFSET',proof)
                    if proof.get('offset') is not None:
                        bind(macro+'_FIELD_OFFSET',proof)
                    if proof.get('value') is not None:
                        bind(macro+'_VALUE',proof)
            if execution != 'static_only':
                for ident in case.get('supporting_bindings',()):
                    supporting = proofs[ident]
                    stem = re.sub(r'[^A-Za-z0-9]+','_',ident).strip('_').upper()
                    suffix = ('_'+supporting['address_space'].upper()+'_OFFSET' if supporting.get('address')
                              else '_FIELD_OFFSET' if supporting.get('offset') is not None
                              else '_VALUE')
                    bind('PS5_BINDING_'+stem+suffix,supporting)
    # The generated dispatcher includes all approved headers. Record each
    # actual macro expansion site, not every typed row in the source ledger.
    sources = [ROOT/'ps5/iface_module.c', *sorted((ROOT/'ps5/iface/families').glob('*.h')),
               *sorted((ROOT/'ps5/iface/runtime').glob('*.h'))]
    for file in sources:
        for n,text in enumerate(lines(file),1):
            code = text.split('/*')[0].split('//')[0]
            for macro in set(re.findall(r'\b(?:PS5_BINDING|PS5_CASE|PS5_IFACE|PS5_LAYOUT|PS5_WITNESS)_[A-Z0-9_]+\b',code)) & macros.keys():
                ident,kind,number = macros[macro]
                struct = None
                if kind in ('off','size'):
                    parts = ident.split('.')
                    if parts[0] == 'kabi':
                        struct = parts[2]
                    elif parts[0] == 'helpers':
                        name = parts[1]
                        struct = ('mbuf_alloc_args' if name == 'mbuf' and parts[2].startswith('alloc_args_') else
                                  name if len(parts) > 2 else
                                  'private_vector' if name.startswith('private_vector_') else
                                  'mbuf' if name.startswith('mbuf_') else
                                  'iface_clone' if name.startswith('iface_clone_') else
                                  'vm_page' if name.startswith('vm_page_') else name)
                    elif parts[0] == 'inline' and len(parts) > 2:
                        struct = parts[2]
                    elif parts[0] == 'hook':
                        struct = parts[1]
                    elif parts[0] == 'loader':
                        struct = ('list_entry' if parts[1] == 'LIST_NEXT' else
                                  'list_head' if parts[1].startswith('LIST_') else
                                  'vm_page' if parts[1].startswith(('VM_PAGE_', 'vm_page_')) else 'pcpu')
                add(out,ident,kind,number,str(file.relative_to(ROOT)),n,macro,struct=struct)
    return out


def canonicalize(out, other):
    """Fold typed ledger names for one text/data symbol into its preferred ID."""
    priority = {'kimports':0,'kabi':1,'symbol':2,'ps5':3,'loader':4,
                'hook':5,'inline':5,'helpers':6}
    same_field = {
        'helpers.mbuf_next':'kabi.offset.mbuf.m_next',
        'helpers.mbuf.m_data':'kabi.offset.mbuf.m_data',
        'helpers.mbuf.m_len':'kabi.offset.mbuf.m_len',
        'helpers.file.f_type':'ps5.off.file.f_type',
        'helpers.file.f_count':'ps5.off.file.f_count',
        'helpers.file.f_flag':'ps5.off.file.f_flag',
        'helpers.sysentvec.sendsig_callback':'kabi.offset.sysentvec.sv_sendsig',
        'helpers.sysentvec.user_pagefault_callback':'kabi.offset.sysentvec.sv_trap',
        'hook.sysentvec.sv_trap':'kabi.offset.sysentvec.sv_trap',
        'hook.sysent.sy_call':'kabi.offset.sysent.sy_call',
        'hook.sysentvec.sv_fetch_syscall_args':'kabi.offset.sysentvec.sv_fetch_syscall_args',
        'hook.sysentvec.sv_set_syscall_retval':'kabi.offset.sysentvec.sv_set_syscall_retval',
        'loader.__curthread':'kabi.offset.pcpu.pc_curthread',
        'loader.curthread':'kabi.offset.pcpu.pc_curthread',
        'loader.VM_PAGE_TO_PHYS':'kabi.offset.vm_page.phys_addr',
        'inline.struct.vm_page.wire_count':'loader.vm_page_wired',
        'inline.struct.vm_page.flags':'ps5.off.vm_page.flags',
        'inline.struct.thread.td_uretoff':'kabi.offset.thread.td_retval',
        'loader.LIST_EMPTY':'loader.LIST_FIRST',
    }
    groups = collections.defaultdict(set)
    for row in (*out.values(), *other):
        if row['kind'] in ('func','data'):
            groups[row['kind'],row['value']].add(row['id'])
    ledger_aliases = collections.defaultdict(set)
    for proof in LEDGER['records']:
        if proof['status'] != 'proven' or not proof['id'].startswith('loader.'):
            continue
        address = proof.get('address')
        space = proof.get('address_space')
        if address and space in ('text','data'):
            ledger_aliases['func' if space == 'text' else 'data', f'0x{int(address,0):x}'].add(proof['id'])
    result = {}
    for row in out.values():
        names = groups.get((row['kind'],row['value']),set()) if row['kind'] in ('func','data') else set()
        canonical = same_field.get(row['id'], min(names,key=lambda name:(priority.get(name.split('.')[0],9),name)) if names else row['id'])
        known_aliases = ledger_aliases.get((row['kind'],row['value']),set()) if names else set()
        aliases = sorted((names | known_aliases | {row['id']})-{canonical})
        previous = result.get(canonical)
        if previous:
            if (previous['kind'],previous['value'],previous['struct']) != (row['kind'],row['value'],row['struct']):
                raise ValueError(f'incompatible alias {row["id"]} -> {canonical}')
            previous['consumers'].extend(c for c in row['consumers'] if c not in previous['consumers'])
            previous['aliases'] = sorted(set(previous.get('aliases',())) | set(aliases))
        else:
            row['id'] = canonical
            if aliases:
                row['aliases'] = aliases
            result[canonical] = row
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true', help='compare checked-in fragments without modifying them')
    args = parser.parse_args()
    other = [row for area in ('core_bound','core_adapters') for row in
             json.loads((ROOT/'ps5/fw/registry.d'/f'{area}.json').read_text())['records']]
    raw_loader, raw_iface = loader(), iface()
    for area, raw, sibling in [('loader',raw_loader,raw_iface),('iface',raw_iface,raw_loader)]:
        out = canonicalize(raw,[*other,*sibling.values()])
        dest = ROOT / 'ps5/fw/registry.d' / (area+'.json')
        for rec in out.values():
            rec['consumers'].sort(key=lambda c:(c['path'],c['line'],c['symbol']))
        content = json.dumps(dict(schema=1,area=area,records=sorted(out.values(),key=lambda r:r['id'])),indent=2)+'\n'
        if args.check:
            if dest.read_text() != content:
                raise SystemExit(f'{dest}: source-derived registry differs')
        else:
            dest.parent.mkdir(parents=True,exist_ok=True)
            dest.write_text(content)
        print(area,dict(sorted(collections.Counter(r['kind'] for r in out.values()).items())))

if __name__ == '__main__':
    main()
