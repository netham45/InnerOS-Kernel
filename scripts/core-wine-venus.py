#!/usr/bin/env python3
"""Windows workloads on the real Venus GPU path (PCI virtio-gpu, S1): Unigine Heaven (D3D11 via DXVK) and a D3D12 program (vkd3d-proton) under STOCK Wine 11 (the WineHQ winehq-stable package), on stock Ubuntu 24.04, through the
bridge to ps5wl (the console's compositor, built natively on the FreeBSD VM and offering linux-dmabuf over host memory) on the stand-in Venus server (lavapipe behind it).

    core-wine-venus.py --slot N --tier 14 --blob BLOB [--output F]

No Mesa / Vulkan / DXVK / vkd3d / Wine environment variable and no configuration file is set in the guest: the Wine process sees the session's WAYLAND_DISPLAY (the bridge's ps5wl socket) and
nothing else; the DXVK / vkd3d-proton DLLs are the usual native overrides inside the Wine prefix.  Driver: fixtures/wineapps/wine-venus-guest.sh.
"""
import importlib.util
import json
import os
import re
import shlex
import sys
import tarfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
os.environ.setdefault('SESSION_ROOT_GB', '14')


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


kw = load('core_kwin6_for_wine', 'core-kwin6.py')
cs = kw.cs
cb, k5, common = cs.cb, cs.k5, cs.common
USER = cs.SESSION_USER
GUEST_SH = ROOT / 'fixtures/wineapps/wine-venus-guest.sh'
CLICK_C = ROOT / 'fixtures/wl/wl_click.c'
HEAVEN_SH = ROOT / 'fixtures/wineapps/heaven-wayland.sh'
APT = ('vulkan-tools mesa-vulkan-drivers libvulkan1 libgl1 libgl1-mesa-dri libglx-mesa0 libxkbcommon0 libxkbregistry0 libwayland-client0 libwayland-cursor0 libwayland-egl1 curl ca-certificates cabextract xvfb xauth x11-utils xdotool '
       'imagemagick tesseract-ocr zstd gcc gcc-mingw-w64-x86-64-posix gcc-mingw-w64-i686-posix mingw-w64-x86-64-dev mingw-w64-i686-dev libwayland-dev wayland-protocols wayland-utils dbus-user-session strace')
PINS = ('dxvk', 'vkd3d_proton')
HOLD = os.environ.get('WINEV_HOLD_FILE')
FLAVOR = os.environ.get('WINEV_FLAVOR', 'stock')              # dev: the Kron4ek vanilla WoW64 build (Wayland driver, no 32-bit loader), a dev aid until stock WineHQ starts
OUTER = os.environ.get('WINEV_OUTER', '1') != '0'          # 0: no ps5wl (the offscreen rows need no compositor; the build takes ~15 min)
SUITE_HOURS = float(os.environ.get('WINEV_SUITE_HOURS', '4'))          # per suite run
HEAVEN_RUNS = int(os.environ.get('WINEV_HEAVEN_RUNS', '3'))
SUITE_TESTS = 590                                           # decl_test() entries of vkd3d-proton v3.1 tests/d3d12_tests.h


def pins():
    lock = json.loads((ROOT / 'sources.lock.json').read_text())
    env = {}
    for key, prefix in (('dxvk', 'DXVK'), ('vkd3d_proton', 'VKD3D')):
        entry = lock[key]
        env.update({f'{prefix}_URL': entry['url'], f'{prefix}_SHA256': entry['sha256'], f'{prefix}_VERSION': entry['version']})
    return env


