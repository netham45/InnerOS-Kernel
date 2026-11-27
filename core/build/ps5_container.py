"""Wrap a packed core image in the user's PS5BLB1 v1 container (docs/PS5_PORT_PLAN.md 2.2, 3.1).

The container is what the user's standalone `module_loader.elf` reads from /data/module-loader/phase3_hello.blob.  The
loader validates it (`ps5/loader_blob.py` is the host port of `phase3_blob_validate`), allocates `0x1000 + image_size`
bytes of kernel memory, copies every segment to `C + 0x1000 + image_offset`, zero-fills the rest and publishes each
4 KiB leaf.  With the stock loader every leaf ends RX (W is validated but not applied); with the default-off
`-DPHASE3_SEGMENT_PERMISSIONS` patch (loader option A, `ps5/loader-patches/standalone-30-segment-permissions.patch`)
the leaf follows the segment: X -> RX, W -> RW+NX, R only and uncovered pages -> R+NX.

Layout of the core image (lkl_core_abi.h, core/build/blob-ps5.lds) and the segments derived from it, all 4 KiB aligned:

    [0, text_off)              header + .lkl_keep (state, tables, cloned vectors, log pointers)    RW   file
    [text_off, code_end)       .text only (code; __core_code_end is page aligned by blob-ps5.lds)  RX   file
    [code_end, image end)      .rodata + dynamic metadata + .data + pristine copy + relocation table RW file
    [bss_off, total_size)      .bss (the log ring lives here)                                      RW   no file bytes
    [total_size, image_size)   zero padding up to the 64 MiB the loader's tested allocation shape  uncovered (R+NX)

.rodata is RW because 1366 R_X86_64_RELATIVE targets of the Linux objects sit in it (const tables of function pointers): the
first entry's self-relocation stores into them, and a store into an RX leaf is a kernel page fault.  Without `code_end` (a
FreeBSD-layout image) the plan degrades to the unmerged text range and `check_relocations` reports every such target.

A segment is never W+X and segments never share a leaf with different permissions (the loader's validator rules).  The
packed RELATIVE relocation table must only target writable pages: the first entry (`lkl_core_relocate`) stores into
them, and a store into an RX leaf is a kernel page fault.
"""
import hashlib
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'ps5'))
import loader_blob  # noqa: E402  the host port of the loader's validator: the one definition of the rules

PAGE = 4096
IMAGE_BYTES = 64 * 1024 * 1024          # the shape of the user's tested runs (build_iface_module.package)
FILE_IMAGE_OFFSET = PAGE                # container metadata page, then the image bytes
SYSCALL_RECORD_OFFSET = 176             # header(128) + one segment slot (44), aligned to eight
SEGMENT_TABLE_OFFSET = 128
R, W, X = loader_blob.SEG_R, loader_blob.SEG_W, loader_blob.SEG_X


def up(value, to=PAGE):
    return (value + to - 1) & -to


def segments(fields, code_end=None):
    """[(image_offset, file_size, memory_size, perms)] for the core image described by `fields` (+ `code_end`, see the docstring)."""
    text, data, bss = fields['text_off'], fields['data_off'], fields['bss_off']
    image_end, total = fields['image_size'], fields['total_size']
    for name, value in (('text_off', text), ('data_off', data), ('bss_off', bss), ('total_size', total)):
        if value % PAGE:
            raise ValueError(f'{name} {value:#x} is not 4 KiB aligned')
    if not 0 < text <= data <= up(image_end) <= bss <= total:
        raise ValueError('core image layout is not header | text | data | bss')
    if code_end is None:
        result = [(0, text, text, R | W),
                  (text, data - text, data - text, R | X),
                  (data, up(image_end) - data, up(image_end) - data, R | W)]
    else:
        if code_end % PAGE or not text < code_end <= data:
            raise ValueError(f'code_end {code_end:#x} is not a page boundary inside the text range')
        result = [(0, text, text, R | W),
                  (text, code_end - text, code_end - text, R | X),
                  (code_end, up(image_end) - code_end, up(image_end) - code_end, R | W)]
    if total > bss:
        result.append((bss, 0, total - bss, R | W))
    return result


def writable_ranges(segs):
    return [(off, off + mem) for off, _file, mem, perms in segs if perms & W]


