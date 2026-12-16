/*
 * core_host_ops_ps5_stubs.c - the lkl_target_* hooks core/host calls on the PS5 target (core/target/ps5/*), for tests/core_host_ops_host.py --target ps5.
 * The PS5 adapters themselves are tested by tests/ps5_host_layer_host.py over a Sony-semantics model; this file only lets the PORTABLE host layer (host.c, host_mem.c, host_stack.c,
 * host_str.c ...) link under -DLKL_TARGET_PS5=1 so the HALT/teardown host tests (host_fini, stack accounting, RAM release) also run with the PS5 granule/stack constants.
 * No donated RAM (lkl_target_ram_have = 0: the page allocator path is taken), no page-table pool guard (always allowed).
 */
#include <string.h>
#include "lkl_host.h"
#include "lkl_mem.h"

void *lkl_target_mem_cpy(void *dest, const void *src, unsigned long n) { return memcpy(dest, src, n); }
void *lkl_target_mem_move(void *dest, const void *src, unsigned long n) { return memmove(dest, src, n); }
void *lkl_target_mem_set(void *s, int c, unsigned long n) { return memset(s, c, n); }
int lkl_target_ram_have(unsigned long bytes) { (void)bytes; return 0; }
int lkl_target_ram_take(unsigned long bytes, struct lkl_ram_frame *f, unsigned long nframes) { (void)bytes; (void)f; (void)nframes; return -1; }
int lkl_target_ram_map(unsigned long long kva, unsigned long long off, unsigned long long bytes) { (void)kva; (void)off; (void)bytes; return -1; }
void lkl_target_ram_unmap(unsigned long long kva, unsigned long long bytes) { (void)kva; (void)bytes; }
int lkl_target_ram_direct(unsigned long bytes, unsigned long long *kva) { (void)bytes; (void)kva; return 1; }
void lkl_target_ram_revoke(void) {}
int lkl_target_ram_give_back(void) { return 0; }
void lkl_target_ram_unmap_done(void) {}
void lkl_target_ram_quiesce_begin(void) {}
int lkl_target_ram_quiesce(void) { return 0; }
void lkl_target_stats_line(void) {}
int lkl_target_pt_check_kva(unsigned long long kva, unsigned long long bytes, int leaf) { (void)kva; (void)bytes; (void)leaf; return 0; }
int lkl_target_kva_precheck(unsigned long long bytes) { (void)bytes; return 0; }
int lkl_target_kva_claim(unsigned long long bytes, unsigned *pages) { (void)bytes; *pages = 0; return 0; }
int lkl_target_pt_claim_kva(unsigned long long kva, unsigned long long bytes, int leaf, unsigned *pages) { (void)kva; (void)bytes; (void)leaf; *pages = 0; return 0; }
void lkl_target_pt_drop_kva(unsigned pages) { (void)pages; }
