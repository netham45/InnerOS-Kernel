/*
 * ps5_blkprobe.h - ladder rung L0 of docs/ps5_p3/blk_readiness.md: read-only introspection of the kproc "lkl"'s descriptor table and credentials, and ONE /dev/null descriptor
 * opened, fget/finstall/fdrop/closed from a kproc kthread, before any guest exists.  It answers the two open questions of the file-backed virtio-blk path that a first root-disk BOOT
 * would otherwise answer with a panic: (R2) can the kproc close descriptors 0..2 (the gate looks at cr_authid and p_flag), and does finstall into the kproc table behave (reference counts).
 *
 * Runs on a core thread of the kproc (host thread_create), after PREPARE.  Pointer chasing only behind kernel-pointer checks; every value goes to the ring.  Result word: 0 = every step ran,
 * else low byte PS5_BLKPROBE_*, bits 8..15 = step, bits 16.. = detail.
 */
#ifndef PS5_BLKPROBE_H
#define PS5_BLKPROBE_H

#include "ps5_abi.h"

#define PS5_BLKPROBE_OK       0
#define PS5_BLKPROBE_NOHOST   1   /* host layer / kproc not up */
#define PS5_BLKPROBE_THREAD   2   /* the core thread could not be created or did not finish in time */
#define PS5_BLKPROBE_PTR      3   /* a pointer of the chain is not a kernel pointer (nothing dereferenced past it) */
#define PS5_BLKPROBE_OPEN     4   /* kern_openat("/dev/null") failed: detail = errno */
#define PS5_BLKPROBE_CLOSE    5   /* kern_close failed: detail = errno (22 = the fd 0..2 gate, R2) */
#define PS5_BLKPROBE_FINSTALL 6   /* fget / finstall / fdrop sequence failed: detail = errno */

ps5_u32 ps5_blkprobe(void *td);

#endif
