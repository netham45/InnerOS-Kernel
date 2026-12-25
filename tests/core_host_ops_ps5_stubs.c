/*
 * core_host_ops_ps5_stubs.c - the lkl_target_* hooks core/host calls on the PS5 target (core/target/ps5/*), for tests/core_host_ops_host.py --target ps5.
 * The PS5 adapters themselves are tested by tests/ps5_host_layer_host.py over a Sony-semantics model; this file only lets the PORTABLE host layer (host.c, host_mem.c, host_stack.c,
 * host_str.c ...) link under -DLKL_TARGET_PS5=1 so the HALT/teardown host tests (host_fini, stack accounting, RAM release) also run with the PS5 granule/stack constants.
 * No donated RAM unless a test sets stub_donated (lkl_target_ram_have = 0: the page allocator path is taken), no page-table pool guard (always allowed).
 */
#include <string.h>
#include <stdint.h>
#include <sys/mman.h>
#include "lkl_host.h"
#include "lkl_mem.h"

void *lkl_target_mem_cpy(void *dest, const void *src, unsigned long n) { return memcpy(dest, src, n); }
void *lkl_target_mem_move(void *dest, const void *src, unsigned long n) { return memmove(dest, src, n); }
void *lkl_target_mem_set(void *s, int c, unsigned long n) { return memset(s, c, n); }
int stub_donated;
int lkl_target_ram_have(unsigned long bytes) { (void)bytes; return stub_donated; }
void lkl_target_ram_frames(struct lkl_ram_frame *f, unsigned long nframes)
{
    unsigned long i;

    for (i = 0; i < nframes; i++) {
        f[i].pa = i * 4096ull;
        f[i].page = 0;
    }
}
int lkl_target_ram_take(unsigned long bytes, struct lkl_ram_frame *f, unsigned long nframes)
{
    (void)bytes;
    if (!stub_donated)
        return -1;
    if (f != NULL)
        lkl_target_ram_frames(f, nframes);
    return 0;
}
unsigned long long lkl_target_ram_base(void) { return 0; }
int lkl_target_ram_map(unsigned long long kva, unsigned long long off, unsigned long long bytes) { (void)kva; (void)off; (void)bytes; return -1; }
void lkl_target_ram_unmap(unsigned long long kva, unsigned long long bytes) { (void)kva; (void)bytes; }
int lkl_target_ram_direct(unsigned long bytes, unsigned long long *kva) { (void)bytes; (void)kva; return 1; }
void lkl_target_ram_revoke(void) {}
int lkl_target_ram_give_back(void) { return 0; }
/* The spare region (tests/core_host_ops_host.c test_spare_buffers): none until the test offers one; "physical" addresses are offsets into the donation the test pretends to have. */
unsigned long long stub_spare_pa, stub_spare_bytes, stub_spare_mapped;
int lkl_target_spare_region(unsigned long long *pa, unsigned long long *bytes)
{
    *pa = stub_spare_pa;
    *bytes = stub_spare_bytes;
    return stub_spare_bytes != 0;
}
int lkl_target_spare_map(unsigned long long kva, unsigned long long pa, unsigned long long bytes)
{
    if (pa < stub_spare_pa || pa + bytes > stub_spare_pa + stub_spare_bytes || mprotect((void *)(uintptr_t)kva, bytes, PROT_READ | PROT_WRITE) != 0)
        return -1;
    stub_spare_mapped += bytes;
    return 0;
}
void lkl_target_spare_unmap(unsigned long long kva, unsigned long long bytes)
{
    (void)mprotect((void *)(uintptr_t)kva, bytes, PROT_NONE);
    stub_spare_mapped -= bytes;
}
void lkl_target_ram_unmap_done(void) {}
void lkl_target_ram_quiesce_begin(void) {}
int lkl_target_ram_quiesce(void) { return 0; }
void lkl_target_stats_line(void) {}
