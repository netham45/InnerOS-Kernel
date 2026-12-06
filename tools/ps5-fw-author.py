#!/usr/bin/env python3
"""Offline, read-only PS5 kernel recipe authoring aid (not a discovery gate)."""

import argparse
import difflib
import json
import mmap
from pathlib import Path
import re
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64, CS_OP_IMM, CS_OP_MEM
from capstone.x86_const import X86_INS_CALL, X86_INS_JMP, X86_REG_RIP

CORPUS = Path(__file__).resolve().parents[1] / "ps5/fw/corpus.json"
TOKEN = re.compile(r"(?:[0-9a-fA-F]{2}|\?\?|\?\{\d+,\d+\}|\[(?:rel32|rel8|s8|s32|u8|u16|u32|u64):[a-zA-Z_][\w]*(?:@[+-]?\d+)?\])\Z")
CAPTURE = re.compile(r"\[(rel32|rel8|s8|s32|u8|u16|u32|u64):([a-zA-Z_]\w*)(?:@([+-]?\d+))?\]")
WIDTH = {"rel32": 4, "rel8": 1, "s8": 1, "s32": 4, "u8": 1, "u16": 2, "u32": 4, "u64": 8}


def images():
    return json.loads(CORPUS.read_text())["images"]


class Image:
    def __init__(self, spec):
        self.spec = spec
        self.path = Path(spec["path"]).expanduser()
        self.fd = self.path.open("rb")
        self.data = mmap.mmap(self.fd.fileno(), 0, access=mmap.ACCESS_READ)
        if len(self.data) != spec["size"]:
            raise ValueError(f"{self.path}: image size differs from corpus")
        self.base = int(spec["base"], 16)
        self.text_end = int(spec["text_end"], 16) if spec["text_end"] else envelope(self.data)[0]

    def close(self):
        self.data.close()
        self.fd.close()

    def pointer(self, off):
        ptr = struct.unpack_from("<Q", self.data, off)[0]
        return ptr - self.base if self.base <= ptr < self.base + len(self.data) else ptr


def choose(name):
    for spec in images():
        if name in (spec["name"], spec["path"], str(Path(spec["path"]).expanduser())):
            return Image(spec)
    raise ValueError(f"{name}: not an image in {CORPUS}")


def compile_pattern(pattern):
    parts = pattern.split()
    if not parts or any(not TOKEN.fullmatch(part) for part in parts):
        raise ValueError("invalid pattern token (see discovery spec §2.1)")
    regex = bytearray()
    captures = []
    for part in parts:
        if part == "??":
            regex.extend(b".")
        elif part.startswith("?{"):
            lo, hi = map(int, part[2:-1].split(","))
            if lo > hi or hi > 4096:
                raise ValueError("invalid gap bounds")
            regex.extend(f".{{{lo},{hi}}}?".encode())
        elif part.startswith("["):
            kind, name, adjust = CAPTURE.fullmatch(part).groups()
            if kind != "rel32" and adjust is not None:
                raise ValueError("only rel32 accepts an instruction-end adjustment")
            if any(old[1] == name for old in captures):
                raise ValueError("duplicate capture name")
            captures.append((kind, name, int(adjust or 0)))
            regex.extend(b"(" + b"." * WIDTH[kind] + b")")
        else:
            regex.extend(re.escape(bytes.fromhex(part)))
    return re.compile(bytes(regex), re.DOTALL), captures


def matches(data, pattern, start=0, end=None):
    regex, fields = compile_pattern(pattern)
    for match in regex.finditer(data, start, len(data) if end is None else end):
        values = {}
        for group, (kind, name, adjust) in enumerate(fields, 1):
            raw = match.group(group)
            if kind.startswith("rel"):
                values[name] = match.end(group) + adjust + int.from_bytes(raw, "little", signed=True)
            else:
                values[name] = int.from_bytes(raw, "little", signed=kind.startswith("s"))
        yield match.start(), match.end(), values


def decoder():
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True
    return md


def function(image, off, length=4096):
    if off < 0 or off >= image.text_end:
        raise ValueError(f"function offset {off:#x} lies outside text")
    md = decoder()
    result = []
    for ins in md.disasm(image.data[off:min(off + length, image.text_end)], off):
        result.append(ins)
        # A terminal ret or unconditional jump followed by alignment padding marks the end.
        if ins.mnemonic in ("ret", "retf", "jmp") and len(result) > 1:
            next_off = ins.address + ins.size
            pad = image.data[next_off:min((next_off + 15) & ~15, image.text_end)]
            if next_off % 16 == 0 or (pad and all(c in (0x90, 0xcc, 0) for c in pad)):
                break
    return result


