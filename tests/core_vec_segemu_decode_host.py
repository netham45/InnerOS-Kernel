#!/usr/bin/env python3
"""Narrow selector decoder: assembler oracle, factored exhaustive grammar, EA.

The matrix exhausts prefix pairs x REX x opcode, then REX x opcode x
ModRM, then REX x memory ModRM x all SIB x displacement patterns. This
factorization avoids the redundant multi-billion Cartesian product of already
rejected prefixes and irrelevant SIB bytes. All successful vectors are cut at
every byte boundary. The native harness puts *every* vector at a guard page.
Run without flags for both C11 -Werror and ASAN/UBSAN. --prepare only generates
vectors (used by mutation); --header-dir allows isolated mutant compilation.
"""
import argparse
import itertools
import json
import os
from pathlib import Path
import random
import re
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/core-vec-segemu-decode-host"
HEADER = ROOT / "core/vec"
MASK = (1 << 64) - 1
PACK = struct.Struct("<16sI10q3Q")
PREFIXES = (0x66, 0x67, 0x2e, 0x36, 0x3e, 0x26, 0x64, 0x65, 0xf0, 0xf2, 0xf3)
REXES = (b"",) + tuple(bytes([x]) for x in range(0x40, 0x50))
OPCODES = (0xff, 0x8e, 0xcf, 0x8c, 0x0f, 0xea, 0x9a, 0xca, 0xcb, 0xcd, 0xc3, 0x90, 0)
GPRS = ("rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi") + tuple("r%d" % n for n in range(8, 16))


def failure(error):
    return (-error,) + (0,) * 9


