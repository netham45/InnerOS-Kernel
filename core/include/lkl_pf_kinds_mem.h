/* X-macro records for native faults, storage and guest memory pressure. */
PF_KIND(MEM_FAULT, 0x600, "a=fault virtual address; b=x86 PF error bits0-31 | VMA class bits32-39 | ORed VM_FAULT bits40-62 | host MAP shortage bit63; c=signed guest disposition low32 | BSD TID high32")
PF_KIND(MEM_FAULT_STAGES, 0x601, "a,b,c=192-bit low-word-first packed leg durations, rounded to nearest 64 ns and saturated to 19 bits each; bit190 reserved, bit191 overflow")
/* MEM_FAULT VMA class: 0 unknown, 1 anon W, 2 anon RO, 3 private file X,
 * 4 private file RO, 5 private file W, 6 shared or special.
 *
 * MEM_FAULT_STAGES shares MEM_FAULT's window, TID, t0 and t1. From the
 * least significant bit of a, field offsets 0/19/38/57/76/95/114/133/152/171
 * hold token queue, bind, mmap/stack expansion, projection lock, MM,
 * projection, pre-token backoff, invalidation, prefault and tail. Retries
 * accumulate before quantizing. Independent stages can be nested: projection
 * includes its locks; MM includes reclaim and synchronous swap/file service.
 */
PF_KIND(MEM_FILE_FAULT_IO, 0x60c, "a=fault virtual address; b=file page index (readahead) or guest physical page (folio); c=dev_t high32 | uptodate bit8 | stage low8 (0 async readahead, 1 sync readahead, 2 folio lock, 3 read+wait)")
PF_KIND(MEM_SWAP_FAULT, 0x60d, "a=fault page virtual address; b=Linux swap entry; c=VM_FAULT result bits")
PF_KIND(MEM_SWAP_WAIT, 0x60e, "a=fault page virtual address; b=Linux swap entry; c=0 anon folio lock, 1 shmem folio lock, 2 shmem writeback")
PF_KIND(MEM_SHMEM_SWAP_FAULT, 0x60f, "a=fault page virtual address or 0 if no VMA; b=Linux swap entry; c=signed errno")
PF_KIND(MEM_BLK_QUEUE, 0x610, "a=per-disk sequence; b=512-byte sector; c=bytes high32 | disk unit bits16-31 | virtqueue bits8-15 | swap bit7 | op bits0-6; tid=virtqueue notifier guest TID or 0 if unknown")
PF_KIND(MEM_BLK_ISSUE, 0x611, "a=per-disk sequence; b=disk unit; c=BSD worker tid high32 | cached write bit0")
PF_KIND(MEM_BLK_BACKEND, 0x612, "a=per-disk sequence; b=disk unit; c=virtio status (backend span omits swap cache hits)")
PF_KIND(MEM_BLK_COMPLETE, 0x613, "a=per-disk sequence; b=disk unit; c=virtio status low8 | early write-back ACK bit8 (published used and signalled IRQ if armed)")
PF_KIND(MEM_BLK_HOST_READ, 0x614, "a=per-disk sequence; b=disk unit; c=FreeBSD errno high32 | requested bytes low32, one span per kern_preadv")
PF_KIND(MEM_BLK_ABORT, 0x615, "a=per-disk sequence or 0 if rejected before queuing; b=disk unit; c=virtio status")
PF_KIND(MEM_BLK_READ_DST, 0x616, "a=per-disk sequence; b=guest physical DMA address; c=disk unit high32 | contiguous bytes low32 (non-swap read only)")
PF_KIND(MEM_SWAP_READ, 0x620, "a=Linux swap entry; b=whole-disk 512-byte sector or U64_MAX filesys, U64_MAX-1 zero, U64_MAX-2 zswap; c=dev_t high32 | bytes low32 (submission span, async may return before I/O finishes)")
PF_KIND(MEM_SWAP_WRITE, 0x621, "a=Linux swap entry; b=whole-disk 512-byte sector or U64_MAX filesys, U64_MAX-1 zero, U64_MAX-2 zswap; c=dev_t high32 | bytes low32 (submission span, async may return before I/O finishes)")
PF_KIND(MEM_SWAP_READ_WAKE, 0x622, "a=Linux swap entry; b=512-byte sector or U64_MAX if not a block bio; c=dev_t high32 | blk_status low32 (or fs errno); immediately before folio unlock")
PF_KIND(MEM_SWAP_WRITE_WAKE, 0x623, "a=Linux swap entry; b=512-byte sector or U64_MAX if not a block bio; c=dev_t high32 | blk_status low32 (or fs errno); immediately before end_writeback")
PF_KIND(MEM_RECLAIM, 0x630, "a=pages scanned; b=pages reclaimed; c=order low8 | memcg bit8 | compaction exit bit9 | memcg soft limit bit10 | node reclaim bit11")
PF_KIND(MEM_RECLAIM_THROTTLE, 0x631, "a=NUMA node; b=GFP mask; c=interrupted by fatal signal")
PF_KIND(MEM_KSWAPD, 0x632, "a=pages scanned; b=pages reclaimed; c=node high32 | final order bits16-23 | requested order bits8-15 | highest zone bits0-7")
PF_KIND(MEM_COUNTERS, 0x633, "a=free bytes; b=swap used bytes; c=file cache bytes excluding swapcache, including buffer heads")
