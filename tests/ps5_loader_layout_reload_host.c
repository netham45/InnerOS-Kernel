/* Compiles the staged loader's real role collector, journal retargeter and
 * pmap_invalidate_4k handler. The fake kernel executes the generated handler
 * with an RX mapping and substitutes only the kernel entry's address. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "runtime_exec1060.h"
#include "loader_reinit1060.h"
#include "loader_segment_perms1060.inc"
#include "ps5/fw/table/ps5_fw_table.h"

#define TEMP_HANDLER_MAX 192U
#define KERNEL_ADDRESS_TEXT_BASE 0xffffffff80000000ULL
#define PAGES (0x4000000U / 0x1000U + 1U)
#define IMAGE 0xffffffffc0001000ULL
#define NX FW1060_PAGE_NX
#define W FW1060_PAGE_WRITABLE
static phase3_code_page_entry_t entries[PAGES];
static const uint64_t journal_address = 0xffffffffb0000000ULL;
static unsigned flush_count, run_count;
static uint64_t flush_first, flush_last, expected_next;
static const void *expected_pmap = (void *)0x12345000ULL;
fw1060_profile_t g_fw1060_profile;
static uint8_t golden_table[PS5_FW_TABLE_BYTES_MAX];
const void *g_loader_fw_table = golden_table;
static void bind_golden(void)
{
  const char *path = getenv("PS5_FW_GOLDEN_TABLE");
  FILE *file;
  long length;
  assert(path && (file = fopen(path, "rb")));
  assert(!fseek(file, 0, SEEK_END) && (length = ftell(file)) > 0);
  assert((size_t)length <= sizeof(golden_table));
  rewind(file);
  assert(fread(golden_table, 1, (size_t)length, file) == (size_t)length && !fclose(file));
  assert(!ps5_fw_table_validate(golden_table, (size_t)length));
  g_fw1060_profile.thread_retval0_offset =
      (uint32_t)ps5_fw_table_scalar(g_loader_fw_table, PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL);
}
static unsigned g_pad_kept;
static uint64_t g_pad_first;

static size_t append(uint8_t *out, size_t at, const void *in, size_t len)
{
  assert(at + len <= TEMP_HANDLER_MAX);
  memcpy(out + at, in, len);
  return at + len;
}
static int kernel_copyout(uint64_t a, void *d, size_t n)
{
  uint64_t base = journal_address + offsetof(phase3_code_journal_t, entries);
  assert(a >= base && a + n <= base + sizeof(entries));
  memcpy(d, (const uint8_t *)entries + (a - base), n);
  return 0;
}
static int p3phase(int client, const char *what, uint64_t a, uint64_t b)      /* the loader's progress line; nonzero = the client is gone */
{
  (void)client; (void)what; (void)a; (void)b;
  return 0;
}
static int rd(void *ctx, uint64_t a, void *d, size_t n)
{
  (void)ctx;
  return kernel_copyout(a, d, n);
}
static int wr(void *ctx, uint64_t a, const void *s, size_t n)
{
  uint64_t base = journal_address + offsetof(phase3_code_journal_t, entries);
  (void)ctx;
  assert(a >= base && a + n <= base + sizeof(entries));
  memcpy((uint8_t *)entries + (a - base), s, n);
  return 0;
}
#include "layout_prod.inc"
#include "layout_collect.inc"
#include "layout_handler.inc"

static void fake_invalidate(void *pmap, uint64_t va)
{
  assert(pmap == expected_pmap);
  assert(va == expected_next);
  if (!flush_count) flush_first = va;
  flush_last = va;
  expected_next += 0x1000;
  ++flush_count;
}
static int rp_run_handler(reinit_prod_t *rp, const uint8_t *bytes, size_t n)
{
  uint8_t *exec = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t td[0x1000];
  const uint64_t kernel_target = KERNEL_ADDRESS_TEXT_BASE +
      ps5_fw_table_scalar(g_loader_fw_table, PS5_FW_PS5_FUNC_PMAP_INVALIDATE_4K);
  uint64_t host_target = (uint64_t)(uintptr_t)&fake_invalidate;
  size_t at;
  int (*handler)(void *);
  (void)rp;
  assert(exec != MAP_FAILED && n < 0x1000);
  memcpy(exec, bytes, n);
  for (at = 0; at + 8 <= n; ++at) {
    uint64_t v;
    memcpy(&v, exec + at, 8);
    if (v == kernel_target) break;
  }
  assert(at + 8 <= n);
  memcpy(exec + at, &host_target, 8);
  assert(!mprotect(exec, 0x1000, PROT_READ | PROT_EXEC));
  memset(td, 0x55, sizeof(td));
  memcpy(&handler, &exec, sizeof(handler));
  assert(handler(td) == 0);
  { uint64_t retval; memcpy(&retval, td + g_fw1060_profile.thread_retval0_offset, 8); assert(!retval); }
  assert(!munmap(exec, 0x1000));
  ++run_count;
  return 0;
}
#include "layout_flush.inc"

