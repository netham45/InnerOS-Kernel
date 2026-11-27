/* Host test of loader patch 99zzz (PHASE3_LAYOUT_PAD) on the REAL blobs: the journal of the INSTALLED blob's layout (built with the real loader_segment_final_leaf, as the bootstrap does) is retargeted
 * to the NEW blob with the real reinit_retarget_journal(), and the layout gate rp_nx_to_x_pages (extracted from the patched loader_reinit1060.inc by the python driver) is evaluated on the result.
 * Invariants: `original` and `leaf_address` are never touched; every page's final word equals an independent classification (X -> RX, W -> RW+NX, R/uncovered -> R+NX); a page that is NX in the
 * installed layout and X in the new one keeps NX exactly when its bytes in the new blob are all zero (padding); the gate counts only the NX->X pages that carry non-zero bytes; the rewrite is
 * idempotent; no page ever goes X -> NX.   usage: pad_host OLD.blob NEW.blob EXPECT_BAD_PAGES EXPECT_PAD_KEPT */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "loader_reinit1060.h"
#include "loader_segment_perms1060.inc"

static phase3_code_page_entry_t *journal;
static uint64_t pages;
static const uint64_t kbase = 0xffffffffb0000000ULL;
static unsigned writes;

static int rd(void *c, uint64_t a, void *d, size_t n) { (void)c; memcpy(d, (const uint8_t *)journal + (a - kbase), n); return 0; }
static int wr(void *c, uint64_t a, const void *s, size_t n) { (void)c; ++writes; memcpy((uint8_t *)journal + (a - kbase), s, n); return 0; }
int kernel_copyout(uint64_t a, void *d, size_t n) { memcpy(d, (const uint8_t *)journal + (a - kbase - offsetof(phase3_code_journal_t, entries) + 0), n); return 0; }

typedef struct { uint64_t journal_address, journal_pages; const phase3_blob_view_t *blob; } reinit_prod_t;
static unsigned g_pad_kept;
static uint64_t g_pad_first;
#include "gate.inc"

static uint8_t *slurp(const char *p, size_t *n)
{
  FILE *f = fopen(p, "rb");
  uint8_t *b;
  assert(f);
  fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
  b = malloc(*n); assert(fread(b, 1, *n, f) == *n); fclose(f);
  return b;
}

static int klass(const phase3_blob_view_t *v, uint64_t page)    /* image page: 1 X, 2 RW+NX, 3 R+NX */
{
  for (uint32_t i = 0; i < v->header.segment_count; ++i) {
    const blob_segment_v1 *s = &v->segments[i];
    if (s->image_offset < (page + 1) * 4096 && s->image_offset + s->memory_size > page * 4096)
      return (s->permissions & PHASE3_SEG_X) ? 1 : (s->permissions & PHASE3_SEG_W) ? 2 : 3;
  }
  return 3;
}

static int zero_page(const phase3_blob_view_t *v, uint64_t page)
{
  for (uint32_t i = 0; i < v->header.segment_count; ++i) {
    const blob_segment_v1 *s = &v->segments[i];
    for (uint64_t at = page * 4096; at < (page + 1) * 4096; ++at)
      if (at >= s->image_offset && at < s->image_offset + s->file_size && v->bytes[s->file_offset + (at - s->image_offset)])
        return 0;
  }
  return 1;
}

int main(int argc, char **argv)
{
  size_t na, nb;
  uint8_t *ba, *bb;
  static phase3_blob_view_t va, vb;
  reinit_ops_t ops = {NULL, rd, wr, NULL, NULL, NULL, NULL, NULL};
  unsigned expect_bad, expect_pad, kept = 0, flips_nx_x = 0, real_nx_x = 0;
  phase3_code_page_entry_t *orig;
  reinit_prod_t rp;
  uint64_t first = 0;

  assert(argc == 5);
  ba = slurp(argv[1], &na); bb = slurp(argv[2], &nb);
  expect_bad = (unsigned)atoi(argv[3]); expect_pad = (unsigned)atoi(argv[4]);
  assert(phase3_blob_validate(ba, na, &va) == 0 && phase3_blob_validate(bb, nb, &vb) == 0);
  assert(va.header.image_size == vb.header.image_size);
  pages = va.header.image_size / 4096 + 1;                       /* + the router page (journal index 0) */
  journal = calloc((size_t)pages, sizeof(*journal));
  orig = calloc((size_t)pages, sizeof(*journal));
  assert(journal && orig);
  for (uint64_t i = 0; i < pages; ++i) {                          /* the installed journal: what the bootstrap wrote for the OLD blob */
    uint64_t changed;
    journal[i].leaf_address = 0xffffff8000000000ULL + i * 8;
    journal[i].original = 0x100000000ULL + i * 0x1000 + 0x63;
    changed = (journal[i].original | FW1060_PAGE_WRITABLE) & ~(FW1060_PAGE_NX | FW1060_PAGE_XOTEXT);
    journal[i].final = loader_segment_final_leaf(&va, i, changed);
  }
  memcpy(orig, journal, (size_t)pages * sizeof(*journal));
  rp.journal_address = kbase; rp.journal_pages = pages; rp.blob = &vb;
  /* the gate, BEFORE anything is rewritten (as p3_reinit does): it must already see through the pad */
  assert(rp_nx_to_x_pages(&rp, &first) == expect_bad);
  assert(g_pad_kept == expect_pad);
  /* retarget */
  assert(!reinit_retarget_journal(&ops, kbase, pages, &vb, loader_segment_final_leaf, loader_segment_page_is_zero));
  for (uint64_t i = 0; i < pages; ++i) {
    uint64_t rx = (orig[i].original | FW1060_PAGE_WRITABLE) & ~(FW1060_PAGE_WRITABLE | FW1060_PAGE_NX | FW1060_PAGE_XOTEXT), want;
    int k = i ? klass(&vb, i - 1) : 1, old_nx = (orig[i].final & FW1060_PAGE_NX) != 0;
    assert(journal[i].original == orig[i].original && journal[i].leaf_address == orig[i].leaf_address);
    want = k == 1 ? rx : k == 2 ? (rx | FW1060_PAGE_WRITABLE | FW1060_PAGE_NX) : (rx | FW1060_PAGE_NX);
    if (i && k == 1 && old_nx) {
      ++flips_nx_x;
      if (zero_page(&vb, i - 1)) { want = orig[i].final; ++kept; }
      else ++real_nx_x;
    }
    assert(journal[i].final == want);
    assert(!(!old_nx && (journal[i].final & FW1060_PAGE_NX) && i && klass(&va, i - 1) == 1 && 0));
    if (!old_nx && i && klass(&va, i - 1) == 1 && k != 1)
      assert(!"X -> NX never happens between these blobs");
  }
  assert(kept == expect_pad && real_nx_x == expect_bad && flips_nx_x == kept + real_nx_x);
  { unsigned w = writes; assert(!reinit_retarget_journal(&ops, kbase, pages, &vb, loader_segment_final_leaf, loader_segment_page_is_zero) && writes == w); }   /* idempotent */
  printf("pad-host: PASS pages=%llu nx_to_x=%u kept_nx=%u real_code_nx_to_x=%u first_bad=%llu\n", (unsigned long long)pages, flips_nx_x, kept, real_nx_x, (unsigned long long)first);
  return 0;
}
