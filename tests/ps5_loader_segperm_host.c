/* Host test of the loader patch 30 permission function (loader_segment_perms1060.inc); no PS5 contact. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "loader_segment_perms1060.inc"

#define W FW1060_PAGE_WRITABLE
#define NX FW1060_PAGE_NX
#define XO FW1060_PAGE_XOTEXT

static phase3_blob_view_t view(unsigned count, const blob_segment_v1 *segments)
{
  phase3_blob_view_t v;
  memset(&v, 0, sizeof(v));
  v.header.segment_count = count;
  memcpy(v.segments, segments, count * sizeof(*segments));
  return v;
}

int main(void)
{
  /* The rwx PTE as loader_make_page_rwx leaves it: W set, NX/XOTEXT clear; accessed/dirty bits ride along. */
  const uint64_t changed = 1ULL | W | (3ULL << 5) | 0x123000ULL;
  const uint64_t rx = changed & ~(W | NX | XO);
  /* image-relative layout; code-block page k covers image bytes [(k-1)*0x1000, k*0x1000). */
  blob_segment_v1 seg[4] = {
    {.image_offset = 0x0000, .memory_size = 0x1000, .permissions = PHASE3_SEG_R | PHASE3_SEG_W},  /* header: page 1 */
    {.image_offset = 0x1000, .memory_size = 0x2800, .permissions = PHASE3_SEG_R | PHASE3_SEG_X},  /* text: pages 2-4 */
    {.image_offset = 0x4000, .memory_size = 0x1000, .permissions = PHASE3_SEG_R},                 /* rodata: page 5 */
    {.image_offset = 0x5000, .memory_size = 0x1800, .permissions = PHASE3_SEG_R | PHASE3_SEG_W},  /* data/bss: 6-7 */
  };
  phase3_blob_view_t v = view(4, seg);
  g_loader_segment_view = &v; /* the loader sets this before the journal; here only to reference it */
  assert(loader_segment_final_leaf(&v, 0, changed) == rx);               /* router page: always RX */
  assert(loader_segment_final_leaf(&v, 1, changed) == (rx | W | NX));    /* RW + NX */
  for (uint64_t i = 2; i <= 4; ++i)
    assert(loader_segment_final_leaf(&v, i, changed) == rx);             /* RX */
  assert(loader_segment_final_leaf(&v, 5, changed) == (rx | NX));        /* R + NX, never W */
  assert((loader_segment_final_leaf(&v, 5, changed) & W) == 0);
  assert(loader_segment_final_leaf(&v, 6, changed) == (rx | W | NX));
  assert(loader_segment_final_leaf(&v, 7, changed) == (rx | W | NX));
  assert(loader_segment_final_leaf(&v, 100, changed) == (rx | NX));      /* uncovered: R + NX */
  assert(loader_segment_final_leaf(NULL, 9, changed) == rx);             /* no view: stock RX everywhere */
  /* XOTEXT never survives, whatever the input PTE carried */
  for (uint64_t i = 0; i <= 8; ++i)
    assert((loader_segment_final_leaf(&v, i, changed | XO | NX) & XO) == 0);
  /* one 4 KiB page straddling text end and rodata start takes the first matching segment (validator forbids mixing) */
  blob_segment_v1 one[1] = {{.image_offset = 0, .memory_size = 0x1000, .permissions = PHASE3_SEG_R | PHASE3_SEG_X}};
  phase3_blob_view_t rx_only = view(1, one);
  assert(loader_segment_final_leaf(&rx_only, 1, changed) == rx);
  printf("segperm-host: PASS\n");
  return 0;
}
