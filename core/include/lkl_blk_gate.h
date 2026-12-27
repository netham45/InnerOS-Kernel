/* A gate like that of a disk (core/dev/dev_blk_cache.inc) for host file I/O outside the disks, such as innerhostfs: each host read or write of at most 64 KiB runs between
 * lkl_blk_gate_io_begin and lkl_blk_gate_io_end, which charge it against this gate's own read or write blocks and count one BFS block-map load (the file is unknown
 * to the gate), so it doesn't wait for the disks' calls nor they for it.  Sleepable, any host thread; `io` lives on the caller's stack.  No-op while no disk exists. */
#ifndef LKL_BLK_GATE_H
#define LKL_BLK_GATE_H

struct lkl_blk_gate_io { unsigned long long opaque[24]; };

void lkl_blk_gate_io_begin(struct lkl_blk_gate_io *io, unsigned long long off, unsigned long len, int write);
void lkl_blk_gate_io_end(struct lkl_blk_gate_io *io);

#endif
