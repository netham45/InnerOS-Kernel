#!/usr/bin/env python3
"""Launches Linux again after every way a session or a loader can end, with the whole release loader against a simulated PS5 kernel (tests/ps5_loader_launch_host.c).

The loader is built twice from the release's patch chain: as it was before 9d-old-core (the loader of v0.1.72-pf210, which produces the state it leaves behind) and as it is."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
import build_module_loader as bml  # noqa: E402
import loader_blob  # noqa: E402

RELEASE = json.loads((ROOT / 'ps5/release/loader.json').read_text())
IMAGE = 0x40000
OLD_CHAIN = RELEASE['patches'][:RELEASE['patches'].index('9d-old-core')]      # the last release's chain, whatever is added after 9d
SOURCES = ('phase3_module1060.c', 'phase2_router1060.c', 'firmware_profile1060.c', 'kdlsym.c', 'paging.c', 'util.c')


def core(name, code_bytes, style, ids):
    """A container with a core image the simulation understands: header and code (RX), then data (RW)."""
    data_offset, log = code_bytes, 0x400
    image = bytearray(IMAGE)
    struct.pack_into('<Q', image, 0, 0x0045524F434C4B4C)
    struct.pack_into('<Q', image, 40, IMAGE)
    struct.pack_into('<QQ', image, 0xc0, data_offset + log, 0x800)
    struct.pack_into('<QQ', image, 240, data_offset, data_offset + 4)
    image[0x1000:0x1020] = ids
    struct.pack_into('<IIQ', image, 0x1020, style, 0, data_offset)
    image[0x1100:code_bytes] = b'\x90' * (code_bytes - 0x1100)
    file_offset = 0x1000
    header = [loader_blob.MAGIC, 1, 1, 128, file_offset + IMAGE, IMAGE, 0, loader_blob.table_id_tag(), 2, 2, 128, 128 + 88, 0x1100, 0, 0x1140, bytes(32)]
    out = bytearray(file_offset + IMAGE)
    out[file_offset:] = image
    loader_blob.HEADER.pack_into(out, 0, *header)
    loader_blob.SEGMENT.pack_into(out, 128, file_offset, 0, code_bytes, code_bytes, 0x1000, 5)
    loader_blob.SEGMENT.pack_into(out, 172, file_offset + code_bytes, code_bytes, IMAGE - code_bytes, IMAGE - code_bytes, 0x1000, 3)
    loader_blob.SYSCALL.pack_into(out, 216, 500, 0, 0, 1, 1)
    loader_blob.SYSCALL.pack_into(out, 232, 504, 0, 0, 2, 2)
    out[0x800:0x808] = name.encode().ljust(8)
    out[96:128] = loader_blob.blob_digest(out)
    assert loader_blob.validate(out)[0] == loader_blob.OK
    return out


def run(*command):
    subprocess.run([str(c) for c in command], check=True)


def build_side(tmp, side, chain, entry, sources):
    """One loader, staged and patched into tmp/side: (flags, objects of `sources`, object of its main, renamed to `entry`)."""
    defines = [f'-D{k}="{tmp / v}"' for k, v in (('PHASE3_BLOB_PATH', 'core.blob'), ('PHASE3_SESSION_PATH', 'session.cfg'), ('PHASE3_FW_LOCATOR_PATH', 'module.locator'), ('SIM_DIR', '.'))]
    defines += [f'-DLOADER_ACK_PORT={20000 + os.getpid() % 20000}', f'-DSIM_IMAGE={IMAGE}ULL', f'-DSIM_BLOB={IMAGE + 0x1000}']
    knobs = ['-D' + k for k in RELEASE['knobs']] + ['-DLOADER_ACK_ACCEPT_MS=43200000']
    names = sorted(['00-build-knobs', *chain])
    (tmp / side).mkdir()
    src, _ = bml.stage_source(bml.DEFAULT_SOURCE, tmp / side, names)
    bml.apply_patches(src, names)
    for path in (*src.glob('*.inc'), src / 'phase3_runtime1060.c'):
        text = path.read_text().replace('nanosleep(&delay, NULL)', 'sim_nap(&delay)')
        text = text.replace('__asm__("r8") = (uint32_t)getpid()', '__asm__("r8") = (uint32_t)sim_pid')      # a call between register variables is clang's to keep, not gcc's
        text = text.replace('raw_syscall(SYS_getpid,', 'raw_syscall(20,')
        path.write_text(text.replace('"syscall\\n\\tsetc', '"call sim_syscall_entry\\n\\tsetc'))
    include = [f'-I{ROOT}/tests/ps5_loader_sim_sdk', f'-I{ROOT}/tests/ps5_loader_fake_sdk', f'-I{src}', f'-I{src}/include']
    flags = ['-std=gnu11', '-D_GNU_SOURCE', '-O1', '-g', '-mno-red-zone', '-fcf-protection=none', '-Wall', '-Werror', '-Wno-unused-function', '-Wno-format-truncation', '-Wno-misleading-indentation', *knobs, *defines, *include]
    parts = []
    for source in sources:
        parts.append(tmp / side / f'{source}.o')
        run('cc', *flags, '-c', src / source, '-o', parts[-1])
    main_o = tmp / f'{side}.o'
    run('cc', *flags, f'-Dmain={entry}', '-Dsim_nap(d)=((void)(d),0)', '-Wno-unused-value', '-c', src / 'phase3_runtime1060.c', '-o', main_o)
    return flags, parts, main_o


def main():
    stride = sys.argv[1] if len(sys.argv) > 1 else '11'      # a loader is killed at every stride-th marker
    (ROOT / 'build').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='loader-launch-', dir=ROOT / 'build') as name:
        tmp = Path(name)
        golden = tmp / 'golden.bin'
        run(sys.executable, ROOT / 'tools/ps5-fw-table-gen.py', '--check', '--golden-table', golden)
        ids = golden.read_bytes()[16:48]
        (tmp / 'old.blob').write_bytes(core('old', 0x3000, 0, ids))
        (tmp / 'new.blob').write_bytes(core('new', 0x5000, 1, ids))
        objects = []
        # nothing of either loader but its main may meet the other's: the new one's other sources serve both, and each main keeps only its entry
        for side, chain, entry, sources in (('old', OLD_CHAIN, 'old_loader_main', ()), ('new', RELEASE['patches'], 'loader_main', SOURCES)):
            flags, parts, main_o = build_side(tmp, side, chain, entry, sources)
            run('objcopy', f'--keep-global-symbol={entry}', main_o)
            objects += [*parts, main_o]
        binary = tmp / 'launch'
        run('cc', *flags, '-Wextra', '-Wno-unused-function', ROOT / 'tests/ps5_loader_launch_host.c', *objects, '-no-pie', '-o', binary)
        run(binary, golden, stride)


if __name__ == '__main__':
    main()
