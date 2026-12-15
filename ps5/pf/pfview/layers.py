"""Layer -> source path table and layer -> kind-family table.

LAYER_PATHS maps each pf_analyze frame layer (the keys of LAYER_SPAN_PREFIXES) to the files
that emit or implement the spans of that layer. Each entry is (repo, pathspec); `kernel` is
~/lkl-freebsd (core, guest kernel, host timer/IRQ pump), `frontend` is ~/ps5_wayland (gpud,
compositor, Mesa patches). A pathspec is a plain path (file or directory) or an fnmatch glob.

The table starts from the SOTTR code-diff review (section 1, "Layer -> source paths") and was
checked with `verify()` against the kernel pf7 / pf76 and frontend pf7 / pf97 commits: a path
that exists at neither commit is a typo and is reported; one that exists at only one commit
was added or removed between the pair and stays in the table.

COLUMN_KINDS maps each per-frame analyzer column to the kind-name prefixes that can feed it.
It is a coarse family filter (a span label is built from several kinds) used to decide whether
a column is "not recorded" in a session (no record of any feeding family at all) and which
excluded kinds make a comparison column partial.
"""

import fnmatch
import os
import subprocess

DRM = 'kernel/drivers/gpu/drm/virtio/'
SYS = 'kernel/arch/lkl/kernel/'

LAYER_PATHS = {
    'guest_submit': (
        ('kernel', DRM + 'virtgpu_display.c'),
        ('kernel', DRM + 'virtgpu_plane.c'),
        ('kernel', DRM + 'virtgpu_drv.c'),
        ('kernel', DRM + 'virtgpu_fence.c'),
        ('kernel', DRM + 'virtgpu_ioctl.c'),
        ('kernel', DRM + 'virtgpu_submit.c'),
        ('kernel', DRM + 'virtgpu_vblank_phase.h'),
        ('kernel', 'core/include/lkl_pf_kinds_drm.h'),
    ),
    'transport': (
        ('kernel', DRM + 'virtgpu_vq.c'),
        ('kernel', 'kernel/drivers/virtio/virtio_pci_common.c'),
        ('kernel', 'core/dev/dev_virtio.c'),
        ('kernel', 'core/dev/dev_vpci.c'),
        ('kernel', 'core/dev/dev_gpu.c'),
        ('kernel', 'core/dev/dev_gpu_vtest.c'),
        ('kernel', 'core/host/host_timer.c'),
        ('kernel', 'core/host/host_sem.c'),
        ('kernel', 'core/host/host_wait.c'),
        ('kernel', 'core/host/host_thread.c'),
        ('kernel', SYS + 'cpu_irq.inc'),
        ('kernel', SYS + 'cpu_lease.inc'),
        ('kernel', SYS + 'irq.c'),
        ('kernel', SYS + 'cpu.c'),
        ('kernel', 'core/entry/lease.c'),
        ('kernel', 'core/entry/wakewd.c'),
        ('kernel', 'kernel/arch/lkl/kernel/wait_track.c'),
    ),
    'core_device': (
        ('kernel', 'core/dev/dev_gpu.c'),
        ('kernel', 'core/dev/dev_gpu.h'),
        ('kernel', 'core/dev/dev_gpu_virgl.inc'),
        ('kernel', 'core/dev/dev_gpu_scanout.c'),
        ('kernel', 'core/dev/dev_gpu_pipe.h'),
        ('kernel', 'core/dev/dev_gpu_pipe.inc'),
        ('kernel', 'core/dev/dev_gpu_cmd_prof.inc'),
    ),
    'gpud': (
        ('frontend', 'gpu-server/vtest'),
        ('frontend', 'gpu-server/core/gpud.c'),
        ('frontend', 'gpu-server/core/gpud_threads.c'),
        ('frontend', 'gpu-server/core/venus_lanes.c'),
        ('frontend', 'gpu-server/core/venus_lanes.h'),
        ('frontend', 'gpu-server/core/venus_metrics.c'),
        ('frontend', 'gpu-server/core/patches'),
    ),
    'radv_cpu': (
        ('frontend', 'deps/mesa/patches'),
    ),
    'gpu': (
        ('frontend', 'deps/mesa/patches/0049-*'),
        ('frontend', 'deps/mesa/patches/0067-*'),
        ('frontend', 'deps/mesa/patches/0070-*'),
    ),
    'present': (
        ('kernel', 'core/dev/dev_gpu_wl.c'),
        ('kernel', 'core/dev/dev_gpu_scanout.c'),
        ('frontend', 'compositor/src/backend/ps5/zc_scanout.c'),
        ('frontend', 'compositor/src/backend/ps5/backend.c'),
        ('frontend', 'compositor/src/backend/ps5/flip_pacing.h'),
        ('frontend', 'compositor/src/backend/ps5/render_wait.c'),
        ('frontend', 'compositor/src/ps5wl.c'),
        ('frontend', 'compositor/src/session_ps5*.c'),
    ),
    'waits_paging': (
        ('kernel', 'core/target/ps5/ps5_ownpt.c'),
        ('kernel', 'core/target/ps5/ps5_ram.c'),
        ('kernel', 'core/target/ps5/ps5_ptpool.c'),
        ('kernel', 'core/target/ps5/mm_proj_target.inc'),
        ('kernel', 'core/mm/mm_proj.c'),
        ('kernel', SYS + 'ext_user/mm_fault.inc'),
        ('kernel', SYS + 'ext_user/uaccess.c'),
        ('frontend', 'compositor/src/session_ps5_rammap.c'),
    ),
}