def masked(ins):
    raw = list(ins.bytes)
    fields = []
    if ins.disp_size and any(op.type == CS_OP_MEM and op.mem.base == X86_REG_RIP for op in ins.operands):
        fields.append((ins.disp_offset, ins.disp_size, "rel32", ins.size - ins.disp_offset - ins.disp_size))
    if ins.imm_size and (ins.group(1) or ins.id in (X86_INS_CALL, X86_INS_JMP)):
        fields.append((ins.imm_offset, ins.imm_size, "rel32" if ins.imm_size == 4 else "rel8", 0))
    for pos, size, kind, adjust in fields:
        raw[pos:pos + size] = [None] * size
    return raw, fields


def signature(instructions):
    result = []
    for ins in instructions:
        raw, fields = masked(ins)
        for index, byte in enumerate(raw):
            field = next((f for f in fields if f[0] == index), None)
            if field:
                _, size, kind, adjust = field
                result.append(f"[{kind}:target{len(result)}" + (f"@{adjust}" if adjust else "") + "]")
            elif not any(pos < index < pos + size for pos, size, _, _ in fields):
                result.append("??" if byte is None else f"{byte:02x}")
    return " ".join(result)


def envelope(data):
    # The linker pads executable text with 0x90 to a 16-KiB boundary. The
    # following page starts the static image (small repeated descriptor words).
    for off in range(0x4000, len(data) - 0x4000, 0x4000):
        prev = data[off - 0x4000:off]
        page = data[off:off + 0x4000]
        if (prev.count(0x90) > 0x3800 and page.count(0x90) < 0x1000
                and page[:8] == b"\x01\x00\x00\x00\x01\x00\x00\x00"):
            return off, off
    raise ValueError("no unique text/data transition found")


def print_calls(image, off):
    for ins in function(image, off):
        if ins.id == X86_INS_CALL and ins.operands and ins.operands[0].type == CS_OP_IMM:
            print(f"{ins.address:#x} -> {ins.operands[0].imm:#x}")


def print_callers(image, off):
    # An E8 rel32 whose computed destination agrees is a candidate direct
    # call site; a user can inspect the enclosing function to reject data.
    needle = b"\xe8"
    pos = 0
    while (pos := image.data.find(needle, pos, image.text_end)) != -1:
        if pos + 5 <= image.text_end and pos + 5 + struct.unpack_from("<i", image.data, pos + 1)[0] == off:
            print(f"{pos:#x} -> {off:#x}")
        pos += 1


def print_datarefs(image, off):
    for ins in function(image, off):
        for op in ins.operands:
            if op.type == CS_OP_MEM and op.mem.base == X86_REG_RIP:
                print(f"{ins.address:#x} {ins.mnemonic} {ins.op_str} -> {ins.address + ins.size + op.mem.disp:#x}")


def print_syscalls(image):
    # Locate sysent structurally, not by a firmware-specific offset.
    narg = [0, 1, 0, 3, 3, 3, 1, 4, 0, 2, 1, 0, 1, 1, 3, 2, 3, 0, 0, 0, 0, 4, 2, 1]
    candidates = []
    for off in range(image.text_end, len(image.data) - 24 * 0x30, 8):
        if image.data[off] != 0 or image.data[off + 0x30] != 1:
            continue
        if all(image.data[off + i * 0x30] == n for i, n in enumerate(narg)):
            if all(image.base <= struct.unpack_from("<Q", image.data, off + i * 0x30 + 8)[0] < image.base + image.text_end for i in range(24)):
                candidates.append(off)
    if len(candidates) != 1:
        raise ValueError(f"sysent candidates: {list(map(hex, candidates))}")
    sysent = candidates[0]
    name_matches = list(matches(image.data, "4e 61 74 69 76 65 20 53 45 4c 46 00", image.text_end))
    if len(name_matches) != 1:
        raise ValueError(f"Native SELF name candidates: {len(name_matches)}")
    marker = struct.pack("<Q", image.base + name_matches[0][0])
    vectors = []
    pos = image.text_end
    while (pos := image.data.find(marker, pos)) != -1:
        vec = pos - 0x48
        if pos % 8 == 0 and vec >= image.text_end and image.pointer(vec + 8) == sysent and image.pointer(vec + 0x108) == vec:
            vectors.append(vec)
        pos += 1
    if len(vectors) != 1:
        raise ValueError(f"native sysentvec candidates: {list(map(hex, vectors))}")
    size = struct.unpack_from("<I", image.data, vectors[0])[0]
    print(f"sysent={sysent:#x} sysentvec={vectors[0]:#x} sv_size={size}")
    for number in range(size):
        thunk = image.pointer(sysent + number * 0x30 + 8)
        target = None
        if 0 <= thunk < image.text_end - 5 and image.data[thunk] == 0xe9:
            target = thunk + 5 + struct.unpack_from("<i", image.data, thunk + 1)[0]
        print(f"{number:3d} {thunk:#x} {target:#x}" if target is not None else f"{number:3d} {thunk:#x} (not an e9 thunk)")


