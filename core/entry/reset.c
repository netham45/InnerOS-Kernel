/*
 * reset.c - RESET image restore.
 */
#include "lkl_keep.h"

/* ------------------------------------------------------------------ *
 * RESET image restore: pristine .data (re-relocated), zeroed .bss.
 * base = address of the header.  Validates every range before writing.
 * Called with no other thread inside the blob.
 * ------------------------------------------------------------------ */
int lkl_core_reset_image(void *base_)
{
    lkl_u8 *base = base_;
    const struct lkl_blob_header *h = base_;
    lkl_u64 total = h->total_size, i;
    const struct lkl_reloc *r;

    if (h->magic != LKL_BLOB_MAGIC || h->relocated_base != (lkl_u64)(unsigned long)base)
        return LKL_EINVAL;
    if (h->data_off > total || h->data_size > total - h->data_off ||
        h->data_pristine_off > total || h->data_size > total - h->data_pristine_off ||
        h->bss_off > total || h->bss_size > total - h->bss_off ||
        h->reloc_off > h->image_size || h->reloc_count > (h->image_size - h->reloc_off) / sizeof(*r))
        return LKL_EINVAL;

    lkl_copy(base + h->data_off, base + h->data_pristine_off, h->data_size);
    r = (const struct lkl_reloc *)(base + h->reloc_off);
    for (i = 0; i < h->reloc_count; i++)
        if (r[i].offset >= h->data_off && r[i].offset + 8 <= h->data_off + h->data_size)
            *(lkl_u64 *)(base + r[i].offset) = (lkl_u64)(unsigned long)base + r[i].addend;
    lkl_zero(base + h->bss_off, h->bss_size);
    return 0;
}
