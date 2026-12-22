#!/usr/bin/env python3
"""Host gates for generated firmware IDs, wire reader/builder, and the 10.60 filled-state fixture."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import struct
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from ps5_fw_baseline import BASELINE as BASELINE_COMMIT, files as baseline_files, read_bytes as baseline_bytes
sys.path.insert(0, str(ROOT / 'tests'))
from ps5_shim_host import COMMON, STAGED_SOURCES  # reuse the existing staged host compiler recipe
CC = os.environ.get('CORE_CC', 'gcc')
GEN = ROOT / 'tools/ps5-fw-table-gen.py'
REG = ROOT / 'ps5/fw/registry.json'
REF = ROOT / 'ps5/fw/filled_state_1060.json'
SOPOLL_RECIPES = {
    'ERROR': 'ps5.off.socket.so_error',
    'RECEIVE': 'ps5.off.socket.so_rcv_lowat',
    'SEND': 'ps5.off.socket.so_snd_ccc',
    'LOWAT': 'ps5.off.socket.so_snd_lowat',
    'OOB': 'ps5.off.socket.so_oobmark',
}



def run(*args, env=None):
    p = subprocess.run(args, cwd=ROOT, env=env, capture_output=True, text=True)
    if p.returncode:
        raise AssertionError(f'exit {p.returncode}: {args}\n{p.stdout}\n{p.stderr}')
    return p.stdout

def symbol_map(exe, out):
    symbols = []
    for line in run('nm', '-n', '-S', '--defined-only', exe).splitlines():
        parts = line.split()
        if len(parts) == 4 and parts[2] in 'tTdDbBrR' and int(parts[1], 16):
            symbols.append(line)
    out.write_text('\n'.join(symbols) + '\n')


def regenerate_baseline(tmp):
    # Assemble the pinned sources without relying on Git history.
    with tempfile.TemporaryDirectory(prefix='fw-baseline-', dir='/tmp') as td:
        root = Path(td)
        for path in baseline_files():
            dest = root / path
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(baseline_bytes(path))
        (root / 'tests').mkdir(exist_ok=True)
        shutil.copyfile(ROOT/'tests/ps5_fw_filled_state_host.c',
                        root/'tests/ps5_fw_filled_state_host.c')
        old_sources = [s for s in STAGED_SOURCES if s != 'core/target/ps5/ps5_ad_signal.c' and (
            s.startswith('core/target/ps5/ps5_ad_') or s in (
                'core/target/ps5/ps5_mm_adapt.c', 'core/target/ps5/ps5_ram.c', 'core/target/ps5/ps5_ownpt.c', 'core/target/ps5/ps5_ptpool.c', 'core/target/ps5/mm_pte.c',
                'core/target/ps5/ps5_sig_scratch.c', 'core/target/ps5/ps5_kmap.c', 'core/host/host_str.c'))]
        old_sources.append('core/target/ps5/ps5_pri.c')
        stubs = root/'tests/fw_baseline_stubs.c'
        stubs.write_text('''#include "lkl_host.h"
#include "ps5_tables.h"
void *ps5_host_curthread;
int (*lkl_host_ram_exports_live)(void);
int (*lkl_host_cpu_hook)(int, void *, const char *);
struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
unsigned long long ps5_cfi_thunk(unsigned id) { (void)id; return 0; }
int lkl_printf(const char *s, ...) { (void)s; return 0; }
''')
        inc = [arg.replace(str(ROOT), str(root), 1) if arg.startswith('-I') else arg for arg in COMMON]
        exe = tmp/'pre_refactor'
        run(CC, *inc, '-DPS5_FW_BASELINE=1', '-ffunction-sections', '-fdata-sections',
            '-Wl,--gc-sections', *[str(root/s) for s in old_sources],
            root/'tests/ps5_fw_filled_state_host.c', stubs, '-o', exe)
        symbols = tmp/'baseline_symbols.txt'
        symbol_map(exe, symbols)
        env={**os.environ, 'PS5_FW_SYMBOL_MAP': str(symbols)}
        baseline = run(exe, env=env)
        assert baseline == run(exe, env=env), 'archived baseline nondeterministic'
        assert json.loads(baseline)['baseline_commit'] == BASELINE_COMMIT
        return baseline



def check_sopoll_recipe_parity():
    source = (ROOT/'core/target/ps5/ps5_tables.c').read_text()
    patterns = dict(re.findall(r'^#define SOPOLL_(\w+) "([^"]+)"$', source, re.M))
    recipes = json.loads((ROOT/'ps5/fw/recipes/layout_other.json').read_text())
    by_id = {entry['id']: entry for entry in recipes['recipes']}
    assert set(patterns) == set(SOPOLL_RECIPES)
    for name, rid in SOPOLL_RECIPES.items():
        assert patterns[name] == by_id[rid]['trunk'][1]['bytes'], rid



def main():
    check_sopoll_recipe_parity()
    with tempfile.TemporaryDirectory(prefix='ps5-fw-table-') as td:
        tmp = Path(td)
        if '--regen-baseline' in sys.argv:
            regenerate_baseline(tmp)  # prove the archived source still emits the historical state
            print('PASS: pinned pre-network baseline reproduced')
            return
        hdr, golden, second = tmp / 'ids.h', tmp / 'golden.bin', tmp / 'ids2.h'
        snapshot = tmp / 'registry.json'
        snapshot.write_bytes(REG.read_bytes())
        run(sys.executable, GEN, '--registry', snapshot, '--check')
        run(sys.executable, GEN, '--registry', snapshot, '--header', hdr, '--golden-table', golden)
        run(sys.executable, GEN, '--registry', snapshot, '--header', second)
        assert hdr.read_bytes() == second.read_bytes(), 'generator nondeterministic'
        assert hdr.read_bytes() == (ROOT / 'core/target/ps5/ps5_fw_ids.h').read_bytes(), 'generated header stale'
        records = json.loads(snapshot.read_text())['records']
        ids = sorted(records, key=lambda r: r['id'])
        digest = hashlib.sha256(('\n'.join(r['id'] for r in ids)+'\n').encode()).hexdigest()
        assert digest in hdr.read_text()
        for macro, prefix in [('OFFSET', 'kabi.offset.'), ('SIZE', 'kabi.size.')]:
            body = hdr.read_text().split(f'#define PS5_FW_KABI_{macro}_FIELDS(X) \\')[1].split('\n#define ', 1)[0]
            assert len(re.findall(r'\bX\(', body)) == sum(r['id'].startswith(prefix) for r in ids)
        collision = tmp / 'collision.json'
        collision.write_text(json.dumps({'schema': 1, 'records': [
            {'id': 'a-b', 'kind': 'const', 'value': '0x1'},
            {'id': 'a_b', 'kind': 'const', 'value': '0x2'}]}))
        collision_result = subprocess.run([sys.executable, GEN, '--registry', str(collision),
                                           '--header', str(tmp / 'collision.h')],
                                          cwd=ROOT, capture_output=True, text=True)
        assert collision_result.returncode != 0 and 'collision' in collision_result.stderr
        probe = tmp / 'probe.c'
        probe.write_text(r'''#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "ps5/fw/table/ps5_fw_table.h"
#include "core/include/lkl_kabi.h"
int ps5_fw_table_build(const char *,size_t,uint8_t **,size_t *);
int main(int argc,char **argv) {
#define CHECK_ABI_OFFSET(s,f,id) (void)sizeof(((struct lkl_kabi *)0)->s##_##f);
    PS5_FW_KABI_OFFSET_FIELDS(CHECK_ABI_OFFSET)
#undef CHECK_ABI_OFFSET
#define CHECK_ABI_SIZE(s,id) (void)sizeof(((struct lkl_kabi *)0)->sizeof_##s);
    PS5_FW_KABI_SIZE_FIELDS(CHECK_ABI_SIZE)
#undef CHECK_ABI_SIZE
    FILE *f=fopen(argv[1],"rb");if(!f)return 2;
    if(fseek(f,0,SEEK_END))return 2;
    long n=ftell(f);if(n<0)return 2;
    rewind(f);uint8_t *p=malloc((size_t)n+1);if(!p)return 2;
    if(fread(p,1,(size_t)n,f)!=(size_t)n)return 2;
    fclose(f);
    int ok=ps5_fw_table_validate(p,(size_t)n)==0;
    if(argc==2) {
        if(!ok)return 3;
        for(unsigned i=0;i<PS5_FW_COUNT;i++) {
            if(ps5_fw_kinds[i]==PS5_FW_KIND_BYTES) {size_t len; if(!ps5_fw_table_bytes(p,(enum ps5_fw_id)i,&len))return 4;}
            else if(ps5_fw_kinds[i]==PS5_FW_KIND_CFI_ROUTE) {struct ps5_fw_route r;if(ps5_fw_table_route(p,(enum ps5_fw_id)i,&r))return 5;}
            else (void)ps5_fw_table_scalar(p,(enum ps5_fw_id)i);
        }
        return 0;
    }
    if(argc==3)return ok ? 6 : 0;
    p[n]=0;uint8_t *table=NULL;size_t size=0;
    int rc=ps5_fw_table_build((const char *)p,(size_t)n,&table,&size);
    if(argc==4 && strcmp(argv[3],"reject")==0)return rc ? 0 : 7;
    if(rc || ps5_fw_table_validate(table,size))return 8;
    FILE *out=fopen(argv[3],"wb");if(!out)return 9;
    if(fwrite(table,1,size,out)!=size || fclose(out))return 10;
    free(table);return 0;
}
''')
        run(CC, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I.', '-fsyntax-only', probe)
        exe = tmp / 'probe'
        run(CC, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I.', probe,
            ROOT / 'ps5/fw/table/ps5_fw_table_build.c', '-o', exe)
        run(exe, golden)
        data = bytearray(golden.read_bytes())
        size_match = re.search(r'^#define PS5_FW_TABLE_BYTES_MAX (\d+)u$',
                               hdr.read_text(), re.MULTILINE)
        assert size_match and len(data) <= int(size_match.group(1))
        assert data[16:48].hex() == digest
        assert struct.unpack_from('<II', data, 48) == (0x10600006, 0x00840f80)
        key_bytes = json.dumps({'firmware': 0x10600006, 'soc_id': 0x00840f80},
                               separators=(',', ':')).encode()
        assert data[56:88] == hashlib.sha256(key_bytes).digest()
        pool_start = 96 + 8 * len(ids)
        assert struct.unpack_from('<II', data, 88) == (len(ids), len(data)-pool_start)
        for i, row in enumerate(ids):
            v = struct.unpack_from('<Q', data, 96+8*i)[0]
            if row['kind'] in ('bytes', 'cfi_route'):
                off, n = v & ((1 << 48)-1), v >> 48
                payload = data[pool_start+off:pool_start+off+n]
                expected = (bytes.fromhex(row['value']) if row['kind'] == 'bytes' else
                            struct.pack('<4Q', *(int(row['value'][k], 16) for k in
                                                 ('table', 'entries', 'thunk', 'landing'))))
                assert payload == expected and n == len(expected), row['id']
            else:
                expected = int(row['value'], 16) if isinstance(row['value'], str) else row['value']
                assert v == expected, row['id']
        for label, mutation in [('magic', lambda b: b.__setitem__(0, b[0] ^ 1)),
                                ('id_set', lambda b: b.__setitem__(16, b[16] ^ 1)),
                                ('pool', lambda b: b.__setitem__(92, b[92] ^ 1))]:
            copy = bytearray(data); mutation(copy)
            bad = tmp / f'{label}.bin';bad.write_bytes(copy)
            run(exe, bad, 'reject')
        truncated = tmp / 'truncated.bin';truncated.write_bytes(data[:-1]);run(exe,truncated,'reject')
        pool_id = next(i for i, r in enumerate(ids) if r['kind'] in ('bytes', 'cfi_route'))
        outside = bytearray(data)
        old = struct.unpack_from('<Q', outside, 96+8*pool_id)[0]
        struct.pack_into('<Q', outside, 96+8*pool_id,
                         (old & (0xffff << 48)) | (len(data)-pool_start+1))
        bad = tmp/'outside_pool.bin';bad.write_bytes(outside);run(exe,bad,'reject')
        wrong_count = bytearray(data)
        struct.pack_into('<I', wrong_count, 88, len(ids)-1)
        bad = tmp/'wrong_count.bin';bad.write_bytes(wrong_count);run(exe,bad,'reject')
        byte_id = next(i for i, r in enumerate(ids) if r['kind'] == 'bytes')
        oversized = bytearray(data)
        old = struct.unpack_from('<Q', oversized, 96+8*byte_id)[0]
        struct.pack_into('<Q', oversized, 96+8*byte_id, old + (1 << 48))
        bad = tmp/'oversized_item.bin';bad.write_bytes(oversized);run(exe,bad,'reject')
        key={'firmware':0x10600006,'soc_id':0x00840f80}
        resolved={'schema':1,'key':key,'ids':{r['id']:{'status':'resolved','value':r['value']} for r in ids}}
        inp=tmp/'resolved.json';inp.write_text(json.dumps(resolved,separators=(',',':')))
        built=tmp/'built.bin';run(exe,inp,'build',built)
        assert built.read_bytes() == golden.read_bytes(), 'builder/golden table mismatch'
        resolved['ids'][ids[0]['id']]['status']='unresolved'
        inp.write_text(json.dumps(resolved,separators=(',',':')))
        run(exe,inp,'build','reject')
        identity = {
            'firmware': '0x10600006', 'soc_id': '0x00840f80',
            'build': '10.60', 'masked_text_sha256': 'a'*64,
            'recipes_sha256': 'b'*64, 'id_set_sha256': digest,
            'kimports_version': int(re.search(r'#define LKL_KIMPORTS_VERSION\s+(\d+)u',
                                               (ROOT/'core/include/lkl_kimports.h').read_text())[1]),
            'kabi_version': int(re.search(r'#define LKL_KABI_VERSION\s+(\d+)u',
                                          (ROOT/'core/include/lkl_kabi.h').read_text())[1]),
            'table_schema': 1,
        }
        compact = lambda x: json.dumps(x, separators=(',', ':'))
        entry = {'schema': 1,
                 'key': hashlib.sha256(compact(identity).encode()).hexdigest(),
                 'identity': identity, 'state': 'verified',
                 'values': {r['id']: r['value'] for r in ids}}
        cache = tmp/'cache.json'
        cache.write_text(compact(entry))
        wire = tmp/'cache.bin'
        run(exe,cache,'build',wire)
        assert wire.read_bytes()[96:] == golden.read_bytes()[96:]
        assert wire.read_bytes()[56:88].hex() == entry['key']
        oversized_value = dict(entry['values'])
        byte_name = ids[byte_id]['id']
        oversized_value[byte_name] = oversized_value[byte_name] + '00'
        entry['values'] = oversized_value
        cache.write_text(compact(entry));run(exe,cache,'build','reject')
        entry['values'] = {r['id']: r['value'] for r in ids}
        entry['state'] = 'discovered'
        cache.write_text(compact(entry));run(exe,cache,'build','reject')
        entry['state'] = 'verified'
        entry['key'] = '0'*64
        cache.write_text(compact(entry));run(exe,cache,'build','reject')
        identity['id_set_sha256'] = '0'*64
        entry['key'] = hashlib.sha256(compact(identity).encode()).hexdigest()
        cache.write_text(compact(entry));run(exe,cache,'build','reject')
        identity['id_set_sha256'] = digest
        entry['key'] = hashlib.sha256(compact(identity).encode()).hexdigest()
        entry['values'].pop(ids[-1]['id'])
        cache.write_text(compact(entry));run(exe,cache,'build','reject')
        # Reuse the staged host recipe, but link only sources the standalone table call needs.
        sources = [s for s in STAGED_SOURCES if s != 'core/target/ps5/ps5_ad_signal.c' and (
            s.startswith('core/target/ps5/ps5_ad_') or s in (
                'core/target/ps5/ps5_mm_adapt.c','core/target/ps5/ps5_ram.c','core/target/ps5/ps5_ownpt.c','core/target/ps5/ps5_ptpool.c',
                'core/target/ps5/mm_pte.c','core/target/ps5/ps5_sig_scratch.c','core/target/ps5/ps5_kmap.c','core/target/ps5/ps5_pasid.c','core/target/ps5/ps5_hostfs.c','core/target/ps5/ps5_hostview.c','core/host/host_str.c'))]
        sources += ['core/target/ps5/ps5_pri.c', 'core/target/ps5/ps5_fw.c', 'core/target/ps5/ps5_cfi.c', 'core/mm/pgown.c']
        stubs=tmp/'stubs.c'
        stubs.write_text('''#include "lkl_host.h"
#include "ps5_tables.h"
#include "ps5_hostbe.h"
void *ps5_host_curthread;
int (*lkl_host_ram_exports_live)(void);
int (*lkl_host_cpu_hook)(int, void *, const char *);
int (*lkl_host_pri_hook)(void *, int);                  /* ps5_pri_bind installs it (LKL_PRI_KTHREAD, since 8f42d20c9); the real core links host_thread.c */
unsigned int (*lkl_host_pri_apply)(void *, lkl_u32, lkl_s32, struct lkl_host_priority *);
unsigned int lkl_host_pri_remote;
unsigned long long (*lkl_host_born_hook)(int, void *, void *, unsigned long long);
const struct lkl_host_backend lkl_ps5_host_backend;      /* the host view backend (ps5_hostbe.c, a661eae24) is not part of this standalone link */
void ps5_hostbe_bind(const struct ps5_bases *b) { (void)b; }
void ps5_bthid_bind(const struct ps5_bases *b) { (void)b; }   /* ps5_bthid.c: its own host test (ps5_bthid_host) */
void ps5_ds4_bind(const struct ps5_bases *b) { (void)b; }     /* ps5_ds4.c: its own host test (ps5_ds4_host) */
struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
/* CFI route specifications are bound from the golden wire table. */
int lkl_printf(const char *s, ...) { (void)s; return 0; }
''')
        filled=tmp/'filled'
        run(CC, *COMMON, '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
            *[str(ROOT/s) for s in sources], ROOT/'tests/ps5_fw_filled_state_host.c', stubs, '-o', filled)
        symbols=tmp/'symbols.txt'
        symbol_map(filled, symbols)
        host_env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden),
                  'PS5_FW_SYMBOL_MAP': str(symbols)}
        first=run(filled, env=host_env)
        second=run(filled, env=host_env)
        assert first == second, 'filled state nondeterministic'
        if first.encode() != REF.read_bytes():
            expected, observed = json.loads(REF.read_text()), json.loads(first)
            for group in ('kimports', 'kabi', 'stats', 'routes', 'adapter_raw_observed'):
                old, new = expected[group], observed[group]
                changed = [(key, old.get(key), new.get(key))
                           for key in sorted(old.keys() | new.keys()) if old.get(key) != new.get(key)]
                if changed:
                    print(f'{group}: {len(changed)} mismatches')
                    for key, old_value, new_value in changed[:24]:
                        print(f'  {key}: {old_value} -> {new_value}')
            if os.environ.get('PS5_FW_UPDATE_FILLED') == '1':       # after an intended ABI change (reviewed from the diff above): rewrite the fixture
                REF.write_bytes(first.encode())
                print(f'rewrote {REF}')
                return
            raise AssertionError('filled state fixture stale (PS5_FW_UPDATE_FILLED=1 rewrites it after an intended change)')
        state=json.loads(first)
        assert len(state['adapter_raw_observed']) > 100, 'adapter bindings not captured'
        print(f'PASS: table IDs {len(ids)}; filled imports {len(state["kimports"])} '
              f'kabi {len(state["kabi"])} adapter raw {len(state["adapter_raw_observed"])} '
              f'routes {len(state["routes"])}; private adapters not observable '
              f'{len(state["adapter_private_unreachable"])}')


if __name__ == '__main__':
    main()
