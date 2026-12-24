/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VIRTGPU_CONTIG_H
#define VIRTGPU_CONTIG_H

#include <linux/types.h>

struct zone;

#define VGTT_SCREEN_PIECES	4	/* pieces of the screen's buffer size kept from driver start */
#define VGTT_SCREEN_RESERVE	3	/* of those, only for buffers made for scanout: the compositor's next swapchain */
#define VGTT_CONTIG_TRIES	4	/* positions the thread that wants a piece migrates at most */

int virtio_gpu_contig_init(struct zone *mz);
void virtio_gpu_contig_fini(void);
void virtio_gpu_contig_mark(unsigned long pfn, unsigned long npages, bool gpu);	/* the 2 MiB slots of [pfn, pfn + npages) hold GPU pages, or no longer do */
unsigned long virtio_gpu_contig_get(unsigned long npages, bool scanout);
void virtio_gpu_contig_put(unsigned long pfn, unsigned long npages);
void virtio_gpu_contig_keep(unsigned long npages);
int virtio_gpu_contig_refill(void);

#endif
