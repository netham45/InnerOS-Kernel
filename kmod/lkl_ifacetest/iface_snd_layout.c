/*
 * The virtio-snd wire structures of core/dev/dev_snd.h (inventory: inline.core.dev.dev_snd.h.layout_assert), compiled by the NATIVE compiler of the tier under test.  Only this
 * translation unit sees dev_snd.h (it brings the core's own u32/u64 typedefs); iface_inline.c compares the values with the virtio specification 1.2 section 5.14 (sizes and
 * field offsets of virtio_snd_query_info, pcm_hdr, pcm_set_params, pcm_info, pcm_status, event), not with the assertion's own numbers.
 */
#include "../../core/dev/dev_snd.h"

int iface_snd_layout_values(unsigned long *v, int n);

#define V(x) (unsigned long)(x)
static const unsigned long snd_layout[] = {
    V(sizeof(struct vsnd_query)), V(__builtin_offsetof(struct vsnd_query, start_id)), V(__builtin_offsetof(struct vsnd_query, count)), V(__builtin_offsetof(struct vsnd_query, size)),
    V(sizeof(struct vsnd_pcm_hdr)), V(__builtin_offsetof(struct vsnd_pcm_hdr, stream_id)),
    V(sizeof(struct vsnd_set_params)), V(__builtin_offsetof(struct vsnd_set_params, stream_id)), V(__builtin_offsetof(struct vsnd_set_params, buffer_bytes)),
    V(__builtin_offsetof(struct vsnd_set_params, period_bytes)), V(__builtin_offsetof(struct vsnd_set_params, features)), V(__builtin_offsetof(struct vsnd_set_params, channels)),
    V(__builtin_offsetof(struct vsnd_set_params, format)), V(__builtin_offsetof(struct vsnd_set_params, rate)), V(__builtin_offsetof(struct vsnd_set_params, pad)),
    V(sizeof(struct vsnd_pcm_info)), V(__builtin_offsetof(struct vsnd_pcm_info, features)), V(__builtin_offsetof(struct vsnd_pcm_info, formats)),
    V(__builtin_offsetof(struct vsnd_pcm_info, rates)), V(__builtin_offsetof(struct vsnd_pcm_info, direction)), V(__builtin_offsetof(struct vsnd_pcm_info, channels_min)),
    V(__builtin_offsetof(struct vsnd_pcm_info, channels_max)),
    V(sizeof(struct vsnd_status)), V(__builtin_offsetof(struct vsnd_status, latency_bytes)),
    V(sizeof(struct vsnd_event)), V(__builtin_offsetof(struct vsnd_event, data)),
};

/* Copies the layout values into v (at most n); returns how many exist. */
int
iface_snd_layout_values(unsigned long *v, int n)
{
    int i, count = (int)(sizeof(snd_layout) / sizeof(snd_layout[0]));

    for (i = 0; i < count && i < n; i++)
        v[i] = snd_layout[i];
    return (count);
}