static phase3_blob_view_t layout(uint64_t code_bytes)
{
  phase3_blob_view_t v = {0};
  assert((code_bytes & 0xfff) == 0 && code_bytes < 0x4000000ULL);
  v.header.image_size = 0x4000000ULL;
  v.header.segment_count = 2;
  v.bytes = calloc((size_t)code_bytes, 1);
  assert(v.bytes);
  v.size = (size_t)code_bytes;
  for (uint64_t at = 0; at < code_bytes; at += 0x1000)
    ((uint8_t *)v.bytes)[at] = 1;
  v.segments[0].image_offset = 0;
  v.segments[0].file_size = code_bytes;
  v.segments[0].memory_size = code_bytes;
  v.segments[0].permissions = PHASE3_SEG_R | PHASE3_SEG_X;
  v.segments[1].image_offset = code_bytes;
  v.segments[1].memory_size = v.header.image_size - code_bytes;
  v.segments[1].permissions = PHASE3_SEG_R | PHASE3_SEG_W;
  return v;
}
static void init_journal(const phase3_blob_view_t *v)
{
  for (uint64_t i = 0; i < PAGES; ++i) {
    uint64_t original = 0x123000ULL | W | NX;
    entries[i].original = original;
    entries[i].leaf_address = 0xffff800040000000ULL + i * 8;
    entries[i].final = loader_segment_final_leaf(v, i, original & ~(NX | FW1060_PAGE_XOTEXT));
  }
}
static const phase2_router_global_t router = {
  .code_size = (uint64_t)PAGES * 0x1000,
  .state_address = 0xffffffffb0000000ULL - PHASE3_JOURNAL_OFFSET,
  .state_size = PHASE3_JOURNAL_OFFSET + offsetof(phase3_code_journal_t, entries) + sizeof(entries),
};
static void transition(reinit_prod_t *rp, phase3_blob_view_t *v, uint64_t old, uint64_t next, int finalized)
{
  reinit_ops_t ops = {.read = rd, .write = wr};
  unsigned expect = finalized ? PAGES - 1 : (unsigned)((old > next ? old - next : next - old) / 0x1000);
  rp->blob = v;
  assert(rp_collect_role_changes(rp, &router, finalized) == 0);
  assert(rp->role_count == expect);
  assert(!reinit_retarget_journal(&ops, journal_address + offsetof(phase3_code_journal_t, entries),
                                  rp->journal_pages, v, loader_segment_final_leaf, loader_segment_page_is_zero));
  for (uint64_t i = 0; i < PAGES; ++i) {
    uint64_t want = loader_segment_final_leaf(v, i, (entries[i].original | W) & ~(NX | FW1060_PAGE_XOTEXT));
    assert(entries[i].final == want);
    assert((entries[i].final & W) == 0 || (entries[i].final & NX));
    assert(entries[i].original == (0x123000ULL | W | NX));
    assert(entries[i].leaf_address == 0xffff800040000000ULL + i * 8);
  }
  expected_next = finalized ? IMAGE : IMAGE + (old < next ? old : next);
  flush_count = run_count = 0;
  assert(!rp_flush_role_changes(rp, IMAGE));
  assert(flush_count == expect);
  if (expect && !finalized) {
    assert(flush_first == expected_next - (uint64_t)expect * 0x1000);
    assert(flush_last == IMAGE + (old > next ? old : next) - 0x1000);
    assert(run_count == 1);
  } else if (!expect) {
    assert(!run_count);
  }
}
int main(void)
{
  bind_golden();
  const uint64_t m13 = 13ULL << 20, m16 = 16ULL << 20, m20 = 20ULL << 20;
  phase3_blob_view_t a = layout(m13), b = layout(m16), c = layout(m13 + 0x3000), d = layout(m16 + 0x7000), e = layout(m20);
  phase3_blob_view_t ro = layout(m13), ro16 = layout(m16);
  ro.segments[1].permissions = ro16.segments[1].permissions = PHASE3_SEG_R;
  reinit_prod_t rp = {.pmap = (uint64_t)(uintptr_t)0x12345000ULL,
                      .journal_address = journal_address, .journal_pages = PAGES};
  init_journal(&a);
  transition(&rp, &b, m13, m16, 0);
  transition(&rp, &b, m16, m16, 0);
  transition(&rp, &e, m16, m20, 0);
  transition(&rp, &b, m20, m16, 0);
  transition(&rp, &a, m16, m13, 0);
  transition(&rp, &a, m13, m13, 0);
  transition(&rp, &c, m13, m13 + 0x3000, 0);
  transition(&rp, &d, m13 + 0x3000, m16 + 0x7000, 0);
  transition(&rp, &d, m16 + 0x7000, m16 + 0x7000, 1);
  init_journal(&ro);
  transition(&rp, &ro16, m13, m16, 0); /* execute -> read-only-data, and its reverse */
  transition(&rp, &ro, m16, m13, 0);
  init_journal(&ro);
  for (unsigned pass = 0; pass != 2; ++pass) {
    reinit_ops_t ops = {.read = rd, .write = wr};
    rp.blob = pass ? &ro : &a;
    assert(!rp_collect_role_changes(&rp, &router, 0));
    assert(rp.role_count == (0x4000000ULL - m13) / 0x1000);
    assert(!reinit_retarget_journal(&ops, journal_address + offsetof(phase3_code_journal_t, entries),
                                    rp.journal_pages, rp.blob, loader_segment_final_leaf,
                                    loader_segment_page_is_zero));
    expected_next = IMAGE + m13;
    flush_count = run_count = 0;
    assert(!rp_flush_role_changes(&rp, IMAGE));
    assert(flush_count == rp.role_count && run_count == 1);
    assert((entries[PAGES - 1].final & W) == (pass ? 0 : W));
    assert(entries[PAGES - 1].final & NX);
  }
  free((void *)a.bytes); free((void *)b.bytes); free((void *)c.bytes);
  free((void *)d.bytes); free((void *)e.bytes); free((void *)ro.bytes); free((void *)ro16.bytes);
  puts("layout-reload-host: PASS (13->16, 16->13, 16->20, 20->16, same->same, rodata, W-only, arbitrary pages, finalized recovery)");
  return 0;
}
