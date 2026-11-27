/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_BARRIER_H
#define _ASM_LKL_BARRIER_H

/*
 * LKL runs ONE Linux CPU (the lease), but everything it talks to runs on real host CPUs at the same time: the virtio device threads (block
 * workers, the irq thread) of the in-kernel core, and the FreeBSD side of the external tasks.  Without an arch barrier.h the generic header falls
 * back to compiler barriers, so mb(), __smp_mb() and virt_mb() (virtio_mb() with weak_barriers = true, which is what virtio_mmio asks for) compiled
 * to NOTHING: the guest half of every store->load handshake with the device (virtqueue_kick_prepare: avail idx, mb, avail_event;
 * virtqueue_enable_cb_prepare / virtqueue_poll: used_event, mb, used idx) was unordered on the CPU.  Those handshakes need a full fence on x86
 * too (a store may sit in the store buffer past a later load).
 *
 * mb() / __smp_mb() (and with them virt_mb, virt_store_mb, dma_mb) are therefore real full fences.  rmb()/wmb() (and virt_rmb/virt_wmb, the dma_ variants)
 * stay compiler barriers: x86 is TSO, loads are not reordered with loads and stores not with stores.  A !SMP build keeps smp_mb() == barrier() (no
 * second Linux CPU); virt_*() reach __smp_mb() regardless, which is the point.
 */
#define __mb()		__sync_synchronize()
#define __smp_mb()	__sync_synchronize()
#define __rmb()		asm volatile("" ::: "memory")
#define __wmb()		asm volatile("" ::: "memory")

#include <asm-generic/barrier.h>

#endif /* _ASM_LKL_BARRIER_H */
