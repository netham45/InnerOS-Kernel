#!/usr/bin/env python3
"""S1 acceptance (plan 3.11, B15/B17 rows): dma-buf over SHM through Venus, across two Linux processes (= two contexts), on the FreeBSD stand-in server.

    core-dmabuf.py [harness options: --slot N --tier 14 --blob ... --output ...]

Same recipe as core-venus-ubuntu.py (stock Ubuntu PID 1 under the core, virtio-gpu in the core, the FreeBSD stand-in server = virglrenderer 1.2.0 + the gpud vkr patches
0001/0002/0007 + the test-only vtest parity patch 0008).  Rows:
  dmabuf-advertised      the Venus device lists VK_KHR_external_memory_fd + VK_EXT_external_memory_dma_buf + VK_EXT_image_drm_format_modifier (LINEAR only) and answers the external buffer/image property queries
  dmabuf-xproc           fixtures/vk_dmabuf_xproc.c: exporter process -> importer process (a second context): bytes seen both ways, GPU copies of two modifier (LINEAR) images, explicit-layout import
  dmabuf-outlive         the same with the exporter destroyed first: the pages live on in the importer
  dmabuf-import-counters the core imported the three objects (imports >= 3, no import errors), and after both runs nothing is live (imports, blobs, contexts, fences)
  dmabuf-kill-switch     PS5WL_VKR_NO_DMABUF=1 on the server: the Venus device does NOT advertise dma-buf (behaviour before S1), and nothing crashes
"""
import importlib.util
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


vu = load('core_venus_ubuntu_for_dmabuf', 'core-venus-ubuntu.py')
wu, k5, cb, common = vu.wu, vu.k5, vu.cb, vu.common
FIXTURE = Path(__file__).resolve().parents[1] / 'fixtures/vk_dmabuf_xproc.c'
GBM_FIXTURE = Path(__file__).resolve().parents[1] / 'fixtures/gbm_dmabuf_xproc.c'
GAMESCOPE_TGZ = Path(__file__).resolve().parents[1] / 'artifacts/gamescope/gamescope-0be04e4e.tgz'
B17_ROWS = ['dmabuf-gbm-xproc', 'dmabuf-gamescope']    # B17: set DMABUF_B17=1 (they install more packages: libgbm/EGL development files, gamescope)


_original_server_start_command = vu.server_start_command


def server_start_command(no_dmabuf=False):
    command = _original_server_start_command()   # one process holds every client: ids and resources are shared (a forked client cannot see another's resource)
    if no_dmabuf:
        command = command.replace('LD_LIBRARY_PATH=', 'PS5WL_VKR_NO_DMABUF=1 LD_LIBRARY_PATH=', 1)
    return command


vu.server_start_command = server_start_command   # the boot step of VenusUbuntu starts the server through this module-level name


def last_json(out):
    import json
    for line in reversed(out.strip().splitlines()):
        line = line.strip()
        if line.startswith('{'):
            try:
                return json.loads(line)
            except ValueError:
                continue
    return {}


