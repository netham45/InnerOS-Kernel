"""Source text for tests that assert on C files.

Large C files are cut into `*.inc` pieces that the main file #includes in place
(one translation unit).  read_source() returns the file with every
`#include "x.inc"` replaced by the piece, i.e. exactly what the compiler sees.
"""
import re
from pathlib import Path

INCLUDE = re.compile(r'^#include "([^"]+\.inc)"\s*$', re.M)


def read_source(root, relative):
    path = Path(root) / relative

    def expand(path):
        text = path.read_text()
        return INCLUDE.sub(lambda m: expand(path.parent / m.group(1)), text)

    return expand(path)
