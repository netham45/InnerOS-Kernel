#!/usr/bin/env python3
"""ps5/pf/pfhb.py reads the heartbeat lines core/target/ps5/ps5_pf.c and common/ps5log/pf.c write, folds the core copy that arrives twice, and flags a
sampler that is stuck in tdfind."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5/pf'))
import pfhb  # noqa: E402

CORE = ('pf core hb w=123 o=%d k=%d pfm=f cs=3/820 ss=100/%d/%d/384/%d t=%d tsc=8472120075992420 sc=5/384/12/2 mw=1 sp=2754 pm=ffffd701324e8690>102969.3.5 '
        'bm=4>free th=25>R2 am=4>free ao=109 at=1d3e6415b5 gb=1>R0')
FE = 'pf fe hb w=123 o=%d k=%d src=1f g=%d/%d c=5/5 ag=%d kk=%d aw=1 tsc=8472120075992999'


def line(ms, text):
    return f'[{ms} ms] ps5wl-compositor: {text}\n'.encode()


stream = b''.join([
    line(490086, FE % (-1000, 0, 10, 10, 3, 3)),
    line(490086, CORE % (-1000, 0, 5, 384, 0, 0)),
    line(490087, FE % (0, 1, 12, 12, 4, 4)),
    line(490087, CORE % (0, 1, 3, 17, 2500, 101890)),
    line(490090, CORE % (0, 1, 3, 17, 2500, 101890)),     # the same core line again, via the 50 ms follower
    line(490090, FE % (3000, 2, 13, 12, 6, 4)),
    b'[490090 ms] ps5wl-compositor: pfb gpud w=123 n=1 abs AAAA\n',
])
with tempfile.NamedTemporaryFile(suffix='.log') as f:
    f.write(stream)
    f.flush()
    rows = pfhb.read(f.name)
    assert [(w, int(x['k'])) for _, w, x in rows] == [('fe', 0), ('core', 0), ('fe', 1), ('core', 1), ('fe', 2)], rows
    core = pfhb.describe('core', rows[3][2])
    # the gauge tail (P1): `gg=` between mw= and the lock words parses, folds and prints
    gg = 'gg=77/70/3/0/12/2/9/4'
    with_gauge = pfhb.fields((CORE % (0, 7, 3, 17, 2500, 101890)).replace(' mw=1 ', f' mw=1 {gg} '))
    assert with_gauge['gg'] == '77/70/3/0/12/2/9/4' and with_gauge['sp'] == '2754', with_gauge
    assert pfhb.parse_gauge(with_gauge['gg']) == dict(pt_free=77, pt_min=70, pt_refused=3, mm_shortage=0, gpu_ctx_live=12, gpu_fences_pending=2,
                                                      net_live=9, blk_workers=4)
    assert 'gauges: pt_free=77 pt_min=70 pt_refused=3 mm_shortage=0 gpu_ctx_live=12 gpu_fences_pending=2 net_live=9 blk_workers=4' in pfhb.describe('core', with_gauge)
    assert 'gauges:' not in core                                    # a core line without the tail (older core) still describes
    assert 'sampler=tdfind' in core and 'age=2500us' in core and 'sampler in tdfind for 2500 us' in core, core
    assert 'pm=ffffd701324e8690>102969.3.5' in core and 'th=25>R2' in core, core
    fe = pfhb.describe('fe', rows[4][2])
    assert 'in-kernel=2' in fe and 'g=13/12' in fe, fe
    out = subprocess.run([sys.executable, str(ROOT / 'ps5/pf/pfhb.py'), f.name, '--last', '3'], check=True, capture_output=True, text=True).stdout
    assert 'core last k=1' in out and 'fe   last k=2' in out, out
print('pfhb_text: passed')