# Kind-name prefixes that feed each analyzer column (coarse families, see module docstring).
COLUMN_KINDS = {
    'frame': ('DRM_RESOURCE_FLUSH', 'DRM_ATOMIC', 'GPU_FRAME_STAGE'),
    'tgt_cpu': ('THR_CPU', 'HCPU_', 'SYS_CALL', 'SYS_USER'),
    'vkd3d': ('PC', 'PC_ENTRY', 'VMA'),
    'venus_enc': ('PC', 'PC_ENTRY', 'VMA'),
    'tgt_offcpu': ('WAIT_OUT', 'TOKEN_SPAN', 'SYS_CALL'),
    'submit': ('DRM_EXEC', 'DRM_IOCTL', 'DRM_ATOMIC'),
    'transport': ('DRM_VQ', 'GPU_VQ_', 'GPU_IRQ_', 'GPU_BELL_', 'GPU_VTEST_', 'GPU_EVENT_',
                  'GPU_JOB_ENQUEUE', 'GPU_JOB_TAKE', 'GPU_JOB_ANSWER', 'GPU_JOB_USED',
                  'GPU_WORKER'),
    'core_dev': ('GPU_JOB_', 'GPU_RETIRE_', 'GPU_CONTEXT'),
    'gpud': ('GPUD_', 'VIRGL_'),
    'radv_cpu': ('RADV_',),
    'gpu': ('RADV_GPU',),
    'gpu_busy': ('RADV_GPU',),
    'wait_paging': ('MEM_', 'BLK_', 'WAIT_', 'DISK_'),
    'present': ('COMP_', 'GPU_FRAME_', 'GPU_SCANOUT'),
}
# analyzer column name -> key in frame['layers']['wall_union_ms'] / LAYER_PATHS
COLUMN_LAYER = {'submit': 'guest_submit', 'transport': 'transport', 'core_dev': 'core_device',
                'gpud': 'gpud', 'radv_cpu': 'radv_cpu', 'gpu': 'gpu', 'wait_paging': 'waits_paging',
                'present': 'present'}
LAYER_COLUMN = {v: k for k, v in COLUMN_LAYER.items()}
# stacking order and colours of the frame bars
STACK = ('guest_submit', 'transport', 'core_device', 'gpud', 'radv_cpu', 'gpu', 'present')
COLORS = {'guest_submit': '#4e79a7', 'transport': '#f28e2b', 'core_device': '#e15759',
          'gpud': '#76b7b2', 'radv_cpu': '#59a14f', 'gpu': '#edc948', 'present': '#b07aa1',
          'waits_paging': '#9c755f'}


def column_kinds(column, names):
    """Kind names (of `names`) whose prefix family feeds `column`."""
    prefixes = COLUMN_KINDS.get(column, ())
    return sorted(n for n in names if n.startswith(prefixes))