def parse_suite(tsv):
    """results.tsv rows (name, rc, seconds, 'executed failures skipped' | none) -> {name: dict(rc, seconds, executed, failures, skipped, bad)}; a test is bad on a non-zero rc, any failure or no summary line."""
    out = {}
    for line in tsv.splitlines():
        f = line.split('\t')
        if len(f) != 4 or not f[0].startswith('test_'):
            continue
        nums = f[3].split()
        ex, fa, sk = (int(x) for x in nums) if len(nums) == 3 else (0, 0, 0)
        out[f[0]] = dict(rc=int(f[1]), seconds=int(f[2]), executed=ex, failures=fa, skipped=sk, bad=f[1] != '0' or fa > 0 or len(nums) != 3)
    return out


def suite_summary(rows):
    return dict(tests=len(rows), bad=sum(r['bad'] for r in rows.values()), executed=sum(r['executed'] for r in rows.values()), failures=sum(r['failures'] for r in rows.values()),
                skipped=sum(r['skipped'] for r in rows.values()), seconds=sum(r['seconds'] for r in rows.values()))


def verdict(q, name, condition, details=None):
    return q.gate(name, lambda: q.check(name, condition, details))


def guest(q, step, command, limit=600, required=True):
    return q.gssh(step, f'OUTER={kw.OUTER_GUEST} sh /tmp/wine-venus-guest.sh {command}', limit, required=required)


def hold(minutes=240):
    end = time.monotonic() + 60 * minutes
    while HOLD and time.monotonic() < end and not os.path.exists(HOLD):
        time.sleep(10)


