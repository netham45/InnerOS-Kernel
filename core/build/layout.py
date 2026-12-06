"""Read the C contract's actual layout rather than duplicating Python structs."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FIELDS = ('magic version size flags kimports_version kabi_version reserved0 '
          'image_size total_size align text_off text_size data_off data_size '
          'data_pristine_off bss_off bss_size reloc_off reloc_count ctl_entry_off '
          'kctl_entry_off boot_copyin relocated_base imports_off imports_size '
          'kabi_off kabi_size log_off log_size build_id booted_off fini_step_off').split()
CONSTANTS = ('LKL_BLOB_MAGIC LKL_CORE_ABI_VERSION LKL_KIMPORTS_VERSION '
             'LKL_KABI_VERSION LKL_BLOB_ALIGN LKL_TARGET_BLOB_ALIGN LKL_BLOB_F_CORE_TEST').split()


def target_defines():
    """`LKL_TARGET=ps5` in the environment compiles the contract for the PS5 target (core/include/lkl_target.h)."""
    target = os.environ.get('LKL_TARGET', 'freebsd')
    if target not in ('freebsd', 'ps5'):
        raise ValueError('LKL_TARGET must be freebsd or ps5: ' + target)
    return ['-DLKL_TARGET_PS5=1'] if target == 'ps5' else []


def layout(cc=None, include_dir=None):
    include_dir = Path(include_dir or ROOT / 'core/include')
    # A bundle sealed before lkl_target.h existed has no target header: its image alignment is LKL_BLOB_ALIGN.
    target = ('#include "lkl_target.h"\n' if (include_dir / 'lkl_target.h').is_file()
              else '#include "lkl_core_abi.h"\n#define LKL_TARGET_BLOB_ALIGN LKL_BLOB_ALIGN\n')
    code = '#include <stdio.h>\n#include <stddef.h>\n' + target + '#include "lkl_core_abi.h"\n#include "lkl_kimports.h"\n#include "lkl_kabi.h"\n#include "lkl_keep.h"\nint main(void) {\n'
    for field in FIELDS:
        code += f'printf("{field} %zu %zu\\n", offsetof(struct lkl_blob_header,{field}), sizeof(((struct lkl_blob_header*)0)->{field}));\n'
    for const in CONSTANTS:
        code += f'printf("{const} %llu\\n", (unsigned long long){const});\n'
    code += 'printf("sizeof_imports %zu\\n", sizeof(struct lkl_kimports));\n'
    code += 'printf("sizeof_kabi %zu\\n", sizeof(struct lkl_kabi));\n'
    code += 'printf("keep_booted_offset %zu\\n", offsetof(struct lkl_keep,booted));\n'
    code += 'printf("keep_fini_step_offset %zu\\n", offsetof(struct lkl_keep,fini_step));\n'
    code += 'printf("header_size %zu\\n", sizeof(struct lkl_blob_header));\nreturn 0; }\n'
    with tempfile.TemporaryDirectory(prefix='lkl-layout-') as tmp:
        exe = str(Path(tmp) / 'layout')
        subprocess.run([cc or os.environ.get('CORE_CC', 'gcc'), *target_defines(), '-I' + str(include_dir), '-I' + str(ROOT / 'core/entry'), '-I' + str(include_dir.parent / 'target/ps5'), '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
        text = subprocess.check_output([exe], text=True)
    return {parts[0]: tuple(map(int, parts[1:])) for line in text.splitlines() if (parts := line.split())}
