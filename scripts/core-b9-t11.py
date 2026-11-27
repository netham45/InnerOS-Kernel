#!/usr/bin/env python3
"""core-b9-t11.py: the B9 gate (scripts/core-b9.py, incl. B9_ROUTE=kms = route K) on the FreeBSD 11.x tiers, where the pkg repositories of FreeBSD:11 are gone (no sway, grim, pulseaudio,
virglrenderer / mesa) and the gate's FreeBSD-side services cannot be installed.  It loads core-b9.py unchanged and swaps those services for what ships in this tree:

  * the OUTER compositor + screenshot tool: fixtures/outer_wl.c, built with the tier's own cc and installed as /usr/local/bin/sway (what start_sway runs) and /usr/local/bin/grim
    (`grim -t ppm FILE`); it speaks exactly what the core's Wayland presenter (`--gpu-display`) needs and keeps the newest presented frame as the "screen";
  * PulseAudio: fixtures/pa_peer.c (the minimal native-protocol server the K/B6 gates already use on 11.x) with --record; the gate's `parec -d lkl.monitor` capture becomes
    "the PCM the peer recorded" (pa_capture_start / pa_capture_stop below);
  * Venus: there is NO server on these tiers (no vulkan-loader, mesa/lavapipe, LLVM, virglrenderer: nothing builds on 11.x without the package repositories); the GPU device
    boots without a vtest server (2D scanout only, as docs/KERNEL_LKL_SCANOUT.md describes) and the Vulkan rows (b9-vulkan-venus, b9-vkcube-*, b9-load-vkcube) record that.

Usage = core-b9.py's, with --tier 11 or 11.0:  B9_DISTRO=debian13 B9_ROUTE=kms python3 scripts/core-b9-t11.py desktop --slot 4 --tier 11 --blob build/core-test/lkl-core.bin
"""
import importlib.util
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent

# Arch's only Vulkan ICD without Venus is lavapipe (`vulkan-swrast`); the 14.4 gate gets its ICD from the Venus driver package.  Debian / Fedora ship lavapipe in mesa-vulkan-drivers already.
if os.environ.get('B9_DISTRO') == 'arch':
    os.environ.setdefault('B9_APT_EXTRA', 'vulkan-swrast')

spec = importlib.util.spec_from_file_location('core_b9_for_t11', HERE / 'core-b9.py')
b9 = importlib.util.module_from_spec(spec)
sys.modules['core_b9_for_t11'] = b9
spec.loader.exec_module(b9)
snd, cb, common = b9.snd, b9.cb, b9.common

b9.HOST_SOURCES = tuple(b9.HOST_SOURCES) + ('fixtures/outer_wl.c',)

INSTALL_OUTER = (f'cd {common.GUEST}/fixtures && mkdir -p /usr/local/bin && cc -O2 -Wall -o /usr/local/bin/sway outer_wl.c && rm -f /usr/local/bin/grim && ln /usr/local/bin/sway /usr/local/bin/grim '
                 f'&& ls -l /usr/local/bin/sway /usr/local/bin/grim')
START_PEER = (f'pkill -9 -x pa_peer; rm -f {snd.SOCK_PATH}; rm -rf {snd.REC_DIR}; mkdir -p {snd.REC_DIR}; '
              f'nohup {snd.PEER} --listen {snd.SOCK_PATH} --log {snd.PEER_LOG} --record {snd.REC_DIR} </dev/null >{snd.PEER_OUT} 2>&1 & echo $! > {snd.PEER_PID}; '
              f'i=0; while [ ! -S {snd.SOCK_PATH} ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done; test -S {snd.SOCK_PATH} && chmod 777 {snd.SOCK_PATH}')
SKIP_VENUS = 'echo "no Venus server on FreeBSD 11.x (no packages for vulkan-loader / mesa / virglrenderer; the GPU device boots 2D-only)"'

REPLACE = {
    'install-sway-grim-wtype': INSTALL_OUTER,
    'install-sway-grim': INSTALL_OUTER,
    'b9-wtype-version': 'echo "wtype: not used on route K (typing goes through lklctl input)"',
    'install-pulseaudio': 'true',
    'build-venus-server': SKIP_VENUS,
    'venus-server-start': SKIP_VENUS,
    'pulseaudio-start': START_PEER,
}


def rewrite(original):
    def wrapper(self, step, command, *args, **kwargs):
        return original(self, step, REPLACE.get(step, command), *args, **kwargs)
    return wrapper


b9.B9Gate.run = rewrite(b9.B9Gate.run)
b9.B9Gate.mgmt = rewrite(b9.B9Gate.mgmt)


def pa_capture_start(name, seconds_hint=0):
    """The peer records every stream to REC_DIR/pcm-N.raw: a capture is the PCM recorded since this call."""
    return f'rm -f {snd.REC_DIR}/pcm-*.raw /tmp/{name}.raw; : > /tmp/{name}.raw; kill -0 $(cat {snd.PEER_PID})'


def pa_capture_stop(name):
    return (f'sleep 1.0; ls {snd.REC_DIR}/pcm-*.raw >/dev/null 2>&1 && cat $(ls {snd.REC_DIR}/pcm-*.raw | sort -V) > /tmp/{name}.raw; ls -l /tmp/{name}.raw; sha256 -q /tmp/{name}.raw')


_capture = b9.capture


def capture(q, step, *args, **kwargs):
    """A screenshot that fails leaves the outer compositor's log in the record (the gate itself would only say the step failed)."""
    try:
        return _capture(q, step, *args, **kwargs)
    except Exception:
        q.run('outer-wl-diag-' + step, 'tail -40 /tmp/sway.log; ps -ax | grep "[s]way"; ls -l /var/run/lkl-desktop', required=False)
        raise


b9.capture = capture
snd.pa_capture_start = pa_capture_start
snd.pa_capture_stop = pa_capture_stop

if __name__ == '__main__':
    sys.exit(b9.main())
