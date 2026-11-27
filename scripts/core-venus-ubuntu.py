#!/usr/bin/env python3
"""Venus acceptance: stock Ubuntu (PID 1 under the core) -> virtio-gpu device in the core -> FreeBSD-side virglrenderer vtest-4 server (Venus on lavapipe).

    core-venus-ubuntu.py [harness options: --slot N --tier 14 --blob ... --output ...]

The vtest server is the stock virglrenderer 1.2.0 built on the FreeBSD VM with one test-only parity patch (fixtures/venus_server_build.sh); it must be running before
BOOT (the Linux virtio-gpu driver reads the capset at probe).  The guest installs mesa-vulkan-drivers/vulkan-tools from the Ubuntu archive and runs vulkaninfo against
the virtio (Venus) ICD.
"""
import os
import importlib.util
import json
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


wu = load('core_wayland_ubuntu_for_venus', 'core-wayland-ubuntu.py')
k5, cb, common = wu.k5, wu.cb, wu.common
GPU_NAME = 'gpu-0'


def server_start_command():
    return (f'pkill -x virgl_test_server; rm -f {cb.SERVER_DIR}/{GPU_NAME}; '
            f'LD_LIBRARY_PATH=/tmp/vgl/inst/lib VK_ICD_FILENAMES=/usr/local/share/vulkan/icd.d/lvp_icd.x86_64.json '
            f'nohup /tmp/vgl/inst/bin/virgl_test_server --no-virgl --venus --no-fork --multi-clients --socket-path {cb.SERVER_DIR}/{GPU_NAME} '
            f'</dev/null >/tmp/virgl_test_server.log 2>&1 & echo $! > /tmp/virgl_test_server.pid; sleep 2; test -S {cb.SERVER_DIR}/{GPU_NAME}')


VK_ENV = 'VK_DRIVER_FILES=/usr/share/vulkan/icd.d/virtio_icd.json VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/virtio_icd.json'


class VenusUbuntu(wu.UbuntuWayland):
    keep_server_dir = True      # the vtest server's socket lives there and was created before BOOT

    def control(self, step, *arguments, required=True):
        if step == 'boot':
            self.invoke('sync-venus-build', 'sync', 'fixtures/venus_server_build.sh', 'fixtures/venus_standin/0001-in-process-host-memory.patch', 'fixtures/venus_standin/0002-safe-teardown.patch', 'fixtures/venus_standin/0007-dmabuf-over-shm.patch', 'fixtures/venus_standin/0008-vtest-resource-import.patch', 'fixtures/venus_standin/0009-standin-gpu-device-type.patch',
                        'fixtures/venus_standin/gpud_limits.h', 'fixtures/venus_standin/gpud_host_memory.h', 'fixtures/venus_standin/memory_mask.h')
            self.run('build-venus-server', f'{"VENUS_REUSE=1 " if os.environ.get("VENUS_REUSE") else ""}sh {common.GUEST}/fixtures/venus_server_build.sh', 1800, setup_transport=True)
            self.run('server-dir-pre', f'rm -rf {cb.SERVER_DIR} && mkdir -p {cb.SERVER_DIR} && chmod 755 {cb.SERVER_DIR}', setup_transport=True)
            self.mgmt('venus-server-start', server_start_command())
            arguments = arguments + ('--gpu', cb.SERVER_DIR, GPU_NAME)
        return super().control(step, *arguments, required=required)


