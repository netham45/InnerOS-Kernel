/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VIRTGPU_CONTIG_H
#define VIRTGPU_CONTIG_H

#include <linux/jiffies.h>
#include <linux/math.h>
#include <linux/mmzone.h>
#include <linux/pageblock-flags.h>
#include <linux/sizes.h>
#include <linux/types.h>

/* Who a buffer of the display's size is for: who has a piece (virtgpu_contig.c), and what it was asked for. */
enum vgtt_screen {
	VGTT_SCREEN_NONE,		/* not one: no piece */
	VGTT_SCREEN_COMPOSITOR,		/* the display server's scanout buffer */
	VGTT_SCREEN_PROGRAM,		/* an OpenGL program's, marked for scanout: X11 windows (DRI3) */
	VGTT_SCREEN_SHARED,		/* a program's, only shared: Wayland windows, and Xwayland's own copies beside an X11 program's */
	VGTT_SCREEN_GAME,		/* a Vulkan program's screen image: it has places of its own */
	VGTT_SCREEN_LENT,		/* not a buffer: a game's memory is made of its blocks (virtio_gpu_contig_lend) */
	VGTT_SCREEN_MOVING,		/* not a buffer: it is being emptied, or given up */
	VGTT_SCREEN_USERS
};

#define VGTT_CONTIG_CHAIN	3			/* the buffers of a compositor's swapchain */
#define VGTT_CONTIG_PROGRAMS	5			/* pieces all programs together may have: the swapchain of the one in fullscreen, five images under Xwayland.  0: none */
#define VGTT_CONTIG_PLACES	10			/* pieces for Vulkan games, elsewhere: two such swapchains, the old and the new one at a change of settings */
#define VGTT_CONTIG_PIECES	(2 * VGTT_CONTIG_CHAIN + VGTT_CONTIG_PROGRAMS)	/* the compositor's old and new swapchain at a change of mode, and the programs' */
#define VGTT_CONTIG_WAIT	msecs_to_jiffies(50)	/* longest an OpenGL program's swapchain waits for its pieces */
#define VGTT_CONTIG_SCREEN_WAIT	HZ			/* longest a buffer of the compositor or a game's screen image does: it is kept, and one in pieces is never shown without a copy */
#define VGTT_CONTIG_LINGER	(30 * HZ)		/* unused pieces stay ready this long: KWin takes an unconfirmed mode back after 15 s */
#define VGTT_CONTIG_RECALL	(3 * HZ)		/* longest a game's blocks are being moved out of one piece, and a buffer waits longer than the above for that */

/* The size of a buffer the display can show: 4 bytes a pixel, in the host's 64 KiB tiles of 128x128 pixels, in 2 MiB units. */
static inline u64 vgtt_screen_bytes(u32 width, u32 height)
{
	return round_up((u64)round_up(width, 128) * round_up(height, 128) * 4, SZ_2M);
}

void virtio_gpu_contig_reserve(void);
unsigned long virtio_gpu_contig_get(enum vgtt_screen user, unsigned long npages);
void virtio_gpu_contig_window(bool open);
void virtio_gpu_contig_put(unsigned long pfn, unsigned long npages);
struct page *virtio_gpu_contig_lend(bool last);
bool virtio_gpu_contig_unlend(struct page *page);
bool virtio_gpu_contig_has(unsigned long pfn);
void virtio_gpu_contig_fini(void);

#define VGTT_VACATE_ANY		UINT_MAX
enum vgtt_vacated {
	VGTT_VACATED,		/* the blocks are the caller's */
	VGTT_VACATE_BUSY,	/* what was tried did not empty: another place may */
	VGTT_VACATE_NOMEM,	/* nowhere is a free page to move what was in it to */
	VGTT_VACATE_NONE	/* no place in the whole zone is worth trying */
};
#define VGTT_VACATE_ORDER	(21 - PAGE_SHIFT)				/* compound pages of 2 MiB ... */
#define VGTT_VACATE_BLOCKS	(pageblock_nr_pages >> VGTT_VACATE_ORDER)	/* ... as many as there are in a pageblock */
enum vgtt_vacated virtio_gpu_vacate(enum zone_type idx, unsigned int cost, struct page **blocks);
int lkl_alloc_pageblock(unsigned long start, unsigned int order, gfp_t gfp_mask);	/* mm/page_alloc.c */

/* virtgpu_gtt.c: blocks of games' buffers can be moved to other memory */
int virtio_gpu_gtt_evacuate(unsigned long pfn, unsigned long npages);
void virtio_gpu_gtt_movable(unsigned long start, unsigned long nblocks, unsigned long *map);

#endif
