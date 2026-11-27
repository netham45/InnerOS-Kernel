#!/usr/bin/env python3
"""K0 binary closure gate (GNU objdump; no third-party Python packages).

Usage: core_blob_closure_host.py build/core/lkl-core.bin
The companion .elf retains symbols and relocation metadata. --code-only checks
an intermediate object without applying the final PIE relocation policy.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'core/build'))
from elf import ELF


def frame_redzones(instructions):
    """Follow direct control flow, including frame-pointer leaf functions."""
    if not instructions:
        return []
    addresses = list(instructions)
    following = dict(zip(addresses, addresses[1:]))
    pending = [(addresses[0], 0, None)]
    seen = set()
    errors = set()
    while pending:
        pc, sp, bp = pending.pop()
        state = (pc, sp, bp)
        if state in seen or pc not in instructions:
            continue
        seen.add(state)
        # Dynamic-stack loops cannot be statically enumerated. Keep checking
        # their explicit rsp displacements in the independent instruction pass.
        if len(seen) > len(instructions) * 16:
            break
        op, args = instructions[pc]
        if not op.startswith('lea') and sp is not None and bp is not None:
            for displacement in re.findall(r'(-?0x[0-9a-f]+|-?\d+)\(%rbp\)', args):
                if bp + int(displacement, 0) < sp:
                    errors.add(f'{pc:x}: frame-pointer red-zone access: {op} {args}')
        if op.startswith('push'):
            sp = sp - 8 if sp is not None else None
        elif op.startswith('pop'):
            sp = sp + 8 if sp is not None else None
            if args == '%rbp':
                bp = None
        elif op.startswith('leave'):
            sp, bp = (bp + 8 if bp is not None else None), None
        elif op.startswith('mov') and args == '%rsp,%rbp':
            bp = sp
        elif op.startswith('mov') and args == '%rbp,%rsp':
            sp = bp
        elif args.endswith(',%rsp'):
            immediate = re.match(r'\$(0x[0-9a-f]+|\d+),%rsp$', args)
            if immediate and op in ('sub', 'add') and sp is not None:
                amount = int(immediate[1], 0)
                if amount >= 1 << 63:
                    amount -= 1 << 64
                sp += amount * (-1 if op == 'sub' else 1)
            else:
                sp = None
        if op.startswith('ret') or op in ('ud2', 'hlt'):
            continue
        if op.startswith('j') or op.startswith('loop'):
            target = re.match(r'([0-9a-f]+)\s', args)
            if target:
                pending.append((int(target[1], 16), sp, bp))
            if op in ('jmp', 'jmpq'):
                continue
        if pc in following:
            pending.append((following[pc], sp, bp))
    return sorted(errors)


def code_errors(path, objdump):
    text = subprocess.check_output([objdump, '-d', '--no-show-raw-insn', str(path)], text=True)
    errors = []
    instructions = {}
    for line in text.splitlines():
        if re.match(r'^[0-9a-f]+ <[^>]+>:$', line):
            errors.extend(frame_redzones(instructions))
            instructions = {}
        m = re.match(r'\s*([0-9a-f]+):\s+(\S+)\s*(.*)', line)
        if not m:
            continue
        addr, op, args = m.groups()
        instructions[int(addr, 16)] = (op, args)
        if re.search(r'%(?:[xyz]mm\d+|mm\d+|st(?:\(\d+\))?)\b', args) or op.startswith('f') or op in {
            'emms', 'vzeroupper', 'vzeroall', 'ldmxcsr', 'stmxcsr', 'fxsave', 'fxsave64',
            'fxrstor', 'fxrstor64', 'xsave', 'xsave64', 'xsaveopt', 'xsavec', 'xsaves',
            'xrstor', 'xrstor64', 'xrstors', 'wait'}:
            errors.append(f'{addr}: forbidden FP/SIMD instruction: {op} {args}')
        # An unindexed displacement below CURRENT rsp is the red zone.
        # Indexed negative displacements can be safe with a biased index
        # (for example -0x7a0(%rsp,%rbp,8) with rbp=256).
        # LEA accesses no memory.
        if not op.startswith('lea') and re.search(r'-(?:0x[0-9a-f]+|[1-9][0-9]*)\(%rsp\)', args):
            errors.append(f'{addr}: red-zone access: {op} {args}')
    errors.extend(frame_redzones(instructions))
    return errors


def check(elf_path, blob_path=None, code_only=False, objdump='objdump', abi_include=None):
    elf = ELF(elf_path)
    errors = code_errors(elf_path, objdump)
    if not code_only:
        if elf.type != 3:
            errors.append('final image is not ET_DYN (static PIE)')
        for name, info, shndx, value, size in elf.symbols():
            if name and shndx == 0:
                errors.append(f'undefined symbol: {name}')
        relocs = list(elf.relocations())
        for offset, kind, symbol, addend in relocs:
            if kind != 8 or symbol != 0:
                errors.append(f'{offset:#x}: relocation {kind}, symbol {symbol}; expected RELATIVE')
        if blob_path is not None:
            from pack import validate_blob
            frozen = Path(blob_path).parent / 'bundle/core/include'
            selected = abi_include or (frozen if frozen.is_dir() else None)
            errors.extend(validate_blob(Path(blob_path).read_bytes(), elf, selected))
            from bundle import validate_snapshot
            from layout import layout
            errors.extend(validate_snapshot(Path(blob_path), Path(elf_path), layout(include_dir=selected)))
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--elf', type=Path)
    parser.add_argument('--abi-include', type=Path, help='Matching frozen core/include headers (auto-selects sibling bundle)')
    parser.add_argument('--objdump', default='objdump')
    parser.add_argument('--code-only', action='store_true')
    args = parser.parse_args()
    blob = None if args.image.suffix in ('.elf', '.o') else args.image
    elf = args.elf or (args.image.with_suffix('.elf') if blob else args.image)
    try:
        errors = check(elf, blob, args.code_only, args.objdump, args.abi_include)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as exc:
        errors = [str(exc)]
    print(json.dumps({'image': str(args.image), 'errors': errors, 'exit_status': int(bool(errors)), 'timed_out': False}))
    return int(bool(errors))


if __name__ == '__main__':
    sys.exit(main())
