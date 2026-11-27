/*
 * blob_header.c - the blob header, at image offset 0 (section .lkl_header).
 * Static fields only: no pointers (the header is never relocated).  The packer
 * (core/build/pack.py) patches the layout fields (sizes, offsets, entry
 * offsets); the core writes relocated_base once the image has been relocated.
 */
#include "lkl_keep.h"
#include "lkl_target.h"

#ifndef LKL_CORE_TEST
#define LKL_CORE_TEST 0
#endif

/* entry.S hardcodes these offsets. */
_Static_assert(__builtin_offsetof(struct lkl_blob_header, magic) == 0, "H_MAGIC");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, version) == 8, "H_VERSION");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, image_size) == 32, "H_IMAGE_SIZE");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, total_size) == 40, "H_TOTAL_SIZE");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, reloc_off) == 112, "H_RELOC_OFF");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, reloc_count) == 120, "H_RELOC_COUNT");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, relocated_base) == 152, "H_RELOCATED");
_Static_assert(sizeof(struct lkl_blob_header) <= 512, "entry.S HDR_MIN is 512");
_Static_assert(LKL_BLOB_ALIGN == 16384u && LKL_CORE_ABI_VERSION == 1u, "entry.S constants");
_Static_assert(LKL_BLOB_MAGIC == 0x0045524F434C4B4CULL, "entry.S magic");

struct lkl_blob_header lkl_blob_header
    __attribute__((section(".lkl_header"), visibility("hidden"), used, aligned(LKL_BLOB_ALIGN))) = {
    .magic = LKL_BLOB_MAGIC,
    .version = LKL_CORE_ABI_VERSION,
    .size = sizeof(struct lkl_blob_header),
    .flags = LKL_CORE_TEST ? LKL_BLOB_F_CORE_TEST : 0,
    .kimports_version = LKL_KIMPORTS_VERSION,
    .kabi_version = LKL_KABI_VERSION,
    .align = LKL_TARGET_BLOB_ALIGN,
};
