"""Host port of the standalone module loader's PS5BLB1 validator.

The release validator enforces the compiled firmware-table ID set; pinned tests of
the original loader may explicitly pass ``require_table=False`` for its old format.
"""
import hashlib
from pathlib import Path
import re
import struct

MAGIC = b'PS5BLB1\0'
HEADER = struct.Struct('<8sHHIQQQQIIQQQQQ32s')
SEGMENT = struct.Struct('<QQQQQI')
SYSCALL = struct.Struct('<IHHII')
assert (HEADER.size, SEGMENT.size, SYSCALL.size) == (128, 44, 16)

OK, TRUNCATED, MAGIC_ERROR, VERSION_ERROR, SIZE_ERROR, CAP_ERROR = 0, -1, -2, -3, -4, -5
TABLE_ERROR, SEGMENT_ERROR, ENTRY_ERROR, SYSCALL_ERROR, DIGEST_ERROR, LEAF_CONFLICT = -6, -7, -8, -9, -10, -11
NAMES = {0: 'OK', -1: 'TRUNCATED', -2: 'MAGIC', -3: 'VERSION', -4: 'SIZE', -5: 'CAP', -6: 'TABLE',
         -7: 'SEGMENT', -8: 'ENTRY', -9: 'SYSCALL', -10: 'DIGEST', -11: 'LEAF_CONFLICT'}


def table_id_tag():
    """ID-set SHA-256 fingerprint, namespaced by the wire-table schema version."""
    root = Path(__file__).resolve().parents[1]
    header = (root / 'core/target/ps5/ps5_fw_ids.h').read_text()
    match = re.search(r'^#define PS5_FW_ID_SET_SHA256 "([0-9a-f]{64})"$', header, re.M)
    schema = re.search(r'^#define PS5_FW_TABLE_VERSION (\d+)u$',
                       (root / 'ps5/fw/table/ps5_fw_table.h').read_text(), re.M)
    if not match or not schema or int(schema.group(1)) > 255:
        raise ValueError('generated firmware-table ID-set digest or schema is missing')
    return int.from_bytes(bytes.fromhex(match.group(1))[:8], 'little') ^ (int(schema.group(1)) << 56)

MAX_SEGMENTS = 8
INIT_SYSCALL, DISPATCH_SYSCALL = 500, 504
SEG_R, SEG_W, SEG_X = 1, 2, 4
U64 = (1 << 64) - 1


def blob_digest(data):
    """SHA-256 of the file with the 32-byte digest field (offset 96) read as zeroes."""
    zero = bytes(32)
    if len(data) <= 96:
        return hashlib.sha256(data).digest()
    field = min(len(data) - 96, 32)
    return hashlib.sha256(data[:96] + zero[:field] + data[96 + field:]).digest()


def _inside(offset, length, total):
    return offset + length <= total and offset + length <= U64


def _overlap(a, an, b, bn):
    return a < b + bn and b < a + an


def validate(data, *, require_table=True):
    """Return (code, view). Release blobs must carry the compiled table ID-set tag."""
    view = {}
    if len(data) < HEADER.size:
        return TRUNCATED, view
    (magic, fmt, abi, header_size, file_size, image_size, caps, fw_mask, segment_count, syscall_count,
     segments_offset, syscalls_offset, init_offset, fini_offset, dispatch_offset, digest) = HEADER.unpack_from(data)
    view.update(file_size=file_size, image_size=image_size, segment_count=segment_count,
                init_offset=init_offset, dispatch_offset=dispatch_offset, digest=digest.hex())
    if magic != MAGIC:
        return MAGIC_ERROR, view
    if fmt != 1 or abi != 1 or header_size != HEADER.size:
        return VERSION_ERROR, view
    if file_size != len(data) or not image_size or image_size > U64:
        return SIZE_ERROR, view
    if caps or fw_mask != (table_id_tag() if require_table else 1) or fini_offset:
        return CAP_ERROR, view
    if not segment_count or segment_count > MAX_SEGMENTS or syscall_count != 2:
        return TABLE_ERROR, view
    segment_bytes = segment_count * SEGMENT.size
    syscall_bytes = syscall_count * SYSCALL.size
    if (segments_offset & 7 or syscalls_offset & 7 or segments_offset < header_size or
            syscalls_offset < header_size or not _inside(segments_offset, segment_bytes, len(data)) or
            not _inside(syscalls_offset, syscall_bytes, len(data)) or
            _overlap(segments_offset, segment_bytes, syscalls_offset, syscall_bytes)):
        return TABLE_ERROR, view
    meta_end = max(segments_offset + segment_bytes, syscalls_offset + syscall_bytes, HEADER.size)
    segments = [SEGMENT.unpack_from(data, segments_offset + i * SEGMENT.size) for i in range(segment_count)]
    syscalls = [SYSCALL.unpack_from(data, syscalls_offset + i * SYSCALL.size) for i in range(syscall_count)]
    view['segments'] = [dict(zip(('file_offset', 'image_offset', 'file_size', 'memory_size', 'alignment',
                                  'permissions'), s)) for s in segments]
    for i, (f_off, i_off, f_size, m_size, align, perms) in enumerate(segments):
        if (not m_size or f_size > m_size or not align or align & (align - 1) or align < 16 or
                f_off & (align - 1) or i_off & (align - 1) or f_off < meta_end or
                not _inside(f_off, f_size, len(data)) or not _inside(i_off, m_size, image_size) or
                not perms & SEG_R or perms & ~(SEG_R | SEG_W | SEG_X) or
                (perms & SEG_W and perms & SEG_X)):
            return SEGMENT_ERROR, view
        for q_f, q_i, q_fs, q_ms, _a, q_perms in segments[:i]:
            if _overlap(f_off, f_size, q_f, q_fs) or _overlap(i_off, m_size, q_i, q_ms):
                return SEGMENT_ERROR, view
            if (i_off >> 12) <= ((q_i + q_ms - 1) >> 12) and (q_i >> 12) <= ((i_off + m_size - 1) >> 12) \
                    and perms != q_perms:
                return LEAF_CONFLICT, view

    def executable(offset):
        return any(p & SEG_X and i <= offset < i + m for _f, i, _fs, m, _a, p in segments)

    if not executable(init_offset) or not executable(dispatch_offset):
        return ENTRY_ERROR, view
    if (syscalls[0] != (INIT_SYSCALL, 0, 0, 1, 1) or syscalls[1] != (DISPATCH_SYSCALL, 0, 0, 2, 2)):
        return SYSCALL_ERROR, view
    if blob_digest(data) != digest:
        return DIGEST_ERROR, view
    return OK, view


def prealloc_layout(image_size):
    """Mirror of phase3_prealloc_layout: (code_size, state_size, page_count, journal_size)."""
    code = (0x1000 + image_size + 0xfff) & ~0xfff
    pages = code // 0x1000
    journal = 24 + pages * 24  # sizeof(phase3_code_journal_t) header (magic, count, checksum) + 24-byte entries
    state = (0x1000 + journal + 0xfff) & ~0xfff
    return code, state, pages, journal
