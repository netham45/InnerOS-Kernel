/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VIRTGPU_CONTIG_H
#define VIRTGPU_CONTIG_H

#include <linux/jiffies.h>
#include <linux/math.h>
#include <linux/sizes.h>
#include <linux/types.h>

#define VGTT_CONTIG_CHAIN	3			/* the buffers of a compositor's swapchain */
#define VGTT_CONTIG_PIECES	(VGTT_CONTIG_CHAIN + 1)	/* CMA areas of one buffer each: one more for a change of mode */
#define VGTT_CONTIG_WAIT	msecs_to_jiffies(50)	/* longest a buffer waits for its piece */
#define VGTT_CONTIG_LINGER	(30 * HZ)		/* unused pieces stay ready this long: KWin takes an unconfirmed mode back after 15 s */

/* The size of a buffer the display can show: 4 bytes a pixel, in the host's 64 KiB tiles of 128x128 pixels, in 2 MiB units. */
static inline u64 vgtt_screen_bytes(u32 width, u32 height)
{
	return round_up((u64)round_up(width, 128) * round_up(height, 128) * 4, SZ_2M);
}

void virtio_gpu_contig_reserve(void);
unsigned long virtio_gpu_contig_get(unsigned long npages);
void virtio_gpu_contig_put(unsigned long pfn, unsigned long npages);
void virtio_gpu_contig_fini(void);

#endif