def dmabuf_gate(q):
    import base64
    q.wait_ssh()
    q.gssh('install-vulkan', 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get update -qq; '
           'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y mesa-vulkan-drivers vulkan-tools libvulkan1 libvulkan-dev gcc', 1800)
    q.gssh('render-group', 'sudo -n usermod -aG render,video ubuntu', 60)
    src = base64.b64encode(FIXTURE.read_bytes()).decode()
    q.gssh('build-fixture', f'cd /tmp && echo {src} | base64 -d > vk_dmabuf_xproc.c && gcc -O2 -Wall vk_dmabuf_xproc.c -o vk_dmabuf_xproc -lvulkan && ls -l vk_dmabuf_xproc', 300)

    run = f'{vu.VK_ENV} timeout 300 /tmp/vk_dmabuf_xproc'
    out = q.gssh('xproc', f'{run} 2>&1 | tail -30; echo rc=${{PIPESTATUS[0]}}', 400, required=False)
    if 'rc=0' not in out:     # diagnostics first: a failed check ends the run
        q.mgmt('diag-xproc-server', 'tail -60 /tmp/virgl_test_server.log; pgrep -l virgl; vmstat -m | grep -i "lkl " | head -3')
        q.run('diag-xproc-gpu-stats', f"{common.GUEST}/tools/lklctl/lklctl gpu stats | tr ',' '\\n' | grep -E 'import|resp_|ctx_|blobs_|connects'", 60, required=False)
        q.gssh('diag-xproc-dmesg', 'sudo -n dmesg | tail -40', 60, required=False)
    q.check('dmabuf-advertised', '"check":"extensions_advertised","ok":true' in out and '"check":"external_buffer_properties","ok":true' in out and '"check":"modifier_list","ok":true' in out
            and '"check":"external_image_properties","ok":true' in out, out[-1500:])
    final = last_json(out)
    q.check('dmabuf-xproc', final.get('ok') is True and 'rc=0' in out and '"check":"child_gpu_copy_image0","ok":true' in out
            and '"check":"child_gpu_copy_image1","ok":true' in out and '"check":"exporter_sees_importers_writes","ok":true' in out, out[-2500:])
    out2 = q.gssh('xproc-outlive', f'{run} --outlive 2>&1 | tail -30; echo rc=${{PIPESTATUS[0]}}', 400, required=False)
    q.check('dmabuf-outlive', last_json(out2).get('ok') is True and 'rc=0' in out2 and '"check":"child_data_after_exporter_gone","ok":true' in out2, out2[-2500:])
    row = vu.stats_row(q, 'dmabuf-stats')
    q.check('dmabuf-import-counters', row.get('imports', 0) >= 6 and row.get('import_errors', 1) == 0 and row.get('imports_live', 1) == 0 and row.get('ctx_live', 1) == 0
            and row.get('blobs_live', 1) == 0 and row.get('blobs_mapped_live', 1) == 0 and row.get('fences_pending', 1) == 0 and row.get('ctx_lost', 1) == 0, row)

    q.mgmt('server-restart-no-dmabuf', server_start_command(no_dmabuf=True))
    out3 = q.gssh('xproc-kill-switch', f'{run} 2>&1 | tail -12; echo rc=${{PIPESTATUS[0]}}', 300, required=False)
    q.check('dmabuf-kill-switch', '"check":"extensions_advertised","ok":true,"dma_buf":0' in out3 and 'Segmentation' not in out3 and 'rc=1' in out3, out3[-1200:])
    q.mgmt('server-restart-default', server_start_command())
    send_rows(q, run)
    if wu.os.environ.get('DMABUF_B17') == '1':
        b17_rows(q)


def put_file(q, step, local, remote_command):
    """Stream a local file into a command in the guest (ssh stdin): True when the command succeeded."""
    import subprocess
    key = k5.ssh_key()
    command = ['ssh', '-T', '-J', q.args.host, '-p', str(q.extra['ssh_port']), '-i', str(key), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no',
               '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ConnectTimeout=20', wu.GUEST_USER + '@127.0.0.1', remote_command]
    with open(local, 'rb') as handle:
        result = subprocess.run(command, stdin=handle, capture_output=True, text=True, timeout=600)
    q.emit(dict(kind='command', step=step, command=['put', str(local), remote_command], exit_status=result.returncode, timed_out=False, stdout=result.stdout[-1000:], stderr=result.stderr[-500:]))
    return result.returncode == 0