def venus_gate(q):
    q.wait_ssh()
    q.gssh('dri-nodes', 'ls -l /dev/dri; dmesg 2>/dev/null | grep -i "virtio_gpu\\|drm" | head -20 || true', 60, required=False)
    q.check('venus-render-node', 'renderD128' in q.gssh('render-node', 'ls /dev/dri', 60), 'no /dev/dri/renderD128')
    q.gssh('apt-update', 'sudo -n apt-get -o APT::Update::Error-Mode=any update', 600)
    q.gssh('install-vulkan', 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y mesa-vulkan-drivers vulkan-tools libvulkan1', 1500)
    q.gssh('render-group', 'sudo -n usermod -aG render,video ubuntu; id ubuntu', 60)      # the render node is root:render 0660 (a desktop session gets it through logind ACLs)
    icds = q.gssh('icd-list', 'ls /usr/share/vulkan/icd.d', 60)
    q.check('venus-icd-installed', 'virtio' in icds, icds)
    out = q.gssh('vulkaninfo', f'{VK_ENV} '
                 'timeout 120 vulkaninfo --summary 2>&1 | head -60', 200, required=False)
    if 'Venus' not in out:
        q.gssh('diag-vn-debug', 'dpkg -l mesa-vulkan-drivers | tail -1; VN_DEBUG=init,result,vtest MESA_VK_ABORT_ON_DEVICE_LOSS=0 VK_DRIVER_FILES=/usr/share/vulkan/icd.d/virtio_icd.json '
               'timeout 120 vulkaninfo --summary 2>&1 | head -80; sudo -n dmesg | tail -30', 300, required=False)
        q.run('diag-gpu-stats', f'{common.GUEST}/tools/lklctl/lklctl gpu stats', 60, required=False)
        q.mgmt('diag-server-log', 'tail -40 /tmp/virgl_test_server.log; pgrep -l virgl')
    q.check('venus-device-listed', 'Venus' in out, out[-1500:])
    row = stats_row(q, 'gpu-stats')
    q.check('venus-contexts-created', row.get('ctx_created', 0) >= 1 and row.get('capset_mismatch', 0) == 0, row)
    render(q)
    hotplug(q)


def stats_row(q, step):
    return next((r for r in q.control(step, 'gpu', 'stats') if r.get('operation') == 'gpu'), {})


SHADER = """#version 450
layout(local_size_x = 64) in;
layout(std430, binding = 0) buffer A { uint a[]; };
layout(std430, binding = 1) buffer B { uint b[]; };
layout(push_constant) uniform P { uint n; uint k; } p;
void main() { uint i = gl_GlobalInvocationID.x; if (i < p.n) b[i] = a[i] * 3u + p.k; }
"""


def render(q):
    """Real work through Venus: fixtures/vk_compute.c dispatches a compute shader over 16 MiB host-visible buffers (blob memory mapped into the guest), with fences and a round
    trip through device-local memory, and verifies every element after each of 40 submits."""
    import base64
    src = base64.b64encode((Path(__file__).resolve().parents[1] / 'fixtures/vk_compute.c').read_bytes()).decode()
    shader = base64.b64encode(SHADER.encode()).decode()
    q.gssh('install-vk-dev', 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y gcc libvulkan-dev glslang-tools', 900, required=False)
    q.gssh('build-vk-compute', f'cd /tmp && echo {src} | base64 -d > vk_compute.c && echo {shader} | base64 -d > comp.comp && glslangValidator -V comp.comp -o comp.spv >/dev/null && '
           'gcc -O2 vk_compute.c -o vk_compute -lvulkan && ls -l vk_compute comp.spv', 300)
    out = q.gssh('vk-compute', f'{VK_ENV} timeout 300 /tmp/vk_compute /tmp/comp.spv 40 16 2>&1 | tail -5', 400, required=False)
    if '"ok":true' not in out:
        q.gssh('diag-compute-dmesg', 'sudo -n dmesg | grep -i "virtio_gpu\\|drm\\|BUG\\|WARN" | tail -20', 60, required=False)
        q.mgmt('diag-compute-server', 'tail -15 /tmp/virgl_test_server.log')
    q.check('venus-compute-verified', '"ok":true' in out and 'Venus' in out and '"bad":0' in out, out[-800:])
    row = stats_row(q, 'render-stats')
    q.check('venus-render-submits', row.get('submits', 0) > 40 and row.get('fences_completed', 0) >= 1 and row.get('blobs_created', 0) > 3 and row.get('blobs_live', 1) == 0, row)


def hotplug(q):
    """The real Venus server dies and comes back while Vulkan clients run: clients may fail, the core and the guest must stay up, nothing may leak, and a new client works
    after every reconnect."""
    cycles = int(wu.os.environ.get('VENUS_HOTPLUG_CYCLES', 3))
    loop = (f'nohup sh -c \'end=$(( $(date +%s) + 40 )); : > /tmp/vk-loop.rc; while [ $(date +%s) -lt $end ]; do {VK_ENV} timeout 60 /tmp/vk_compute /tmp/comp.spv 3 4 >/dev/null 2>&1; '
            f'echo $? >> /tmp/vk-loop.rc; done\' </dev/null >/dev/null 2>&1 & echo started')
    for n in range(1, cycles + 1):
        q.gssh(f'hot{n}-start-clients', loop, 60)
        q.gssh(f'hot{n}-warm', 'sleep 8; cat /tmp/vk-loop.rc', 60, required=False)
        q.mgmt(f'hot{n}-server-kill', 'pkill -9 -x virgl_test_server; pkill -9 -x virgl_render_server; sleep 1; pgrep -l virgl; true')
        q.gssh(f'hot{n}-guest-alive-down', 'sleep 6; uname -r; cat /tmp/vk-loop.rc', 90)
        q.mgmt(f'hot{n}-server-restart', server_start_command())
        out = q.gssh(f'hot{n}-clients-after', 'sleep 36; cat /tmp/vk-loop.rc | tr "\\n" " "', 120)
        rcs = out.split()
        q.check(f'hot{n}-clients-failed-while-down', any(r != '0' for r in rcs), out)
        q.check(f'hot{n}-clients-ok-after-reconnect', rcs[-3:] != [] and all(r == '0' for r in rcs[-3:]), out)
        row = stats_row(q, f'hot{n}-stats')
        q.check(f'hot{n}-no-leak', row.get('ctx_live', 1) == 0 and row.get('blobs_live', 1) == 0 and row.get('blobs_mapped_live', 1) == 0 and row.get('fences_pending', 1) == 0, row)
    final = q.gssh('hot-final-client', f'{VK_ENV} timeout 120 vulkaninfo --summary 2>&1 | grep -i "deviceName\\|driverID"', 200)
    q.check('hot-new-client-after-reconnect', 'Venus' in final, final[-800:])


def main():
    gate_args = sys.argv[1:]

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    slot = k5.slot_of(gate_args)
    default('--output', cb.ROOT / 'artifacts/core-venus-ubuntu.jsonl')
    default('--ram-mib', 1536)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = VenusUbuntu('bridge')
    cycles = int(wu.os.environ.get('VENUS_HOTPLUG_CYCLES', 3))
    q.planned = ['venus-render-node', 'venus-icd-installed', 'venus-device-listed', 'venus-contexts-created', 'venus-compute-verified', 'venus-render-submits'] + [f'hot{n}-{c}' for n in range(1, cycles + 1) for c in ('clients-failed-while-down', 'clients-ok-after-reconnect', 'no-leak')] + ['hot-new-client-after-reconnect']
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(wu.os.environ.get('K5_READY_TIMEOUT', 600)))
    return q.execute(venus_gate)


if __name__ == '__main__':
    sys.exit(main())
