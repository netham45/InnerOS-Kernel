/* Host test of reinit_retarget_journal() (loader patch 60 + segment permissions): the journal's per-page `final` word is
 * rewritten for a new blob's segment layout; `original` and `leaf_address` are never touched; unchanged words are not
 * written; failures are reported. No PS5 contact. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "loader_reinit1060.h"

#define PAGES 16
static phase3_code_page_entry_t journal[PAGES];
static unsigned writes, fail_write_at, fail_read_at, reads;
static const uint64_t kbase = 0xffffffffb0000000ULL;

static int rd(void *c, uint64_t a, void *d, size_t n)
{
  (void)c;
  if (fail_read_at && ++reads >= fail_read_at)
    return -1;
  memcpy(d, (const uint8_t *)journal + (a - kbase), n);
  return 0;
}

static int wr(void *c, uint64_t a, const void *s, size_t n)
{
  (void)c;
  if (fail_write_at && ++writes >= fail_write_at)
    return -1;
  if (!fail_write_at)
    ++writes;
  memcpy((uint8_t *)journal + (a - kbase), s, n);
  return 0;
}

/* all-RX image (iface module): every page RX */
static uint64_t leaf_rx(const phase3_blob_view_t *b, uint64_t i, uint64_t changed)
{
  (void)b; (void)i;
  return changed & ~(FW1060_PAGE_WRITABLE | FW1060_PAGE_NX | FW1060_PAGE_XOTEXT);
}

/* core-like: page 0 and pages 1-4 RX, 5-9 RW+NX, rest R+NX */
static uint64_t leaf_core(const phase3_blob_view_t *b, uint64_t i, uint64_t changed)
{
  const uint64_t rx = leaf_rx(b, i, changed);
  if (i <= 4)
    return rx;
  if (i <= 9)
    return rx | FW1060_PAGE_WRITABLE | FW1060_PAGE_NX;
  return rx | FW1060_PAGE_NX;
}

int main(void)
{
  const reinit_ops_t ops = {NULL, rd, wr, NULL, NULL, NULL, NULL, NULL};
  phase3_code_page_entry_t before[PAGES];
  for (unsigned i = 0; i < PAGES; ++i) {
    journal[i].leaf_address = 0xffffffffc0000000ULL + i * 8;
    journal[i].original = 0x8000000000000063ULL | ((uint64_t)i << 12) | FW1060_PAGE_NX;   /* original non-executable-ish */
    journal[i].final = leaf_rx(NULL, i, (journal[i].original | FW1060_PAGE_WRITABLE) & ~(FW1060_PAGE_NX | FW1060_PAGE_XOTEXT));
  }
  memcpy(before, journal, sizeof(journal));
  /* same layout: nothing is written */
  writes = 0;
  assert(!reinit_retarget_journal(&ops, kbase, PAGES, NULL, leaf_rx));
  assert(writes == 0 && !memcmp(before, journal, sizeof(journal)));
  /* different layout: exactly pages 5..15 change (page 0..4 stay RX), only `final` differs */
  writes = 0;
  assert(!reinit_retarget_journal(&ops, kbase, PAGES, NULL, leaf_core));
  assert(writes == 11);
  for (unsigned i = 0; i < PAGES; ++i) {
    assert(journal[i].leaf_address == before[i].leaf_address && journal[i].original == before[i].original);
    const uint64_t changed = (before[i].original | FW1060_PAGE_WRITABLE) & ~(FW1060_PAGE_NX | FW1060_PAGE_XOTEXT);
    assert(journal[i].final == leaf_core(NULL, i, changed));
  }
  assert(journal[7].final & FW1060_PAGE_WRITABLE && journal[7].final & FW1060_PAGE_NX);
  assert(!(journal[2].final & (FW1060_PAGE_WRITABLE | FW1060_PAGE_NX)));
  /* idempotent */
  writes = 0;
  assert(!reinit_retarget_journal(&ops, kbase, PAGES, NULL, leaf_core) && writes == 0);
  /* and back to all-RX */
  assert(!reinit_retarget_journal(&ops, kbase, PAGES, NULL, leaf_rx) && !memcmp(before, journal, sizeof(journal)));
  /* failures are reported, and a retry after a failure converges */
  fail_write_at = 3;
  writes = 0;
  assert(reinit_retarget_journal(&ops, kbase, PAGES, NULL, leaf_core) == -1);
  fail_write_at = 0;
  assert(!reinit_retarget_journal(&ops, kbase, PAGES, NULL, leaf_core));
  assert(journal[15].final & FW1060_PAGE_NX);
  fail_read_at = 4;
  reads = 0;
  assert(reinit_retarget_journal(&ops, kbase, PAGES, NULL, leaf_rx) == -1);
  printf("retarget-host: PASS\n");
  return 0;
}
