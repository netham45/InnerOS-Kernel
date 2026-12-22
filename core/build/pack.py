#!/usr/bin/env python3
"""Pack objcopy output using the compiled core/include ABI contract."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile
from elf import ELF
from layout import layout
from publication import check_open, seal
from kallsyms import rebase as rebase_kallsyms


def check_mm_diag_flags(kernel_flags, core_flags):
    """Both halves compile asm/host_ops.h; a different diagnostic ABI cannot boot."""
    def enabled(flags):
        definitions = [flag for flag in flags.split()
                       if flag == '-DLKL_MM_DIAG' or flag.startswith('-DLKL_MM_DIAG=')]
        return bool(definitions) and definitions[-1] not in ('-DLKL_MM_DIAG=0',)

    if enabled(kernel_flags) != enabled(core_flags):
        raise SystemExit('kernel/blob mismatch: LKL_MM_DIAG must agree in KCFLAGS and PS5_EXTRA_CFLAGS')


def check_pf_flags(kernel_flags, core_flags, is_ps5):
    """The guest reads PF callbacks past the end of the ordinary host-op table."""
    def enabled(flags):
        definitions = [flag for flag in flags.split()
                       if flag in ('-DLKL_PF', '-ULKL_PF') or flag.startswith('-DLKL_PF=')]
        return bool(definitions) and definitions[-1] not in ('-DLKL_PF=0', '-ULKL_PF')

    kernel_pf, core_pf = enabled(kernel_flags), enabled(core_flags)
    if kernel_pf != core_pf:
        raise SystemExit('kernel/blob mismatch: LKL_PF must agree in KCFLAGS and PS5_EXTRA_CFLAGS')
    if kernel_pf and not is_ps5:
        raise SystemExit('LKL_PF requires a PS5 core')


def symbols(elf):
    return {name: (value, size) for name, info, shndx, value, size in elf.symbols() if shndx}


def fields_for(elf, contract, core_test):
    syms = symbols(elf)
    addr = lambda name: syms[name][0]
    span = lambda name: addr('__core_' + name + '_end') - addr('__core_' + name + '_start')
    alignment = contract['LKL_TARGET_BLOB_ALIGN'][0]
    total = (addr('__core_bss_end') + alignment - 1) & -alignment
    fields = dict(magic=contract['LKL_BLOB_MAGIC'][0], version=contract['LKL_CORE_ABI_VERSION'][0],
                  size=contract['header_size'][0], flags=contract['LKL_BLOB_F_CORE_TEST'][0] if core_test else 0,
                  kimports_version=contract['LKL_KIMPORTS_VERSION'][0], kabi_version=contract['LKL_KABI_VERSION'][0],
                  image_size=addr('__core_image_end'), total_size=total, align=alignment,
                  text_off=addr('__core_text_start'), text_size=span('text'),
                  data_off=addr('__core_data_start'), data_size=span('data'),
                  bss_off=addr('__core_bss_start'), bss_size=span('bss'),
                  data_pristine_off=addr('__core_pristine_start'),
                  reloc_off=addr('__core_reloc_start'), reloc_count=len(list(elf.relocations())),
                  ctl_entry_off=addr('lkl_ctl_entry'), kctl_entry_off=addr('lkl_blob_ctl'),
                  booted_off=addr('lkl_keep') + contract['keep_booted_offset'][0],
                  fini_step_off=addr('lkl_keep') + contract['keep_fini_step_offset'][0])
    for prefix, sym in (('imports', 'lkl_core_imports'), ('kabi', 'lkl_core_kabi'), ('log', 'lkl_core_log')):
        fields[prefix + '_off'], fields[prefix + '_size'] = syms[sym]
        if prefix in ('imports', 'kabi') and syms[sym][1] != contract['sizeof_' + prefix][0]:
            raise ValueError(f'ELF compiled with stale {prefix} table size')
    return fields


def read_fields(blob, contract):
    return {name: int.from_bytes(blob[value[0]:value[0] + value[1]], 'little')
            for name, value in contract.items() if len(value) == 2}


def validate_blob(blob, elf, include_dir=None):
    contract = layout(include_dir=include_dir)
    if len(blob) < contract['header_size'][0]:
        return ['truncated blob header']
    actual = read_fields(blob, contract)
    expected = fields_for(elf, contract, bool(actual['flags'] & contract['LKL_BLOB_F_CORE_TEST'][0]))
    errors = [f'header {key}: {actual[key]:#x}, expected {value:#x}' for key, value in expected.items() if actual[key] != value]
    compiled = read_fields(elf.contents(elf.by_name['.lkl_header']), contract)
    for key in ('magic', 'version', 'size', 'flags', 'kimports_version', 'kabi_version', 'align'):
        if compiled[key] != expected[key]:
            errors.append(f'ELF compiled with stale {key}')
    if len(blob) != expected['image_size']:
        errors.append('blob length does not equal image_size')
    if any(actual[k] for k in ('boot_copyin', 'relocated_base', 'reserved0')):
        errors.append('runtime/reserved header slots are nonzero')
    r = actual['reloc_off']
    entries = list(elf.relocations())
    table = b''.join(struct.pack('<QQ', offset, addend & ((1 << 64) - 1)) for offset, kind, symbol, addend in entries)
    if blob[r:r + len(table)] != table:
        errors.append('packed RELATIVE table disagrees with ELF')
    for offset, kind, symbol, addend in entries:
        if offset + 8 > expected['total_size'] or not 0 <= addend <= expected['total_size']:
            errors.append(f'relocation outside image: {offset:#x} -> {addend:#x}')
    d, n, p = actual['data_off'], actual['data_size'], actual['data_pristine_off']
    if blob[d:d + n] != blob[p:p + n]:
        errors.append('pristine data differs from initialized data')
    for section in elf.sections:
        if (section['flags'] & 2 and section['type'] != 8 and
                section['name'] not in ('.lkl_header', '.lkl_pristine', '.lkl_relocs')):
            start = section['addr']
            if blob[start:start + section['size']] != elf.contents(section):
                errors.append(f"blob section {section['name']} disagrees with ELF")
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--objcopy', default='objcopy')
    parser.add_argument('--core-test', choices=('0', '1'), default='0')
    parser.add_argument('--source-input', type=Path, required=True)
    parser.add_argument('--config', type=Path, required=True)
    parser.add_argument('--flags', type=Path, required=True)
    parser.add_argument('--ld', default='ld')
    parser.add_argument('--version', default='')
    parser.add_argument('--ps5-container', type=Path, help='also write the PS5BLB1 v1 container (LKL_TARGET=ps5 only)')
    args = parser.parse_args()
    check_open(args.output.parent, args.version)
    if args.elf.parent.resolve() != args.output.parent.resolve():
        check_open(args.elf.parent)
    elf = ELF(args.elf)
    if rebase_kallsyms(args.elf, elf):
        elf = ELF(args.elf)
    relocs = list(elf.relocations())
    if any(kind != 8 or symbol for offset, kind, symbol, addend in relocs):
        raise SystemExit('non-RELATIVE relocation in final ELF')
    if any(name and not shndx for name, info, shndx, value, size in elf.symbols()):
        raise SystemExit('undefined symbol in final ELF')
    contract = layout()
    fields = fields_for(elf, contract, args.core_test == '1')
    compiled = read_fields(elf.contents(elf.by_name['.lkl_header']), contract)
    for key in ('magic', 'version', 'size', 'flags', 'kimports_version', 'kabi_version', 'align'):
        if compiled[key] != fields[key]:
            raise SystemExit(f'ELF compiled with stale {key}; rebuild core objects against current headers')
    config = args.config.read_text().splitlines()
    flags = args.flags.read_text()
    # The PS5 kernel fragment (config/lkl-ps5.config) shrinks the hosted vmalloc window to the PS5's 256 MiB KVA reservation; every other target keeps the 4 GiB default.
    is_ps5 = contract['LKL_TARGET_BLOB_ALIGN'][0] == 4096
    window = 'CONFIG_LKL_VMALLOC_WINDOW_MB=%d' % (256 if is_ps5 else 4096)
    if window not in config:
        raise SystemExit('kernel/blob mismatch: this %s blob needs %s in the kernel build; build the kernel with CORE_PS5_KERNEL=1 (LKL_TARGET=ps5 implies it) / without it for the other targets' % ('PS5' if is_ps5 else 'FreeBSD', window))
    # The 2 MiB leaf capability (-DLKL_PS5_MAP2M=1, make CORE_THP=1) and the guest THP kernel (CONFIG_LKL_EXT_USER_THP=y) go together: an old kernel rejects the core's granule word, a THP kernel needs the leaf.
    thp_kernel = 'CONFIG_LKL_EXT_USER_THP=y' in config
    thp_core = '-DLKL_PS5_MAP2M=1' in flags
    if thp_core != thp_kernel:
        raise SystemExit('kernel/blob mismatch: this blob %s the THP kernel (CONFIG_LKL_EXT_USER_THP=y, make CORE_THP=1) but the kernel build %s it' % ('needs' if thp_core else 'must not use', 'lacks' if thp_core else 'has'))
    smp_kernel = 'CONFIG_LKL_SMP=y' in config
    smp_core = any(flag == '-DLKL_SMP' or flag.startswith('-DLKL_SMP=') for flag in flags.split())
    if smp_core != smp_kernel:
        raise SystemExit('kernel/blob mismatch: CONFIG_LKL_SMP and the core -DLKL_SMP define must agree (make CORE_SMP=1)')
    usbip_kernel = 'CONFIG_LKL_USBIP=y' in config
    usbip_core = '-DLKL_TARGET_USBIP=1' in flags.split()
    if usbip_core != usbip_kernel:
        raise SystemExit('kernel/blob mismatch: CONFIG_LKL_USBIP and the core -DLKL_TARGET_USBIP define must agree (make CORE_USBIP=1)')
    kernel_flags = args.config.with_name('.lkl-kcflags').read_text()
    check_pf_flags(kernel_flags, flags, is_ps5)
    if is_ps5:
        check_mm_diag_flags(kernel_flags, flags)
    # A profiling build (-DLKL_PROF_GROUPS=N, PS5) must really contain the profiler: the sampler group (16) needs core/target/ps5/ps5_prof.c in the link.  boot.c references it strongly, so a
    # missing file already fails the link; this names the cause (the m3bint10 blobs once shipped without it because core.mk lost the source entry).
    import re
    groups = re.search(r'-DLKL_PROF_GROUPS=(\d+)', flags)
    if groups and int(groups.group(1)) & 16 and not any(name == 'lkl_target_prof_start' and shndx for name, info, shndx, value, size in elf.symbols()):
        raise SystemExit('profiling blob without the profiler: -DLKL_PROF_GROUPS=%s asks for the sampler but ps5_prof.c is not linked (check CORE_SOURCES in core/build/core.mk)' % groups.group(1))
    from provenance import metadata
    import os
    provenance = metadata(args.source_input, args.config, args.flags,
                          os.environ.get('CORE_CC', 'gcc'), args.ld,
                          args.objcopy, args.core_test)
    cache_key = args.config.with_name('.lkl-cache-key').read_text().strip()
    if len(cache_key) != 64 or any(ch not in '0123456789abcdef' for ch in cache_key):
        raise ValueError('invalid kernel cache identity; rebuild the kernel')
    provenance['lkl_kernel_cache_key'] = cache_key
    if args.version:
        provenance['published_version'] = args.version
    with tempfile.TemporaryDirectory(prefix='.pack-', dir=args.output.parent) as directory:
        raw = Path(directory) / 'image.bin'
        subprocess.run([args.objcopy, '-O', 'binary', str(args.elf), str(raw)], check=True)
        blob = bytearray(raw.read_bytes())
    if len(blob) > fields['image_size']:
        raise SystemExit('allocated orphan section extends beyond image_size')
    blob.extend(bytes(fields['image_size'] - len(blob)))
    for key, value in fields.items():
        off, size = contract[key]
        blob[off:off + size] = value.to_bytes(size, 'little')
    d, n, p = fields['data_off'], fields['data_size'], fields['data_pristine_off']
    blob[p:p + n] = blob[d:d + n]
    r = fields['reloc_off']
    table = b''.join(struct.pack('<QQ', offset, addend & ((1 << 64) - 1)) for offset, kind, symbol, addend in relocs)
    if r + len(table) > fields['image_size']:
        raise SystemExit('relocation table reservation too small')
    blob[r:r + len(table)] = table
    errors = validate_blob(blob, elf)
    if errors:
        raise SystemExit('; '.join(errors))
    container = None
    if args.ps5_container:
        import ps5_container
        if contract['LKL_TARGET_BLOB_ALIGN'][0] != 4096:
            raise SystemExit('--ps5-container needs LKL_TARGET=ps5 (header.align 4096)')
        syms = symbols(elf)
        entries = [syms[name][0] for name in ('ps5_init', 'ps5_dispatch')]
        code_end = syms.get('__core_code_end', (None,))[0]          # blob-ps5.lds; absent in a FreeBSD-layout image
        if code_end is None:
            raise SystemExit('--ps5-container needs the PS5 link script core/build/blob-ps5.lds (__core_code_end)')
        container = ps5_container.build(bytes(blob), fields, *entries, code_end=code_end)
        errors = ps5_container.check(container, bytes(blob), fields, relocs, *entries, code_end=code_end)
        if errors:
            raise SystemExit('PS5 container: ' + '; '.join(errors))
    from bundle import snapshot
    snapshot(args.output, args.elf, blob, contract, provenance, args.config)
    temporary = args.output.with_name(args.output.name + '.new')
    try:
        temporary.write_bytes(blob)
        temporary.replace(args.output)
    finally:
        temporary.unlink(missing_ok=True)
    if container is not None:
        pending = args.ps5_container.with_name(args.ps5_container.name + '.new')
        try:
            pending.write_bytes(container)
            pending.replace(args.ps5_container)
        finally:
            pending.unlink(missing_ok=True)
    if args.version:
        seal(args.output.parent, args.version)
    print(json.dumps({'blob': str(args.output), 'size': len(blob), 'mapped_size': fields['total_size'], 'relocations': len(relocs), 'sha256': hashlib.sha256(blob).hexdigest(), 'build_id': blob[contract['build_id'][0]:sum(contract['build_id'])].hex(), **({'ps5_container': str(args.ps5_container), 'ps5_container_sha256': hashlib.sha256(container).hexdigest()} if container is not None else {})}))


if __name__ == '__main__':
    main()