def kind_in_family(name):
    return next((c for c, p in COLUMN_KINDS.items() if name.startswith(p)), None)


def layers_of_kind(name):
    """Analyzer layers whose kind families include `name`."""
    return [COLUMN_LAYER[c] for c, p in COLUMN_KINDS.items()
            if c in COLUMN_LAYER and name.startswith(p)]


# Venus ring opcodes (VkCommandTypeEXT) seen in the pf7 and pf95b/pf97 ring records, from Mesa's
# src/virtio/venus-protocol/vn_protocol_driver_defines.h (VK_COMMAND_TYPE_<name>_EXT).
VENUS_OPCODES = {
    0: 'vkCreateInstance', 18: 'vkQueueSubmit', 21: 'vkAllocateMemory', 22: 'vkFreeMemory',
    50: 'vkCreateBuffer', 51: 'vkDestroyBuffer', 52: 'vkCreateBufferView',
    53: 'vkDestroyBufferView', 54: 'vkCreateImage', 55: 'vkDestroyImage', 57: 'vkCreateImageView',
    58: 'vkDestroyImageView', 59: 'vkCreateShaderModule', 60: 'vkDestroyShaderModule',
    61: 'vkCreatePipelineCache', 62: 'vkDestroyPipelineCache', 65: 'vkCreateGraphicsPipelines',
    66: 'vkCreateComputePipelines', 67: 'vkDestroyPipeline', 68: 'vkCreatePipelineLayout',
    69: 'vkDestroyPipelineLayout', 70: 'vkCreateSampler', 72: 'vkCreateDescriptorSetLayout',
    73: 'vkDestroyDescriptorSetLayout', 74: 'vkCreateDescriptorPool', 76: 'vkResetDescriptorPool',
    77: 'vkAllocateDescriptorSets', 79: 'vkUpdateDescriptorSets', 82: 'vkCreateRenderPass',
    83: 'vkDestroyRenderPass', 87: 'vkResetCommandPool', 88: 'vkAllocateCommandBuffers',
    90: 'vkBeginCommandBuffer', 91: 'vkEndCommandBuffer', 92: 'vkResetCommandBuffer',
    93: 'vkCmdBindPipeline', 94: 'vkCmdSetViewport', 95: 'vkCmdSetScissor',
    98: 'vkCmdSetBlendConstants', 99: 'vkCmdSetDepthBounds', 100: 'vkCmdSetStencilCompareMask',
    101: 'vkCmdSetStencilWriteMask', 102: 'vkCmdSetStencilReference',
    103: 'vkCmdBindDescriptorSets', 104: 'vkCmdBindIndexBuffer', 105: 'vkCmdBindVertexBuffers',
    106: 'vkCmdDraw', 107: 'vkCmdDrawIndexed', 110: 'vkCmdDispatch', 111: 'vkCmdDispatchIndirect',
    112: 'vkCmdCopyBuffer', 113: 'vkCmdCopyImage', 114: 'vkCmdBlitImage',
    115: 'vkCmdCopyBufferToImage', 117: 'vkCmdUpdateBuffer', 118: 'vkCmdFillBuffer',
    126: 'vkCmdPipelineBarrier', 129: 'vkCmdResetQueryPool', 130: 'vkCmdWriteTimestamp',
    131: 'vkCmdCopyQueryPoolResults', 132: 'vkCmdPushConstants', 133: 'vkCmdBeginRenderPass',
    135: 'vkCmdEndRenderPass', 137: 'vkEnumerateInstanceVersion', 138: 'vkBindBufferMemory2',
    139: 'vkBindImageMemory2', 144: 'vkGetImageMemoryRequirements2',
    149: 'vkGetPhysicalDeviceFormatProperties2', 150: 'vkGetPhysicalDeviceImageFormatProperties2',
    171: 'vkResetQueryPool', 175: 'vkGetBufferDeviceAddress', 178: 'vkSetReplyCommandStreamMESA',
    180: 'vkExecuteCommandStreamsMESA', 204: 'vkCmdPipelineBarrier2', 205: 'vkCmdWriteTimestamp2',
    206: 'vkQueueSubmit2', 207: 'vkCmdCopyBuffer2', 208: 'vkCmdCopyImage2',
    209: 'vkCmdCopyBufferToImage2', 211: 'vkCmdBlitImage2', 213: 'vkCmdBeginRendering',
    214: 'vkCmdEndRendering', 215: 'vkCmdSetCullMode', 216: 'vkCmdSetFrontFace',
    218: 'vkCmdSetViewportWithCount', 219: 'vkCmdSetScissorWithCount',
    220: 'vkCmdBindVertexBuffers2', 221: 'vkCmdSetDepthTestEnable',
    222: 'vkCmdSetDepthWriteEnable', 223: 'vkCmdSetDepthCompareOp',
    224: 'vkCmdSetDepthBoundsTestEnable', 225: 'vkCmdSetStencilTestEnable',
    226: 'vkCmdSetStencilOp', 228: 'vkCmdSetDepthBiasEnable', 252: 'vkWaitVirtqueueSeqnoMESA',
    270: 'vkCmdSetDepthClipEnableEXT', 271: 'vkCmdSetSampleLocationsEnableEXT',
    279: 'vkCmdBindIndexBuffer2', 328: 'vkCmdSetDepthBias2EXT',
}


