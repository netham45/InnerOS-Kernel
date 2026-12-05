"""Golden wire-table preamble for standalone interface-family C fixtures."""
import atexit
from functools import lru_cache
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

@lru_cache(maxsize=1)
def golden_path():
    directory = Path(tempfile.mkdtemp(prefix='fw-cutover-iface-fixture-'))
    atexit.register(shutil.rmtree, directory, ignore_errors=True)
    golden = directory / 'golden.bin'
    subprocess.run(['python3', str(ROOT / 'tools/ps5-fw-table-gen.py'),
                    '--golden-table', str(golden)], check=True)
    return golden


def golden_scalar(record_id):
    import re
    import struct
    name = 'PS5_FW_' + re.sub(r'[^A-Z0-9_]', '_', record_id.upper())
    header = (ROOT / 'core/target/ps5/ps5_fw_ids.h').read_text()
    match = re.search(r'^\s+' + name + r' = (\d+),$', header, re.MULTILINE)
    if match is None:
        raise ValueError(f'firmware ID absent from generated header: {record_id}')
    return struct.unpack_from('<Q', golden_path().read_bytes(),
                              96 + 8 * int(match.group(1)))[0]


@lru_cache(maxsize=1)
def golden_preamble():
    golden = golden_path()
    return f'''#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <assert.h>
#include <stdio.h>
#include "ps5/fw/table/ps5_fw_table.h"
#define PS5_IFACE_FW_TABLE_DECLARED
#define PS5_IFACE_CLONE_FW_VALUE ps5_iface_value
static uint8_t ps5_iface_fw_blob[PS5_FW_TABLE_BYTES_MAX];
static inline uint64_t ps5_iface_value(enum ps5_fw_id id)
{{
    return ps5_fw_table_scalar(ps5_iface_fw_blob, id);
}}
static void ps5_iface_bind_golden(void) __attribute__((constructor));
static void ps5_iface_bind_golden(void)
{{
    FILE *file = fopen({json.dumps(str(golden))}, "rb");
    assert(file);
    size_t length = fread(ps5_iface_fw_blob, 1, sizeof(ps5_iface_fw_blob), file);
    assert(!ferror(file) && fgetc(file) == EOF);
    fclose(file);
    assert(ps5_fw_table_validate(ps5_iface_fw_blob, length) == 0);
}}
'''
