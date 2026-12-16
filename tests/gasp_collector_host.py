#!/usr/bin/env python3
"""ps5/gasp_collector.py and the gasp mode of ps5/pf/pfhb.py, against a fake console on loopback.

The fake console does what ps5_wayland common/ps5log/gasp.c does: it stays silent until it receives `gasp-hello`, then sends datagrams to the sender.
Covered: the collector says hello repeatedly (so a restarted console re-learns the PC), every datagram lands in the file as `<receive time> <text>`, the
status callback reports receiving / connected-idle, and pfhb --gasp names the source that stopped first, prints vitals rates and lists the counters that went flat.
"""
from pathlib import Path
import io
import socket
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
sys.path.insert(0, str(ROOT / 'ps5/pf'))
import gasp_collector  # noqa: E402
import pfhb  # noqa: E402


def vit(k, up_ms, c):
    return (f"pf core vit k={k} tsc={up_ms * 1596300} dt=50000 blk=r{c['r']}/{c['r'] * 64},w{c['w']}/{c['w'] * 64},f{c['f']},e0,x0,t4 net=tx{c['n']},l5 "
            f"vec=s{c['s']},f{c['flt']},x0,se0,sk0,tk0,de0 mm=a3,rw{c['rw']},ro0,u{c['u']},p0,e0,sh0 pt=f20000,m19000,r0 "
            f"gpu=q{c['q']},e0,c9,d4,l5,io0,fs{c['q']},fd{c['q']},fp0,b0,sf{c['sf']} snd=tx{c['snd']},e0")


class Console(threading.Thread):
    """Waits for a hello, then sends `script(peer, sock)` datagrams."""

    def __init__(self, script):
        super().__init__(daemon=True)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(('127.0.0.1', 0))
        self.sock.settimeout(0.1)
        self.port = self.sock.getsockname()[1]
        self.hellos = 0
        self.script = script
        self.started = False
        self.done = threading.Event()

    def run(self):
        while not self.done.is_set():
            try:
                data, peer = self.sock.recvfrom(64)
            except socket.timeout:
                continue
            if data == b'gasp-hello':
                self.hellos += 1
                if not self.started:
                    self.started = True
                    threading.Thread(target=self.script, args=(peer, self.sock), daemon=True).start()


def script(peer, sock):
    """3 s of console life at 50 ms vitals, then a death: from 2.0 s the gpu and sound counters stop, 2.5 s all of the core stops, the frontend lives on 150 ms more."""
    k = 0
    up = 1000000
    c = dict(r=0, w=0, f=0, n=0, s=0, flt=0, rw=0, u=0, q=0, sf=0, snd=0)
    for step in range(60):
        t = step * 0.05
        up_ms = up + int(t * 1000)
        alive_core = t < 2.5
        if 2.45 <= t < 2.5:
            sock.sendto(f'gasp src=core k={k} up={up_ms} pf core crash n=1 state=2 panicstr=0 owner=0 tsc=1 text=ffffffff90000000 lbr=0>0\n'.encode(), peer)
            k += 1
        if alive_core:
            c['r'] += 40
            c['w'] += 2
            c['s'] += 900
            c['flt'] += 150
            c['rw'] += 30
            c['u'] += 20
            c['n'] += 3
            if t < 2.0:
                c['q'] += 25
                c['sf'] += 3
                c['snd'] += 5
            sock.sendto(f'gasp src=core k={k} up={up_ms} {vit(step, up_ms, c)}\n'.encode(), peer)
            k += 1
            sock.sendto((f'gasp src=core k={k} up={up_ms} pf core hb w=9 o=-{(60 - step) * 50000} k={step} pfm=f cs=7/10 ss=3/5/384/384/0 t=0 tsc=1 '
                         f'bm=4>free th=1>R0 am=4>free ao=3068 gb=1>R0\n').encode(), peer)
            k += 1
        if step % 2 == 0 and t < 2.65:
            sock.sendto(f'gasp src=fe k={k} up={up_ms} w=9 g=5/5 c=7/7 ag=3 kk=3 aw=0 src=1f lost=0 gasp=1/0/1 tsc=2\n'.encode(), peer)
            k += 1
        if step % 20 == 0 and t < 2.5:
            sock.sendto(f'gasp src=hw k={k} up={up_ms} cpu_c=62 soc_c=71 core_mhz=d98d98d98d98,0 gfx_mhz=2230 rc=0\n'.encode(), peer)
            k += 1
        time.sleep(0.05)