def b17_rows(q):
    import base64
    q.gssh('install-gbm', 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y libgbm-dev libegl-dev libgles-dev libdrm-dev', 900)
    src = base64.b64encode(GBM_FIXTURE.read_bytes()).decode()
    q.gssh('build-gbm-fixture', f'cd /tmp && echo {src} | base64 -d > gbm_dmabuf_xproc.c && gcc -O2 -Wall gbm_dmabuf_xproc.c -o gbm_dmabuf_xproc -lgbm -lEGL -lGLESv2 && ls -l gbm_dmabuf_xproc', 300)
    # the stand-in's Vulkan device is llvmpipe (VK_PHYSICAL_DEVICE_TYPE_CPU): zink refuses a CPU device unless software rendering is asked for (zink_screen.c choose_pdev)
    zink = f'{vu.VK_ENV} MESA_LOADER_DRIVER_OVERRIDE=zink LIBGL_ALWAYS_SOFTWARE=1'
    out = q.gssh('gbm-xproc', f'{zink} timeout 300 /tmp/gbm_dmabuf_xproc 2>&1 | tail -40; echo rc=${{PIPESTATUS[0]}}', 400, required=False)
    if 'rc=0' not in out:
        q.gssh('diag-gbm-drm', f'stat -c "%n %t:%T" /dev/dri/*; {vu.VK_ENV} vulkaninfo 2>&1 | grep -iE "deviceType|physical_device_drm|renderM|primaryM|hasRender|hasPrimary" | head', 60, required=False)
        q.gssh('diag-gbm-egl', f'{zink} EGL_LOG_LEVEL=debug MESA_DEBUG=1 LIBGL_DEBUG=verbose timeout 100 /tmp/gbm_dmabuf_xproc 2>&1 | head -40', 120, required=False)
        q.mgmt('diag-gbm-server', 'tail -40 /tmp/virgl_test_server.log')
        q.run('diag-gbm-gpu-stats', f"{common.GUEST}/tools/lklctl/lklctl gpu stats | tr ',' '\\n' | grep -E 'import|resp_|ctx_|blobs_|connects'", 60, required=False)
    q.check('dmabuf-gbm-xproc', 'rc=0' in out and '"check":"importer_renderer_is_zink","ok":true' in out and '"check":"importer_readback_inverted_source","ok":true' in out
            and '"check":"exporter_sees_gpu_writes_of_importer","ok":true' in out, out[-2500:])
    # gamescope last: Ubuntu 24.04 has no package; fixtures/gamescope/README.md builds the pinned commit into artifacts/gamescope/gamescope-0be04e4e.tgz
    q.gssh('install-gamescope-runtime', 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y libsdl2-2.0-0 libx11-6 libxdamage1 libxcomposite1 libxrender1 libxext6 libxfixes3 libxxf86vm1 libxtst6 '
           'libxres1 libxmu6 libxcursor1 libxi6 libinput10 libcap2 libvulkan1 libdecor-0-0 libseat1 libudev1 libpipewire-0.3-0t64 libluajit-5.1-2 libegl1 libgl1 libglx-mesa0 libgl1-mesa-dri xwayland hwdata', 900)
    put = put_file(q, 'upload-gamescope', GAMESCOPE_TGZ, 'sudo -n tar -C / -xzf -')
    out2 = q.gssh('gamescope-headless', f'mkdir -p /tmp/gsrt && chmod 700 /tmp/gsrt && export LD_LIBRARY_PATH=/opt/gamescope/lib PATH=/opt/gamescope/bin:$PATH && {vu.VK_ENV} XDG_RUNTIME_DIR=/tmp/gsrt '
                  'timeout 120 gamescope --backend headless -W 640 -H 360 -- sleep 6 > /tmp/gs.out 2>&1; echo rc=$?; grep -E "selecting physical device|DRM format modifiers|Starting headless|Primary child" /tmp/gs.out', 300, required=False)
    if 'rc=0' not in out2:
        q.gssh('diag-gamescope-out', 'tail -40 /tmp/gs.out', 60, required=False)
    q.check('dmabuf-gamescope', put and 'rc=0' in out2 and 'Virtio-GPU Venus' in out2 and 'Starting headless backend' in out2 and 'Primary child shut down' in out2, out2[-2500:])


def bridge_row(q, step, *args):
    rows = q.control(step, 'bridge', *args)
    row = next((r for r in reversed(rows) if r.get('operation') == 'bridge'), None)
    q.check(step + '-result', row is not None, rows, blocked=True)
    return row


def kproc_fds(q, step):
    out = q.run(step, "p=$(ps -axo pid,comm | awk '$2==\"lkl\"{print $1; exit}'); procstat -f $p | wc -l").get('stdout', '').strip()
    q.check(step + '-count', out.isdigit() and int(out) > 0, out)
    return int(out)


def send_rows(q, run):
    """S2 (B16): a Linux dma-buf of a host-3D blob sent over the bridge reaches a FreeBSD peer as the blob's shared-memory object: the peer verifies the exporter's bytes through
    its own mapping and its writes are seen by the exporter (the Vulkan buffer and the two modifier images of vk_dmabuf_xproc)."""
    q.invoke('sync-dmabuf-peer', 'sync', 'fixtures/bridge_dmabuf_peer.c')
    q.run('build-dmabuf-peer', f'cc -O2 -o /tmp/bridge_dmabuf_peer {common.GUEST}/fixtures/bridge_dmabuf_peer.c', 120)
    base_fds = kproc_fds(q, 'send-baseline-fds')
    before = bridge_row(q, 'send-stats-before', 'stats')
    add = bridge_row(q, 'send-endpoint', 'add', '--dir', cb.SERVER_DIR, '--name', 'dmabuf-0', '--guest', '/run/lkl-bridge/dmabuf-0', '--mode', '0666', '--max-conn', '4')
    q.check('dmabuf-send-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    q.mgmt('send-peer-start', f'pkill -9 bridge_dmabuf_peer; rm -f {cb.SERVER_DIR}/dmabuf-0; nohup /tmp/bridge_dmabuf_peer {cb.SERVER_DIR} dmabuf-0 </dev/null >/tmp/bridge_dmabuf_peer.log 2>&1 & '
                          f'echo $! > /tmp/bridge_dmabuf_peer.pid; sleep 0.4; test -S {cb.SERVER_DIR}/dmabuf-0')
    out = q.gssh('send-guest', f'{run} --send /run/lkl-bridge/dmabuf-0 2>&1 | tail -30; echo rc=${{PIPESTATUS[0]}}', 400, required=False)
    plog = q.mgmt('send-peer-log', 'sleep 1; cat /tmp/bridge_dmabuf_peer.log')
    if 'rc=0' not in out:
        q.gssh('diag-send-dmesg', 'sudo -n dmesg | tail -30', 60, required=False)
        q.run('diag-send-stats', f"{common.GUEST}/tools/lklctl/lklctl bridge stats; {common.GUEST}/tools/lklctl/lklctl gpu stats | tr ',' '\\n' | grep -E 'import|resp_|blobs_|ctx_'", 60, required=False)
    q.check('dmabuf-send-guest', 'rc=0' in out and '"check":"peer_verified_and_wrote","ok":true' in out and '"check":"exporter_sees_importers_writes","ok":true' in out, out[-2500:])
    need = ('peer_received_three_descriptors', 'peer_sees_exporters_buffer_bytes', 'peer_sees_exporters_image0_rows', 'peer_sees_exporters_image1_rows', 'peer_reply')
    q.check('dmabuf-send-peer', all(f'"check":"{n}","ok":true' in plog for n in need) and '"event":"served","rc":0' in plog, plog[-2000:])
    q.gssh('send-guest-settle', 'sleep 2', 30, required=False)
    st = bridge_row(q, 'send-stats-after', 'stats')
    q.check('dmabuf-send-counters', st.get('dmabuf_rights_out', 0) - before.get('dmabuf_rights_out', 0) == 3 and st.get('rights_out', 0) - before.get('rights_out', 0) == 3
            and st.get('rights_rejected') == before.get('rights_rejected') and st.get('conns_live') == 0, dict(before=before, after=st))
    gpu = vu.stats_row(q, 'send-gpu-stats')
    q.mgmt('send-peer-stop', 'pkill -9 bridge_dmabuf_peer; rm -f %s/dmabuf-0; true' % cb.SERVER_DIR)
    bridge_row(q, 'send-endpoint-remove', 'remove', '--id', str(add.get('id')))
    q.check('dmabuf-send-no-leak', st.get('window_slots') == 0 and st.get('window_objs') == 0 and gpu.get('blobs_live', 1) == 0 and gpu.get('ctx_live', 1) == 0
            and kproc_fds(q, 'send-end-fds') <= base_fds, dict(stats=st, gpu=gpu, base_fds=base_fds))   # <=: the kernel process holds a few transient descriptors (ssh sessions, timers) that come and go; a leak only ever adds


def hold_gate(q):
    """Interactive aid (DMABUF_HOLD=<seconds>): boot the guest with the Venus server and keep everything up so the guest can be used by hand over ssh."""
    q.wait_ssh()
    q.gssh('hold-render-group', 'sudo -n usermod -aG render,video ubuntu', 60, required=False)
    q.check('hold-up', True, dict(seconds=int(wu.os.environ['DMABUF_HOLD'])))
    time.sleep(int(wu.os.environ['DMABUF_HOLD']))


def main():
    gate_args = sys.argv[1:]

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    slot = k5.slot_of(gate_args)
    default('--output', cb.ROOT / 'artifacts/core-dmabuf.jsonl')
    default('--ram-mib', 1536)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = vu.VenusUbuntu('bridge')
    q.planned = ['dmabuf-advertised', 'dmabuf-xproc', 'dmabuf-outlive', 'dmabuf-import-counters', 'dmabuf-kill-switch', 'dmabuf-send-endpoint-added', 'dmabuf-send-guest', 'dmabuf-send-peer',
                 'dmabuf-send-counters', 'dmabuf-send-no-leak'] + (B17_ROWS if wu.os.environ.get('DMABUF_B17') == '1' else [])
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(wu.os.environ.get('K5_READY_TIMEOUT', 600)))
    if wu.os.environ.get('DMABUF_HOLD'):
        q.planned = ['hold-up']
        return q.execute(hold_gate)
    return q.execute(dmabuf_gate)


if __name__ == '__main__':
    sys.exit(main())