def print_diff(left, off1, right, off2):
    def lines(image, off):
        result = []
        for ins in function(image, off):
            raw, fields = masked(ins)
            operands = ins.op_str
            for _, _, kind, _ in fields:
                operands = re.sub(r"0x[0-9a-f]+", f"<{kind}>", operands, count=1)
            result.append(f"{ins.address - off:+#06x} {ins.mnemonic:8} {operands}")
        return result
    for line in difflib.unified_diff(lines(left, off1), lines(right, off2), fromfile=left.spec["name"], tofile=right.spec["name"], lineterm=""):
        print(line)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="command", required=True)
    p = sub.add_parser("sig"); p.add_argument("image"); p.add_argument("offset", type=lambda x: int(x, 0))
    p = sub.add_parser("count"); p.add_argument("pattern")
    for name in ("syscalls", "envelope"):
        p = sub.add_parser(name); p.add_argument("image")
    for name in ("calls", "callers", "datarefs"):
        p = sub.add_parser(name); p.add_argument("image"); p.add_argument("offset", type=lambda x: int(x, 0))
    p = sub.add_parser("diff")
    p.add_argument("image1"); p.add_argument("offset1", type=lambda x: int(x, 0))
    p.add_argument("image2"); p.add_argument("offset2", type=lambda x: int(x, 0))
    args = ap.parse_args()
    if args.command in ("sig", "count"):
        imgs = [Image(s) for s in images()]
        try:
            if args.command == "count":
                print(" ".join(f"{im.spec['name']}={sum(1 for _ in matches(im.data, args.pattern))}" for im in imgs))
            else:
                image = next(im for im in imgs if args.image in (im.spec["name"], im.spec["path"], str(im.path)))
                instrs = function(image, args.offset)
                seen = set()
                proposed = 0
                fallback = None
                begins = range(8, min(64, len(instrs) - 4), 3) if len(instrs) > 12 else range(max(0, len(instrs) - 1))
                for begin in begins:
                    for width in sorted({min(len(instrs) - begin, n) for n in (8, 12, 18)}):
                        if width < 2:
                            continue
                        pattern = signature(instrs[begin:begin + width])
                        if pattern in seen:
                            continue
                        seen.add(pattern)
                        counts = [sum(1 for _ in matches(im.data, pattern)) for im in imgs]
                        proposal = f"{instrs[begin].address:#x}: {pattern}\n  " + " ".join(f"{im.spec['name']}={n}" for im, n in zip(imgs, counts))
                        if counts[imgs.index(image)] != 1:
                            if fallback is None:
                                fallback = proposal
                            continue
                        print(proposal)
                        proposed += 1
                        if proposed == 6:
                            return
                if not proposed and fallback is not None:
                    print(fallback + "\n  ambiguous; add context or choose another interior sequence")
        finally:
            for im in imgs:
                im.close()
        return
    if args.command == "diff":
        left, right = choose(args.image1), choose(args.image2)
        try:
            print_diff(left, args.offset1, right, args.offset2)
        finally:
            left.close(); right.close()
        return
    image = choose(args.image)
    try:
        if args.command == "envelope":
            end, start = envelope(image.data)
            print(f"{image.spec['name']} text_end={end:#x} data_start={start:#x}")
        elif args.command == "syscalls":
            print_syscalls(image)
        elif args.command == "calls":
            print_calls(image, args.offset)
        elif args.command == "callers":
            print_callers(image, args.offset)
        else:
            print_datarefs(image, args.offset)
    finally:
        image.close()


if __name__ == "__main__":
    main()
