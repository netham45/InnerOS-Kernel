#!/usr/bin/env python3
"""The PS5 RADV's own code for freed buffers, taken out of the patched Mesa tree for the test bed's layer (tb_pool_layer.c).

    radv_retire.py MESA_SOURCE OUTPUT

When a buffer is freed, RADV keeps it until the GPU has passed everything submitted before, then gives it back and tells gpud (Mesa patches
0060 and 0199). lavapipe does neither. The layer compiles these functions unchanged, so the test bed follows the driver of the tree it tests;
a function that is gone or renamed stops the build."""
import re
import sys
from pathlib import Path

SOURCE = 'src/amd/vulkan/winsys/ps5/radv_ps5_winsys.c'
LIMITS = ('RADV_PS5_DEFERRED_MAX', 'RADV_PS5_DEFERRED_MAX_BYTES')
FUNCTIONS = ('radv_ps5_queue_reap_bos', 'radv_ps5_queue_defer_bo', 'ps5wl_radv_reap_retired')


def main():
    text = (Path(sys.argv[1]) / SOURCE).read_text()
    out = [f'/* From {SOURCE} by radv_retire.py; not edited. */']
    for name in LIMITS:
        found = re.findall(rf'^#define {name} .*$', text, re.M)
        if len(found) != 1:
            sys.exit(f'{SOURCE}: {name} is defined {len(found)} times')
        out.append(found[0])
    for name in FUNCTIONS:
        # the return type's line, the name at the start of the next, up to the brace that closes it at the start of a line
        found = re.findall(rf'^[^\n;{{}}]+\n{name}\([^;{{]*\)\n\{{\n.*?^\}}\n', text, re.M | re.S)
        if len(found) != 1:
            sys.exit(f'{SOURCE}: {name} is defined {len(found)} times')
        out.append(found[0])
    Path(sys.argv[2]).write_text('\n'.join(out))


if __name__ == '__main__':
    main()
