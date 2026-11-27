/*
 * core_ring_layout.h - where the core's log ring is and how to read it, for code that does NOT include the core headers:
 * the loader's core mode (ps5/loader-patches, -DPHASE3_CORE_MODE) copies the ring out of the module image with
 * kernel_copyout and ships it to the host collector; ps5/core_ring.py decodes it.  Plain constants and one struct, no
 * core includes.  tests/ps5_core_ring_host.py compiles this header together with the real core/include/lkl_core_abi.h and
 * core/host/host_log_layout.h and asserts every number below.
 *
 * Image offset 0 is `struct lkl_blob_header` (the loader places the core image at module_base; the header is first).
 */
#ifndef PS5_CORE_RING_LAYOUT_H
#define PS5_CORE_RING_LAYOUT_H

#define PS5_RING_HEADER_BYTES       0x130            /* sizeof(struct lkl_blob_header); read at least the first 0x200 */
#define PS5_RING_HDR_MAGIC          0x0045524F434C4B4CULL   /* "LKLCORE\0" at +0 */
#define PS5_RING_HDR_MAGIC_OFF      0x00
#define PS5_RING_HDR_VERSION_OFF    0x08             /* u32, LKL_CORE_ABI_VERSION == 1 */
#define PS5_RING_HDR_IMAGE_SIZE_OFF 0x20             /* u64 */
#define PS5_RING_HDR_TOTAL_SIZE_OFF 0x28             /* u64: bytes the core uses from module_base (ring lies inside) */
#define PS5_RING_HDR_LOG_OFF        0xc0             /* u64: image offset of struct lkl_log_ring */
#define PS5_RING_HDR_LOG_SIZE       0xc8             /* u64: sizeof(struct lkl_log_ring) == 0x40080 */

/* struct lkl_log_ring: u64 head; u64 reserved[15]; 2048 entries of 128 bytes {u64 seq; u16 len; char data[118]} */
#define PS5_RING_HEAD_OFF           0x00
#define PS5_RING_ENTRIES_OFF        0x80
#define PS5_RING_ENTRIES            2048
#define PS5_RING_ENTRY_BYTES        128
#define PS5_RING_ENTRY_SEQ          0x00
#define PS5_RING_ENTRY_LEN          0x08
#define PS5_RING_ENTRY_DATA         0x0a
#define PS5_RING_PAYLOAD            118
#define PS5_RING_BYTES              0x40080
#define PS5_RING_MAX_READ           0x100000         /* a loader reads at most 1 MiB, in chunks of at most 0x1000 */

#endif