# ------------------------------------------------------------------ git (workstation)

def _git(repo, *args):
    out = subprocess.run(['git', '-C', repo, *args], stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL)
    return out.returncode, out.stdout.decode('utf-8', 'replace')


def files_at(repo, commit):
    rc, out = _git(repo, 'ls-tree', '-r', '--name-only', commit)
    return out.split('\n') if rc == 0 else []


def matches(files, spec):
    """Files of the tree `files` selected by pathspec `spec` (file, directory or glob)."""
    if any(ch in spec for ch in '*?['):
        return [f for f in files if fnmatch.fnmatch(f, spec)]
    prefix = spec.rstrip('/') + '/'
    return [f for f in files if f == spec or f.startswith(prefix)]


def git_pathspec(spec):
    return f':(glob){spec}' if any(ch in spec for ch in '*?[') else spec


def verify(repos, commits):
    """Check LAYER_PATHS at the given commits.

    repos: {'kernel': dir, 'frontend': dir}; commits: {'kernel': [sha...], 'frontend': [sha...]}.
    Returns [(layer, repo, spec, [present-at-commit flags])]; a path present at no commit is a
    table error.
    """
    trees = {}
    for repo, shas in commits.items():
        for sha in shas:
            trees[repo, sha] = files_at(repos[repo], sha)
    rows = []
    for layer, entries in LAYER_PATHS.items():
        for repo, spec in entries:
            rows.append((layer, repo, spec,
                         [bool(matches(trees[repo, sha], spec)) for sha in commits[repo]]))
    return rows


def code_list(repos, before, after, layers=None):
    """`git log --oneline <before>..<after> -- <paths>` per layer and repo.

    before/after: {'kernel': sha, 'frontend': sha}. Returns
    {layer: {repo: {'paths': [...], 'commits': [oneline...], 'range': 'a..b'}}}.
    Missing repos or commits are reported in 'error' instead of being skipped silently.
    """
    out = {}
    for layer, entries in LAYER_PATHS.items():
        if layers is not None and layer not in layers:
            continue
        per_repo = {}
        for repo, spec in entries:
            per_repo.setdefault(repo, []).append(spec)
        out[layer] = {}
        for repo, specs in per_repo.items():
            a, b = before.get(repo), after.get(repo)
            row = {'paths': specs, 'range': f'{a}..{b}'}
            if not a or not b:
                row['error'] = 'no commit recorded for this side'
            elif not os.path.isdir(repos[repo]):
                row['error'] = f'repo {repos[repo]} not found'
            else:
                rc, text = _git(repos[repo], 'log', '--oneline', f'{a}..{b}', '--',
                                *[git_pathspec(s) for s in specs])
                if rc != 0:
                    row['error'] = f'git log failed for {a}..{b}'
                else:
                    row['commits'] = [ln for ln in text.split('\n') if ln]
            out[layer][repo] = row
    return out