def check_relocations(segs, relocs):
    """Every RELATIVE target (8 bytes) must lie wholly inside a writable segment."""
    spans = writable_ranges(segs)
    bad = [offset for offset, _kind, _symbol, _addend in relocs
           if not any(lo <= offset and offset + 8 <= hi for lo, hi in spans)]
    return [f'{len(bad)} relocation targets lie outside the writable segments (first {bad[0]:#x}): a store there faults '
            f'in an RX leaf'] if bad else []


def build(blob, fields, init_offset, dispatch_offset, image_bytes=IMAGE_BYTES, code_end=None):
    """The PS5BLB1 v1 file for the packed core image `blob` (len == fields['image_size'])."""
    if len(blob) != fields['image_size']:
        raise ValueError('blob length does not equal image_size')
    if image_bytes % PAGE or image_bytes < FILE_IMAGE_OFFSET + up(fields['total_size']):
        raise ValueError('image_bytes must be page aligned and hold total_size')
    segs = segments(fields, code_end)
    if len(segs) > loader_blob.MAX_SEGMENTS:
        raise ValueError('too many segments')
    # The segment table (<= 8 x 44 bytes) and the two 16-byte syscall records share the metadata page: segments from
    # 128, syscall records after them, both 8-byte aligned and not overlapping.
    syscalls_offset = up(SEGMENT_TABLE_OFFSET + len(segs) * loader_blob.SEGMENT.size, 8)
    if syscalls_offset + 2 * loader_blob.SYSCALL.size > FILE_IMAGE_OFFSET:
        raise ValueError('container metadata overflows its page')
    padded = bytes(blob) + bytes(up(len(blob)) - len(blob))
    data = bytearray(image_bytes)           # file size == image size == 64 MiB (zero tail)
    data[0:128] = loader_blob.HEADER.pack(
        loader_blob.MAGIC, 1, 1, loader_blob.HEADER.size, image_bytes, image_bytes, 0,
        loader_blob.FIRMWARE_MASK_1060_REGULAR, len(segs), 2, SEGMENT_TABLE_OFFSET, syscalls_offset,
        init_offset, 0, dispatch_offset, bytes(32))
    for i, (off, file_size, mem_size, perms) in enumerate(segs):
        loader_blob.SEGMENT.pack_into(data, SEGMENT_TABLE_OFFSET + i * loader_blob.SEGMENT.size,
                                      FILE_IMAGE_OFFSET + off, off, file_size, mem_size, PAGE, perms)
        data[FILE_IMAGE_OFFSET + off:FILE_IMAGE_OFFSET + off + file_size] = padded[off:off + file_size]
    loader_blob.SYSCALL.pack_into(data, syscalls_offset, loader_blob.INIT_SYSCALL, 0, 0, 1, 1)
    loader_blob.SYSCALL.pack_into(data, syscalls_offset + 16, loader_blob.DISPATCH_SYSCALL, 0, 0, 2, 2)
    data[96:128] = loader_blob.blob_digest(bytes(data))
    return bytes(data)


def check(container, blob, fields, relocs, init_offset, dispatch_offset, code_end=None):
    """Errors (empty == the loader accepts it and the core can run from the permissions it will get)."""
    errors = []
    code, view = loader_blob.validate(container)
    if code:
        errors.append(f'loader validator refuses the container: {loader_blob.NAMES[code]} ({code})')
        return errors
    if view['init_offset'] != init_offset or view['dispatch_offset'] != dispatch_offset:
        errors.append('entry offsets differ from the ELF symbols')
    segs = segments(fields, code_end)
    padded = bytes(blob) + bytes(up(len(blob)) - len(blob))
    errors += check_relocations(segs, relocs)
    for kind, offset in (('init', init_offset), ('dispatch', dispatch_offset)):
        if not any(perms & X and off <= offset < off + mem for off, _f, mem, perms in segs):
            errors.append(f'{kind} entry {offset:#x} is not in an executable segment')
    for s in view['segments']:
        if s['file_offset'] != FILE_IMAGE_OFFSET + s['image_offset']:
            errors.append('segment file offset does not mirror its image offset')
        got = container[s['file_offset']:s['file_offset'] + s['file_size']]
        if got != padded[s['image_offset']:s['image_offset'] + s['file_size']]:
            errors.append(f"segment at {s['image_offset']:#x} differs from the packed core image")
    if len(container) != view['image_size'] or view['image_size'] != IMAGE_BYTES:
        errors.append('container is not the 64 MiB shape of the tested runs')
    if hashlib.sha256(container[:96] + bytes(32) + container[128:]).digest() != container[96:128]:
        errors.append('digest field disagrees with the file')
    return errors