def setup_outer(q):
    """ps5wl (built natively on the FreeBSD VM when missing) as the outer compositor and its bridge endpoint."""
    have = q.mgmt('ps5wl-have', f'test -x {kw.PS5WL_FREEBSD} && echo yes || echo no').strip()
    if have != 'yes':
        kw.mgmt_put(q, 'ps5wl-stage', kw.ps5wl_source_tar(), 'rm -rf /tmp/ps5wl-src && mkdir -p /tmp/ps5wl-src && tar -x -C /tmp/ps5wl-src')
        out = q.mgmt('ps5wl-build', 'cd /tmp/ps5wl-src && sh build.sh /tmp/ps5wl-src > /tmp/ps5wl-build.log 2>&1; echo rc=$?; tail -3 /tmp/ps5wl-build.log', 3000)
        q.check('wine-ps5wl-built', 'rc=0' in out and 'PS5WL_BUILT' in out, out[-800:])
    q.mgmt('ps5wl-start', f'kill $(cat /tmp/ps5wl.pid 2>/dev/null) 2>/dev/null; rm -f {cb.SERVER_DIR}/{kw.OUTER_NAME}; cd /opt/ps5wl && (XDG_RUNTIME_DIR={cb.SERVER_DIR} WLR_RENDERER=pixman XKB_CONFIG_ROOT=/usr/local/share/X11/xkb '
                          f'nohup {kw.PS5WL_FREEBSD} -b headless -d {kw.OUTER_NAME} > /tmp/ps5wl.log 2>&1 </dev/null & echo $! > /tmp/ps5wl.pid); sleep 3; test -S {cb.SERVER_DIR}/{kw.OUTER_NAME}')
    add = q.bridge('add-outer', 'add', '--dir', cb.SERVER_DIR, '--name', kw.OUTER_NAME, '--guest', kw.OUTER_GUEST, '--mode', '0666', '--max-conn', '16')
    q.check('wine-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)


def gate(q):
    q.wait_ssh()
    q.grow_root()
    base_bridge = q.bridge('baseline-bridge', 'stats')
    base_gpu = kw.stats_gpu(q, 'baseline-gpu')
    q.native_server_dir_setup()
    if OUTER:
        setup_outer(q)

    q.gssh('pkg-update', 'sudo -n apt-get -o APT::Update::Error-Mode=any update', 900)
    q.gssh('pkg-install', f'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y {APT}', 3600)
    q.gssh('render-group', f'sudo -n usermod -aG render,video {USER}', 60, required=False)
    q.gscp_text('wine-guest-script', GUEST_SH.read_text(), '/tmp/wine-venus-guest.sh')
    q.gscp_text('wine-click-src', CLICK_C.read_text(), '/tmp/wl_click.c')
    q.gscp_text('wine-capture-src', kw.CAPTURE_C.read_text(), '/tmp/wlc-src.c')
    protos = tarfile.open(kw.PS5WAYLAND / '.cache/deps/wlroots-0.20.2.tar.gz')
    for xml in (kw.WLR_XML, 'wlr-virtual-pointer-unstable-v1.xml'):
        q.gscp_text('wine-proto-' + xml[:12], protos.extractfile('wlroots-0.20.2/protocol/' + xml).read().decode(), '/tmp/' + xml)
    out = q.gssh('wine-tools-build', 'sh /tmp/wine-venus-guest.sh tools', 300, required=False)
    q.check('wine-tools-built', 'tools-built' in out, out[-400:])
    pin = pins()
    out = q.gssh('wine-install', ' '.join(f'{k}={shlex.quote(v)}' for k, v in pin.items()) + f' WINE_FLAVOR={FLAVOR} sh /tmp/wine-venus-guest.sh install', 3000, required=False)
    q.check('wine-installed', 'wine-installed' in out, out[-600:])
    out = q.gssh('vulkaninfo', 'vulkaninfo --summary 2>&1 | grep -E "deviceName|deviceType|driverName|apiVersion" | head -12', 120, required=False)
    q.emit(dict(kind='diagnostic', step='vulkaninfo-stock', output=out))
    q.check('wine-venus-device-listed', 'Venus' in out and 'INTEGRATED_GPU' in out, out)
    if FLAVOR == 'dev':
        hold(480)
        return
    # --- stock WineHQ 11.0 starts (its 32-bit preloader/ld.so need two TLS slots, docs/IA32_COMPAT.md) and runs a 32-bit Windows installer ---
    out = guest(q, 'wine-stock-version', 'stock-check', 600, required=False)
    verdict(q, 'wine-stock-starts', 'wine-11.0' in out and 'TLS block' not in out, out[-800:])
    q.gscp_text('wine-d3d11-src', (ROOT / 'fixtures/wineapps/d3d11_test.c').read_text(), '/tmp/d3d11_test.c')
    out = guest(q, 'wine-d3d11-matrix', 'd3d11-matrix', 1500, required=False)
    verdict(q, 'wine-i386-icd-present', re.search(r'I386-ICD-LIBS: [1-9]', out) is not None, out[-600:])
    verdict(q, 'd3d11-64-venus', re.search(r'D3D11-64 rc=0 D3D11_RESULT PASS .*adapter=Virtio-GPU_Venus', out) is not None, out[-900:])
    verdict(q, 'd3d11-32-venus-i386-icd', re.search(r'D3D11-32 rc=0 D3D11_RESULT PASS .*adapter=Virtio-GPU_Venus', out) is not None and 'RENDERNODE-FAILS: 0 ' in out, out[-1200:])
    q.emit(dict(kind='diagnostic', step='d3d11-matrix-output', output=out[-3000:]))
    out = guest(q, 'wine-32bit-installer', 'heaven-install-xvfb', 1800, required=False)
    verdict(q, 'wine-32bit-pe-runs', 'heaven-installed' in out, out[-800:])
    if OUTER and os.environ.get('WINEV_HEAVEN', '1') == '1':
        # --- Heaven 4.0 (32-bit) through stock WineHQ on the Wayland driver, presented on ps5wl, Venus vs the lavapipe control ---
        q.gscp_text('wine-heaven-wl-script', HEAVEN_SH.read_text(), '/tmp/heaven-wayland.sh')
        before = q.bridge('heaven-bridge-before', 'stats')
        gpu0 = kw.stats_gpu(q, 'heaven-gpu-before')
        heaven = {}
        for name, env in (('venus', ''), ('lavapipe', 'CONTROL=lavapipe ')):
            out = q.gssh(f'heaven-{name}', f'OUTER={kw.OUTER_GUEST} {env}RUNS={HEAVEN_RUNS} bash /tmp/heaven-wayland.sh {HEAVEN_RUNS} direct3d11 2>&1 | grep -aE "HEAVEN_|exited|crashed"', 3 * 3600, required=False)
            heaven[name] = [dict(kv.split('=', 1) for kv in m.split() if '=' in kv) for m in re.findall(r'HEAVEN_RESULT direct3d11 (run=\S+ fps=\S+ .*)', out)]
            q.emit(dict(kind='diagnostic', step=f'heaven-{name}-output', output=out[-3000:]))
            verdict(q, f'heaven-d3d11-{name}', len(heaven[name]) == HEAVEN_RUNS and 'FAIL' not in out, out[-1200:])
            if name == 'venus':
                after = q.bridge('heaven-bridge-after', 'stats')
                gpu1 = kw.stats_gpu(q, 'heaven-gpu-after')
                verdict(q, 'heaven-bridge-venus-traffic', after.get('dmabuf_rights_out', 0) > before.get('dmabuf_rights_out', 0) and after.get('pool_refused', 0) == before.get('pool_refused', 0)
                        and after.get('rights_rejected', 0) == before.get('rights_rejected', 0) and gpu1.get('submits', 0) > gpu0.get('submits', 0) and gpu1.get('import_errors', 0) == gpu0.get('import_errors', 0),
                        dict(bridge_before=before, bridge_after=after, gpu_before=gpu0, gpu_after=gpu1))
        def mean_score(rows):
            vals = [int(r['score']) for r in rows if r.get('score', '').isdigit()]
            return sum(vals) / len(vals) if vals else None
        q.emit(dict(kind='diagnostic', step='heaven-table', venus=heaven['venus'], lavapipe=heaven['lavapipe'], venus_mean_score=mean_score(heaven['venus']), lavapipe_mean_score=mean_score(heaven['lavapipe'])))
    if os.environ.get('WINEV_SUITE', '0') != '1':
        hold(480)
        guest(q, 'wine-down', 'down', 60, required=False)
        return
    # --- vkd3d-proton's own d3d12 test suite, one wine process per test function, on the stock adapter choice (Venus) and, as the control, on lavapipe directly ---
    out = q.gssh('vkd3d-build', ' '.join(f'{k}={shlex.quote(v)}' for k, v in pin.items()) + ' sh /tmp/wine-venus-guest.sh vkd3d-build', 3600, required=False)
    verdict(q, 'vkd3d-tests-built', 'vkd3d-tests-built' in out, out[-600:])
    out = guest(q, 'vkd3d-prefix', 'vkd3d-prefix', 300, required=False)
    verdict(q, 'vkd3d-prefix-ready', 'vkd3d-prefix-ready' in out, out[-400:])
    mem0 = q.mgmt('freebsd-memory-before', 'vmstat -s | grep -E "pages (free|wired|active|inactive)"; swapinfo -k | tail -1', 60)
    rows = {}
    for name, extra in (('venus', ''), ('lavapipe', ' lavapipe')):
        q.gssh(f'vkd3d-suite-start-{name}', f'rm -rf /tmp/vk3suite-{name}; nohup sh /tmp/wine-venus-guest.sh vkd3d-suite /tmp/vk3suite-{name}{extra} > /tmp/vk3suite-{name}.log 2>&1 < /dev/null & echo started', 60)
        deadline = time.monotonic() + 3600 * SUITE_HOURS
        done = ''
        while time.monotonic() < deadline:
            time.sleep(600)
            done = q.gssh(f'vkd3d-suite-poll-{name}', f'wc -l < /tmp/vk3suite-{name}/results.tsv; cat /tmp/vk3suite-{name}.log', 60, required=False)
            if 'vkd3d-suite-done' in done:
                break
        tsv = q.gssh(f'vkd3d-suite-results-{name}', f'cat /tmp/vk3suite-{name}/results.tsv', 120, required=False)
        rows[name] = parse_suite(tsv)
        bad_names = sorted(t for t, r in rows[name].items() if r['bad'])
        blob = q.gssh(f'vkd3d-suite-outputs-{name}', f'cd /tmp/vk3suite-{name} && tar czf - results.tsv {" ".join(n + ".out" for n in bad_names)} 2>/dev/null | base64 -w0', 300, required=False)
        try:
            import base64
            out_dir = ROOT / 'artifacts/wine-venus/vkd3d-suite'
            out_dir.mkdir(parents=True, exist_ok=True)
            (out_dir / f'{name}-failing.tgz').write_bytes(base64.b64decode(blob.strip()))
        except Exception as exc:     # a receipt, never a gate condition
            q.emit(dict(kind='diagnostic', step=f'vkd3d-suite-outputs-{name}-failed', error=str(exc)))
        q.emit(dict(kind='diagnostic', step=f'vkd3d-suite-{name}', summary=suite_summary(rows[name]), failing=sorted(t for t, r in rows[name].items() if r['bad'])))
        verdict(q, f'vkd3d-suite-complete-{name}', len(rows[name]) == SUITE_TESTS and 'vkd3d-suite-done' in done, dict(tests=len(rows[name]), done=done[-200:]))
    bad_v = {t for t, r in rows['venus'].items() if r['bad']}
    bad_l = {t for t, r in rows['lavapipe'].items() if r['bad']}
    verdict(q, 'vkd3d-venus-matches-lavapipe', not (bad_v - bad_l), dict(only_venus=sorted(bad_v - bad_l), only_lavapipe=sorted(bad_l - bad_v), both=len(bad_v & bad_l)))
    q.mgmt('freebsd-memory-after', 'vmstat -s | grep -E "pages (free|wired|active|inactive)"; swapinfo -k | tail -1; dmesg | grep -ci "failed to reclaim"', 60)
    q.emit(dict(kind='diagnostic', step='freebsd-memory', before=mem0))
    hold()
    guest(q, 'wine-down', 'down', 60, required=False)


def main():
    gate_args = sys.argv[1:]
    slot = k5.slot_of(gate_args)

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    default('--output', cb.ROOT / 'artifacts/core-wine-venus.jsonl')
    default('--ram-mib', os.environ.get('WINEV_RAM_MIB', 2048))       # the FreeBSD VM has 4 GiB: the Venus server's memory for the test suite needs the rest (3072 here ran the VM out of memory: virgl_render_server killed, core dead)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = cs.SessionGate('bridge')
    q.planned = ['session-root-grown'] + (['wine-endpoint-added'] if OUTER else []) + ['wine-tools-built', 'wine-installed', 'wine-venus-device-listed', 'wine-stock-starts', 'wine-32bit-pe-runs', 'wine-i386-icd-present', 'd3d11-64-venus', 'd3d11-32-venus-i386-icd', 'vkd3d-tests-built', 'vkd3d-prefix-ready', 'vkd3d-suite-complete-venus', 'vkd3d-suite-complete-lavapipe',
                 'vkd3d-venus-matches-lavapipe']
    if OUTER:
        q.planned = q.planned[:-5] + ['heaven-d3d11-venus', 'heaven-bridge-venus-traffic', 'heaven-d3d11-lavapipe'] + q.planned[-5:]
    q.up_args = k5.up_args_for(slot)
    if os.environ.get('WINEV_MEM_MIB'):                  # the test VM's RAM (HostOps: kvm-kmod.py up --mem-mib, default 4096): Superposition needs 8 GiB
        q.up_args = tuple(q.up_args) + ('--mem-mib', os.environ['WINEV_MEM_MIB'])
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 900)))
    return q.execute(gate)


if __name__ == '__main__':
    sys.exit(main())