with tempfile.TemporaryDirectory() as tmp:
    out = Path(tmp) / 'gasp.log'
    console = Console(script)
    console.start()
    stop = threading.Event()
    states = []
    collector = gasp_collector.GaspCollector('127.0.0.1', out, console.port, hello_interval=0.3, stop=stop, report_interval=0.5,
                                             record=lambda **f: states.append(f))
    worker = threading.Thread(target=collector.run, daemon=True)
    worker.start()
    time.sleep(3.6)
    stop.set()
    worker.join(2)
    console.done.set()
    assert console.hellos >= 5, f'the collector must keep saying hello: {console.hellos}'
    lines = out.read_text().splitlines()
    assert collector.datagrams == len(lines) and len(lines) > 100, (collector.datagrams, len(lines))
    first = lines[0].split(' ', 1)
    assert abs(float(first[0]) - time.time()) < 30 and first[1].startswith('gasp src='), lines[0]
    assert any(s.get('state') == 'receiving' for s in states), states
    assert any(s.get('state') == 'connected-idle' for s in states), states

    rows = pfhb.read_gasp(out)
    assert len(rows) == len(lines)
    assert {r['src'] for r in rows} == {'core', 'fe', 'hw'}
    buf = io.StringIO()
    assert pfhb.gasp_report(rows, 6, buf) == 0
    text = buf.getvalue()
    # the frontend outlived the core by ~150 ms and the report says so
    core_line = next(l for l in text.splitlines() if l.startswith('core '))
    fe_line = next(l for l in text.splitlines() if l.startswith('fe '))
    core_off = float(core_line.split(' at ')[1].split(' ms')[0])
    fe_off = float(fe_line.split(' at ')[1].split(' ms')[0])
    assert -3000 < core_off < -100 and abs(fe_off) < 1e-6, (core_line, fe_line)
    assert '0 missing' in text, text
    assert 'CRASH: 1 `pf core crash` datagrams' in text and 'n=1 state=2 panicstr=0' in text, text
    # counters that were moving and went flat, in the order they stopped
    stopped = text[text.index('counters that stopped'):]
    for label in ('gpu requests', 'gpu fences done', 'scanout frames', 'sound buffers'):
        assert label in stopped, (label, stopped)
    assert 'disk reads' not in stopped and 'guest syscalls' not in stopped, stopped   # the core's vitals ended while these were still moving: not a stall
    assert 'last hw: cpu_c=62' in text, text
    # the file spans sessions: a compositor start restarts k, and the default report is the last one that ENDED
    later = rows + [dict(t=rows[-1]['t'] + 90.0, src='core', k=0, up=7000, text='pf core hb w=1 o=-1 k=0 pfm=f cs=1/1 ss=0/0/0/0/0 t=0 tsc=1'),
                    dict(t=rows[-1]['t'] + 90.1, src='fe', k=1, up=7100, text='w=1 g=0/0 c=0/0 ag=0 kk=0 aw=0 src=1f lost=0 gasp=0/0/1 tsc=2')]
    assert len(pfhb.segments(later)) == 2 and len(pfhb.segments(rows)) == 1
    two = io.StringIO()
    assert pfhb.gasp_report(later, 3, two) == 0
    assert '2 sessions in the file; reporting #0' in two.getvalue() and 'CRASH: 1' in two.getvalue(), two.getvalue()[:300]
    newest = io.StringIO()
    assert pfhb.gasp_report(later, 3, newest, segment=-1) == 0 and 'reporting #1' in newest.getvalue()
    # the window-less hb line of pf=gasp (no coordinator): the readers that key on k/w/o accept it and describe() does not need the coordinator fields
    nowin = 'pf core hb w=0 o=0 k=12 pfm=10 nowin=1 tsc=99 gg=77/70/0/0/3/1/2/4 am=4>free th=1>R0 ao=3068'
    nf = pfhb.fields(nowin)
    assert nf['k'] == '12' and nf['w'] == '0' and nf['o'] == '0' and 'cs' not in nf
    shown = pfhb.describe('core', nf)
    assert shown.startswith('core nowin k=     12 pfm=10') and 'am=4>free' in shown and 'pt_free=77' in shown, shown
    # a vitals line round-trips
    v = pfhb.parse_vit(rows[0]['text'])
    assert v and v['blk']['r'] == 40 and v['pt'] == {'f': 20000, 'm': 19000, 'r': 0}, v
print('gasp_collector_host: passed')