def reference(data):
    """Grammar-based oracle: classify the prefix word, then parse its operand.

    Error precedence is lexical-prefix, opcode, form-prefix/REX, ModRM, operand
    truncation. Trailing input is not part of the single decoded instruction.
    """
    tokens = []
    for byte in data:
        if byte in PREFIXES or 0x40 <= byte <= 0x4f:
            tokens.append(byte)
            # Only these prefix words are grammatical at any intermediate point.
            if tokens != [0x66] and not (len(tokens) == 1 and 0x40 <= byte <= 0x4f) and not (
                    len(tokens) == 2 and tokens[0] == 0x66 and 0x40 <= byte <= 0x4f):
                return failure(2)
        else:
            break
    pos = len(tokens)
    if pos == len(data) or pos >= 15:
        return failure(1)
    opcode = data[pos]
    pos += 1
    rex = tokens[-1] if tokens and tokens[-1] != 0x66 else 0x40
    operand16 = 0x66 in tokens
    if opcode == 0xcf:
        if operand16:
            return failure(2)
        if len(data) < 2:
            return failure(1)
        if not rex & 8:
            return failure(5)
        if tokens != [0x48]:
            return failure(6)
        return (0, 2, pos, 0, 0, 0, 0, 0, 0, 0)
    if opcode not in (0xff, 0x8e):
        return failure(3)
    if opcode == 0xff:
        if operand16 or rex & 4:
            return failure(2)
        if rex & 8:
            return failure(5)
    if pos == len(data):
        return failure(1)
    mod, field, rm = data[pos] // 64, (data[pos] // 8) % 8, data[pos] % 8
    pos += 1
    kind = 1 if opcode == 0xff else 3
    if field != {0xff: 5, 0x8e: 4}[opcode] or (opcode == 0xff and mod == 3) or (opcode == 0x8e and rex & 4):
        return failure(4)
    if mod == 3:
        return (0, kind, pos, 1, rm + 8 * (rex % 2), 0, 0, 0, 0, 0)
    base, index, scale, rip, width = -1, -1, 1, 0, {0: 0, 1: 1, 2: 4}[mod]
    if rm == 4:
        if pos == len(data):
            return failure(1)
        sib = data[pos]
        pos += 1
        scale, index, base = 2 ** (sib // 64), (sib // 8) % 8, sib % 8
        index = -1 if index == 4 and not rex & 2 else index + (8 if rex & 2 else 0)
        if mod == 0 and base == 5:
            base, width = -1, 4
        else:
            base += 8 if rex & 1 else 0
    elif mod == 0 and rm == 5:
        rip, width = 1, 4
    else:
        base = rm + (8 if rex & 1 else 0)
    end = pos + width
    if end > len(data) or end > 15:
        return failure(1)
    disp = int.from_bytes(data[pos:end], "little", signed=True) if width else 0
    return (0, kind, end, 2, 0, base, index, scale, disp, rip)


def step(value):
    value ^= (value << 13) & MASK
    value ^= value >> 7
    return (value ^ (value << 17)) & MASK


class Vectors:
    def __init__(self, path):
        self.file = open(path, "wb")
        self.count = 0
        self.accepted = set()
        self.rng = random.Random(0x638e23)
        self.categories = {}

    def add(self, data, expected=None, category="matrix"):
        expected = reference(data) if expected is None else expected
        ea = rip = seed = 0
        if expected[0] == 0:
            self.accepted.add(data[:expected[2]])
            if expected[3] == 2:
                seed = self.rng.getrandbits(64)
                rip = self.rng.choice((0, MASK, MASK - 7, self.rng.getrandbits(64)))
                state = seed
                regs = []
                for _ in range(16):
                    state = step(state)
                    regs.append(state)
                base, index, scale, disp, relative = expected[5:]
                ea = (rip + expected[2] + disp if relative else
                      disp + (regs[base] if base >= 0 else 0) +
                      (regs[index] * scale if index >= 0 else 0)) & MASK
        self.file.write(PACK.pack(data.ljust(16, b"\0"), len(data), *expected, ea, rip, seed))
        self.count += 1
        self.categories[category] = self.categories.get(category, 0) + 1


def matrix(v):
    words = [b""] + [bytes([p]) for p in PREFIXES] + [bytes(p) for p in itertools.product(PREFIXES, repeat=2)]
    words += [r + b"\x66" for r in REXES[1:]]
    # Exhaust prefix order, repeated REX, and forbidden legacy prefixes for every opcode.
    for word, rex, opcode in itertools.product(words, REXES, OPCODES):
        v.add(word + rex + bytes([opcode, 0x24, 0x25]) + b"\xff\xff\xff\xff")
    for a, b, opcode in itertools.product(REXES[1:], REXES[1:], OPCODES):
        v.add(a + b + bytes([opcode, 0x24, 0x25]) + b"\0" * 4)
    # Every ModRM even for rejected opcodes; all legal prefix variants.
    for prefix, rex, opcode, modrm in itertools.product((b"", b"\x66"), REXES, OPCODES, range(256)):
        v.add(prefix + rex + bytes([opcode, modrm, 0x25]) + b"\x80\xff\xff\xff")
    # Every SIB, both accepted opcodes, every memory ModRM and REX, all
    # operand-size variants, sign boundaries, displacement-byte extraction.
    patterns = (b"\0" * 4, b"\xff" * 4, b"\x80\0\0\0", b"\xff\xff\xff\x7f", b"\0\0\0\x80", b"\x12\x34\x56\x78")
    for prefix, rex, opcode, mod, sib, disp in itertools.product((b"", b"\x66"), REXES, (0xff, 0x8e), range(3), range(256), patterns):
        v.add(prefix + rex + bytes([opcode, (mod << 6) | (5 if opcode == 0xff else 4) << 3 | 4, sib]) + disp)
    # Non-SIB displacement forms and every short input, including opcode-only.
    for rex, opcode, mod, rm, disp in itertools.product(REXES, (0xff, 0x8e), range(3), range(8), patterns):
        v.add(rex + bytes([opcode, mod << 6 | (5 if opcode == 0xff else 4) << 3 | rm]) + disp)
    for b in range(256):
        v.add(bytes([b]))
    v.add(b"")


def assembler(v):
    cases = []

    def add(insn, kind, op=0, reg=0, base=0, index=0, scale=0, disp=0, rip=0):
        cases.append((insn, (0, kind, 0, op, reg, base, index, scale, disp, rip)))

    add("iretq", 2)
    for reg in range(16):
        # All sixteen register operands, optional 66, and W variations.
        word = ("ax", "cx", "dx", "bx", "sp", "bp", "si", "di")[reg] if reg < 8 else "r%dw" % reg
        dword = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")[reg] if reg < 8 else "r%dd" % reg
        for name in (word, dword, GPRS[reg]):
            for prefix in ("", "data16 "):
                add(prefix + "mov %" + name + ",%fs", 3, 1, reg)
    forms = (("ljmp *", 1), ("ljmpl *", 1), ("movw ", 3), ("mov ", 3))
    for mnemonic, kind in forms:
        def memory(text, base, index, scale, disp, rip=0):
            suffix = ",%fs" if kind == 3 else ""
            add(mnemonic + text + suffix, kind, 2, 0, base, index, scale, disp, rip)
            if kind == 3:
                add("data16 " + mnemonic + text + suffix, kind, 2, 0, base, index, scale, disp, rip)
        for base, disp in itertools.product(range(16), (0, 127, -128, 0x12345678, -0x1234567)):
            memory("%d(%%%s)" % (disp, GPRS[base]), base, -1, 1, disp)
        for base, index, scale, disp in itertools.product(range(16), range(16), (1, 2, 4, 8), (0, -7, 0x12345678)):
            if index == 4:  # rsp cannot be an index; r12 can.
                continue
            memory("%d(%%%s,%%%s,%d)" % (disp, GPRS[base], GPRS[index], scale), base, index, scale, disp)
        for index, scale, disp in itertools.product(range(16), (1, 2, 4, 8), (0, -0x1234567)):
            if index != 4:
                memory("%d(,%%%s,%d)" % (disp, GPRS[index], scale), -1, index, scale, disp)
        for disp in (0, -7, 0x12345678, -0x1234567):
            memory("%d(%%rip)" % disp, -1, -1, 1, disp, 1)
            memory(str(disp), -1, -1, 1, disp)
    source = OUT / "oracle.s"
    source.write_text(".text\n.code64\n" + "\n".join("c%d: %s" % (i, c[0]) for i, c in enumerate(cases)) + "\n")
    obj = OUT / "oracle.o"
    subprocess.run(["as", "--64", "-o", str(obj), str(source)], check=True, capture_output=True)
    dump = subprocess.run(["objdump", "-w", "-d", str(obj)], check=True, capture_output=True, text=True).stdout
    decoded = []
    for line in dump.splitlines():
        match = re.match(r"\s*[0-9a-f]+:\s+((?:[0-9a-f]{2} )+)", line)
        if match:
            decoded.append(bytes.fromhex(match[1]))
    if len(decoded) != len(cases):
        raise AssertionError((len(decoded), len(cases), "objdump instruction count"))
    raw_path = OUT / "oracle.bin"
    subprocess.run(["objcopy", "-O", "binary", "-j", ".text", str(obj), str(raw_path)], check=True, capture_output=True)
    raw = raw_path.read_bytes()
    if b"".join(decoded) != raw:
        raise AssertionError("objdump bytes/lengths disagree with assembled .text")
    for (text, expected), data in zip(cases, decoded):
        expected = expected[:2] + (len(data),) + expected[3:]
        if reference(data) != expected:
            raise AssertionError((text, data.hex(), expected, reference(data)))
        v.add(data, expected, "assembler")
    return len(cases)


def prepare():
    OUT.mkdir(parents=True, exist_ok=True)
    path = OUT / "vectors.bin"
    v = Vectors(path)
    oracle_count = assembler(v)
    matrix(v)
    # Every accepted encoding cut at every boundary. No error other than TRUNC
    # can precede the end of a valid instruction.
    for data in sorted(v.accepted):
        for length in range(len(data)):
            v.add(data[:length], failure(1), "truncation")
    v.file.close()
    summary = dict(vectors=v.count, categories=v.categories, accepted=len(v.accepted), assembler=oracle_count)
    (OUT / "vectors.json").write_text(json.dumps(summary, indent=2))
    return path, summary


def cc_cmd(header_dir=None, sanitizer=False):
    return ["gcc", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-I" + str(header_dir or HEADER)] + (
        ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie"] if sanitizer else []) + [str(ROOT / "tests/core_vec_segemu_decode_host.c")]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--prepare", action="store_true")
    ap.add_argument("--header-dir")
    ap.add_argument("--reuse", action="store_true")
    args = ap.parse_args()
    start = time.monotonic()
    path, summary = (OUT / "vectors.bin", json.loads((OUT / "vectors.json").read_text())) if args.reuse else prepare()
    runs = []
    if not args.prepare:
        for sanitizer in (False, True):
            exe = OUT / ("decoder-asan" if sanitizer else "decoder")
            build = subprocess.run(cc_cmd(args.header_dir, sanitizer) + ["-o", str(exe)], capture_output=True, text=True)
            if build.returncode:
                runs.append(dict(sanitizer=sanitizer, build_exit=build.returncode, stderr=build.stderr))
                continue
            run = subprocess.run([str(exe), str(path)], capture_output=True, text=True, timeout=60,
                                 env=dict(os.environ, ASAN_OPTIONS="detect_leaks=1:halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1"))
            runs.append(dict(sanitizer=sanitizer, build_exit=0, exit=run.returncode, stdout=run.stdout.strip(), stderr=run.stderr[-3000:]))
    ok = args.prepare or all(r.get("exit") == 0 for r in runs)
    result = dict(summary, runs=runs, seconds=round(time.monotonic() - start, 2), ok=ok)
    (OUT / "result.json").write_text(json.dumps(result, indent=2))
    print(json.dumps(result))
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (subprocess.CalledProcessError, AssertionError) as error:
        print(str(error), getattr(error, "stderr", b""), file=sys.stderr)
        sys.exit(1)
