"""Decode the core's log ring as read out of the module image (ps5/core_ring_layout.h).

The ring is wait-free for producers (core/host/host_log.c): entry i of lap L carries seq = L * 2048 + i + 1 once complete.
`decode` applies exactly the reader's rules (lkl_host_log_read): entries older than one lap are lost, an unpublished or
lapped slot is lost, text is the concatenation of the payloads in sequence order.

`parse_ack_lines` rebuilds the image bytes the loader's core mode sent as `PHASE3_ACK ring off=<16 hex> len=<4 hex> <hex>`
lines (the header line `ring-header` and the ring chunks), so a collector log can be decoded after the fact.
"""
import struct

HEADER_MAGIC = 0x0045524F434C4B4C
ENTRIES = 2048
ENTRY_BYTES = 128
PAYLOAD = 118
ENTRIES_OFF = 0x80
RING_BYTES = ENTRIES_OFF + ENTRIES * ENTRY_BYTES
HDR_LOG_OFF, HDR_LOG_SIZE = 0xc0, 0xc8


def header_ring(header):
    """(log_off, log_size) from the first bytes of the image, or raise ValueError."""
    if len(header) < 0xd0:
        raise ValueError('header shorter than 0xd0 bytes')
    magic = struct.unpack_from('<Q', header, 0)[0]
    if magic != HEADER_MAGIC:
        raise ValueError(f'not a core image header: {magic:#x}')
    log_off, log_size = struct.unpack_from('<QQ', header, HDR_LOG_OFF)
    if log_size != RING_BYTES:
        raise ValueError(f'unexpected ring size {log_size:#x}')
    return log_off, log_size


def decode(ring):
    """Return (text, lost_entries, head) for the ring bytes (log_size long)."""
    if len(ring) < RING_BYTES:
        raise ValueError('short ring')
    head = struct.unpack_from('<Q', ring, 0)[0]
    cur, lost = 0, 0
    if head - cur > ENTRIES:
        lost += head - ENTRIES - cur
        cur = head - ENTRIES
    out = bytearray()
    while cur < head:
        base = ENTRIES_OFF + (cur % ENTRIES) * ENTRY_BYTES
        seq, length = struct.unpack_from('<QH', ring, base)
        if seq < cur + 1:                 # producer between reserve and publish (or never published): count and skip
            lost += 1
        elif seq > cur + 1:               # lapped
            lost += 1
        else:
            out += ring[base + 10:base + 10 + min(length, PAYLOAD)]
        cur += 1
    return out.decode('utf-8', 'replace'), lost, head


def parse_ack_lines(lines, previous=False):
    """Image bytes by offset from `PHASE3_ACK ring ...` collector lines: {offset: bytes}. previous=True reads the `ring0` lines instead: the
    ring of the module image that was in place BEFORE this run's re-init (patch 94)."""
    kinds = ('ring0', 'ring0-header') if previous else ('ring', 'ring-header')
    chunks = {}
    for line in lines:
        parts = line.split()
        if parts and parts[0] != 'PHASE3_ACK' and 'PHASE3_ACK' in parts:    # collector logs prefix a timestamp: `<epoch.ms> PHASE3_ACK ring ...`
            parts = parts[parts.index('PHASE3_ACK'):]
        if len(parts) < 5 or parts[0] != 'PHASE3_ACK' or parts[1] not in kinds:
            continue
        fields = dict(p.split('=', 1) for p in parts[2:4])
        offset, length = int(fields['off'], 16), int(fields['len'], 16)
        data = bytes.fromhex(parts[4]) if len(parts) > 4 else b''
        if len(data) != length:
            raise ValueError(f'ring chunk at {offset:#x}: {len(data)} bytes, header says {length}')
        chunks[offset] = data
    return chunks


def assemble(chunks, size):
    """Contiguous bytes [0, size) of the image from chunks; gaps raise."""
    out = bytearray(size)
    seen = bytearray(size)
    for offset, data in chunks.items():
        end = offset + len(data)
        if end > size:
            continue
        out[offset:end] = data
        seen[offset:end] = b'\x01' * len(data)
    return bytes(out), seen


def ring_from_chunks(chunks):
    """Ring bytes from collector chunks keyed by image offset: needs the header chunk at 0 and full coverage of the ring."""
    if 0 not in chunks:
        raise ValueError('no ring-header chunk at image offset 0')
    log_off, log_size = header_ring(chunks[0])
    image, seen = assemble(chunks, log_off + log_size)
    if not all(seen[log_off:log_off + log_size]):
        missing = seen[log_off:log_off + log_size].count(0)
        raise ValueError(f'{missing} ring bytes were not received')
    return image[log_off:log_off + log_size]


STAGE_NAMES = {0: 'ARGS', 1: 'BIND', 2: 'INIT', 3: 'BOOT'}
CODES = {0: 'OK', 1: 'CTX', 2: 'STAGE', 3: 'BASES', 4: 'TD', 5: 'FETCH', 6: 'ALIGN', 7: 'RELOC', 8: 'TABLES', 9: 'INIT', 10: 'STATE',
         11: 'BOOT_BLOCKED', 12: 'FINI_BUSY', 13: 'SEALED'}


def decode_status(word):
    """td_retval[1] of a stage or FINI call (core/target/ps5/ps5_abi.h PS5_STATUS)."""
    if word >> 48 != 0x5035:
        raise ValueError(f'not a core status word: {word:#x}')
    code = word & 0xffffff
    return dict(max_stage=(word >> 40) & 0xff, done=(word >> 32) & 0xff, requested=(word >> 24) & 0xff,
                code=code & 0xff, name=CODES.get(code & 0xff, '?'), detail=code >> 8,
                ok=(code == 0))


def main(argv):
    """python3 ps5/core_ring.py COLLECTOR_LOG [STATUS_WORD]: print the decoded ring (and the status word)."""
    import sys
    if not argv:
        print(main.__doc__, file=sys.stderr)
        return 2
    lines = open(argv[0], errors='replace').read().splitlines()
    ring = ring_from_chunks(parse_ack_lines(lines))
    text, lost, head = decode(ring)
    print(text, end='' if text.endswith('\n') else '\n')
    print(f'-- ring head={head} lost_entries={lost}')
    if len(argv) > 1:
        print('-- status', decode_status(int(argv[1], 0)))
    return 0


if __name__ == '__main__':
    import sys
    sys.exit(main(sys.argv[1:]))
