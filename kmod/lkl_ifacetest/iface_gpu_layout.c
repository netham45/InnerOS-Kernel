/*
 * The virtio-gpu wire structures of core/dev/dev_gpu.h (inventory: inline.core.dev.dev_gpu.h.layout_assert), compiled by the NATIVE compiler of the tier under test.
 * Only this translation unit sees dev_gpu.h (it brings the core's own u32/u64 typedefs); iface_inline.c compares the values with the virtio-gpu specification (the
 * sizes and field offsets of struct virtio_gpu_ctrl_hdr, ctx_create, resource_create_blob, ...), not with the assertion's own numbers.
 */
#include "../../core/dev/dev_gpu.h"

int iface_gpu_layout_values(unsigned long *v, int n);

#define V(x) (unsigned long)(x)
static const unsigned long gpu_layout[] = {
    V(sizeof(struct vgpu_hdr)), V(__builtin_offsetof(struct vgpu_hdr, flags)), V(__builtin_offsetof(struct vgpu_hdr, fence_id)),
    V(__builtin_offsetof(struct vgpu_hdr, ctx_id)), V(__builtin_offsetof(struct vgpu_hdr, ring_idx)),
    V(sizeof(struct vgpu_ctx_create)), V(__builtin_offsetof(struct vgpu_ctx_create, nlen)), V(__builtin_offsetof(struct vgpu_ctx_create, context_init)),
    V(__builtin_offsetof(struct vgpu_ctx_create, debug_name)),
    V(sizeof(struct vgpu_res_create_blob)), V(__builtin_offsetof(struct vgpu_res_create_blob, resource_id)), V(__builtin_offsetof(struct vgpu_res_create_blob, blob_mem)),
    V(__builtin_offsetof(struct vgpu_res_create_blob, blob_flags)), V(__builtin_offsetof(struct vgpu_res_create_blob, nr_entries)),
    V(__builtin_offsetof(struct vgpu_res_create_blob, blob_id)), V(__builtin_offsetof(struct vgpu_res_create_blob, size)),
    V(sizeof(struct vgpu_res_map_blob)), V(__builtin_offsetof(struct vgpu_res_map_blob, offset)),
    V(sizeof(struct vgpu_resp_display_info)), V(__builtin_offsetof(struct vgpu_resp_display_info, pmodes)), V(sizeof(struct vgpu_display_one)),
    V(sizeof(struct vgpu_cmd_submit)), V(__builtin_offsetof(struct vgpu_cmd_submit, size)),
    V(sizeof(struct vgpu_get_capset_info)), V(sizeof(struct vgpu_resp_capset_info)), V(sizeof(struct vgpu_get_capset)), V(sizeof(struct vgpu_res_ref)),
    V(sizeof(struct vgpu_resp_map_info)),
};

/* Copies the layout values into v (at most n); returns how many exist. */
int
iface_gpu_layout_values(unsigned long *v, int n)
{
    int i, count = (int)(sizeof(gpu_layout) / sizeof(gpu_layout[0]));

    for (i = 0; i < count && i < n; i++)
        v[i] = gpu_layout[i];
    return (count);
}
