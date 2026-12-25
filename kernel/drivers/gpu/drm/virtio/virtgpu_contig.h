/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VIRTGPU_CONTIG_H
#define VIRTGPU_CONTIG_H

#include <linux/jiffies.h>
#include <linux/math.h>
#include <linux/sizes.h>
#include <linux/types.h>

/* Who a buffer of the display's size is for: who has a piece (virtgpu_contig.c), and what it was asked for. */
enum vgtt_screen {
	VGTT_SCREEN_NONE,		/* not one: no piece */
	VGTT_SCREEN_COMPOSITOR,		/* the display server's scanout buffer */
	VGTT_SCREEN_PROGRAM,		/* a program's, marked for scanout: X11 windows (DRI3) */
	VGTT_SCREEN_SHARED,		/* a program's, only shared: Wayland windows, and Xwayland's own copies beside an X11 program's */
	VGTT_SCREEN_USERS
};

#define VGTT_CONTIG_CHAIN	3			/* the buffers of a compositor's swapchain */
#define VGTT_CONTIG_PROGRAMS	4			/* pieces all programs together may have: the swapchain of the one in fullscreen.  0: none, and games get the memory */
#define VGTT_CONTIG_PIECES	(2 * VGTT_CONTIG_CHAIN + VGTT_CONTIG_PROGRAMS)	/* the compositor's old and new swapchain at a change of mode, and the programs' */
#define VGTT_CONTIG_WAIT	msecs_to_jiffies(50)	/* longest a swapchain waits for its pieces */
#define VGTT_CONTIG_LINGER	(30 * HZ)		/* unused pieces stay ready this long: KWin takes an unconfirmed mode back after 15 s */

/* The size of a buffer the display can show: 4 bytes a pixel, in the host's 64 KiB tiles of 128x128 pixels, in 2 MiB units. */
static inline u64 vgtt_screen_bytes(u32 width, u32 height)
{
	return round_up((u64)round_up(width, 128) * round_up(height, 128) * 4, SZ_2M);
}

void virtio_gpu_contig_reserve(void);
u64 virtio_gpu_contig_bytes(void);
unsigned long virtio_gpu_contig_get(enum vgtt_screen user, unsigned long npages);
void virtio_gpu_contig_put(unsigned long pfn, unsigned long npages);
void virtio_gpu_contig_fini(void);

#define VGTT_VACATE_ANY		UINT_MAX
enum vgtt_vacated {
	VGTT_VACATED,		/* 2 MiB blocks are free in the movable zone */
	VGTT_VACATE_BUSY,	/* what was tried did not empty: another place may */
	VGTT_VACATE_NONE	/* no place in the whole zone is worth trying */
};
enum vgtt_vacated virtio_gpu_vacate(unsigned int cost);

#endif
