/* Host test of the loader's XOM guard (patch 9c, loader_xom_guard1060.inc) on a fake kernel: the guard must refuse with the PTE value when a text leaf still has XOTEXT set, pass when every checked leaf is
 * readable, fail closed when a leaf cannot be walked, and NEVER issue a kernel_copyout whose source lies inside kernel text. */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ps5/kernel.h>
#include "firmware_profile1060.h"
#include "kdlsym.h"
#include "paging.h"
#include "util.h"

const intptr_t KERNEL_ADDRESS_TEXT_BASE = (intptr_t)UINT64_C(0xffffffff9bc50000);
const intptr_t KERNEL_ADDRESS_DATA_BASE = (intptr_t)UINT64_C(0xffffffff9c910000);
const off_t KERNEL_OFFSET_PROC_P_VMSPACE = 0x200;
const off_t KERNEL_OFFSET_VMSPACE_VM_PMAP = 0x1d8;
#define TEXT ((uint64_t)KERNEL_ADDRESS_TEXT_BASE)
#define TEXT_BYTES 0xcc0000ull
static const uint64_t PROC = UINT64_C(0xffff800000010000), VM = UINT64_C(0xffff800000020000), PMAP = UINT64_C(0xffff800000030000);

static unsigned text_reads, flights, marks, notifies, walks;
static char last_mark[64], last_flight[64], last_notice[256];
static uint64_t mark_a, mark_b;
static int xo_all, walk_fail, nonpresent, vmspace_fail, hv_state;  /* hv_state: 0 defeat completed, 1 oracle absent, 2 armed (no resume), 3 AP failed, 4 DONE but armed, 5 r[5]!=0, 6 r[6]!=16, 7 r[7]!=16, 8 DONE with state garbage */
static uint64_t xo_only_va;                      /* when non-zero: only the leaf of this page is execute-only */

static void mark(const char *name, uint64_t a, uint64_t b) { snprintf(last_mark, sizeof(last_mark), "%s", name); mark_a = a; mark_b = b; ++marks; }
#define LOADER_MARK(name, a, b) mark((name), (uint64_t)(a), (uint64_t)(b))
void loader_preblob_flight(const char *stage, uint64_t detail) { (void)detail; snprintf(last_flight, sizeof(last_flight), "%s", stage); ++flights; }
void notifyf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_notice, sizeof(last_notice), fmt, ap);
    va_end(ap);
    ++notifies;
}
uint32_t kernel_get_fw_version(void) { return UINT32_C(0x10600006); }
intptr_t kernel_get_proc(pid_t pid) { return pid == 0 ? (intptr_t)PROC : 0; }

/* byepervisor's post-resume proof in the data cave (hv_1060.c check_results): oracle[8] at +0x440, stash[7] at +0x3400, armed state at +0x3000. */
static int cave_read(uint64_t addr, void *destination, size_t count)
{
    const uint64_t cave = TEXT + p3_fw_value(PS5_FW_LOADER_PROFILE_HV_PROOF_CAVE);
    uint64_t oracle[8] = { 0x454e544552454431ull, 0x31454b4952545356ull, 0, 0x444f4e452d415031ull, 0, 0, 16, 16 };
    uint64_t stash[7] = { 0, 0, 1, 16, 0, 16, 16 }, state = 0;
    if (hv_state == 1) memset(oracle, 0, sizeof(oracle));
    if (hv_state == 2) { oracle[3] = 0; state = 0x493950524f444152ull; }
    if (hv_state == 3) stash[6] = 15;
    if (hv_state == 4) state = 0x493950524f444152ull;
    if (hv_state == 5) oracle[5] = 1;
    if (hv_state == 6) oracle[6] = 15;
    if (hv_state == 7) oracle[7] = 15;
    if (hv_state == 8) state = 1;
    if (addr == cave + 0x440 && count == sizeof(oracle)) memcpy(destination, oracle, count);
    else if (addr == cave + 0x3400 && count == sizeof(stash)) memcpy(destination, stash, count);
    else if (addr == cave + 0x3000 && count == sizeof(state)) memcpy(destination, &state, count);
    else return -1;
    return 0;
}

int32_t kernel_copyout(intptr_t source, void *destination, size_t count)
{
    const uint64_t addr = (uint64_t)source;
    uint64_t value;
    if (addr >= TEXT && addr < TEXT + TEXT_BYTES) { ++text_reads; return -1; }      /* a text read must never be attempted */
    const uint64_t cave = TEXT + p3_fw_value(PS5_FW_LOADER_PROFILE_HV_PROOF_CAVE);
    if (addr >= cave && addr < cave + 0x4000) return cave_read(addr, destination, count);
    if (addr == PROC + ps5_fw_table_scalar(g_loader_fw_table, PS5_FW_KABI_OFFSET_PROC_P_VMSPACE)) { if (vmspace_fail) return -1; value = VM; }
    else if (addr == VM + ps5_fw_table_scalar(g_loader_fw_table, PS5_FW_HELPERS_VM_MAP_PMAP)) value = PMAP;
    else if (addr == PMAP + ps5_fw_table_scalar(g_loader_fw_table, PS5_FW_PS5_OFF_PMAP_PM_PML4)) value = UINT64_C(0xffff800000100000);
    else if (addr == PMAP + ps5_fw_table_scalar(g_loader_fw_table, PS5_FW_PS5_OFF_PMAP_PM_CR3)) value = UINT64_C(0x100000);
    else return -1;
    if (count != sizeof(value)) return -1;
    memcpy(destination, &value, count);
    return 0;
}

int find_mapping_leaf(uint64_t pmap, uint64_t address, uint64_t *leaf_address, uint64_t *leaf, unsigned *levels)
{
    ++walks;
    if (pmap != PMAP || walk_fail || address < TEXT || address >= TEXT + TEXT_BYTES) return -1;
    *leaf_address = address;
    *levels = 4;
    *leaf = nonpresent ? 0 : 3;
    if (xo_all || (xo_only_va && (address & ~0xfffull) == (xo_only_va & ~0xfffull))) *leaf |= FW1060_PAGE_XOTEXT;
    *leaf |= (address & ~0xfffull) & 0x000ffffffffff000ull;     /* a recognisable frame number */
    return 0;
}

#include "loader_xom_guard1060.inc"

static void reset(void)
{
    text_reads = flights = marks = notifies = walks = 0;
    last_mark[0] = last_flight[0] = last_notice[0] = 0;
    mark_a = mark_b = 0;
    xo_all = walk_fail = nonpresent = vmspace_fail = hv_state = 0;
    xo_only_va = 0;
}

int main(void)
{
    static uint8_t table[PS5_FW_TABLE_BYTES_MAX + 64];
    const char *path = getenv("PS5_FW_GOLDEN_TABLE");
    FILE *f = path ? fopen(path, "rb") : NULL;
    size_t size;
    assert(f);
    size = fread(table, 1, sizeof(table), f);
    fclose(f);
    assert(size > 64 && ps5_fw_table_validate(table, size) == 0);
    g_loader_fw_table = table;
    assert(fw1060_profile_bind(table, TEXT, (uint64_t)KERNEL_ADDRESS_DATA_BASE) == 0);
    assert(p3_fw_value(PS5_FW_PS5_CONST_KERNEL_TEXT_BYTES) == TEXT_BYTES);
    assert(p3_fw_value(PS5_FW_LOADER_PROFILE_HV_PROOF_CAVE) == 0x2AE3000ull);

    /* The user ordered this stop.  2026-12-25: "telling the user to bypervise is not telling them to reboot and is not covered by that rule and you just removed something I directly ordered be in place"
     * 1. XOM still active: refuse with the PTE, never read text, say so to the user */
    reset(); xo_all = 1;
    assert(loader_xom_guard(-1) == LOADER_XOM_STATUS_ACTIVE);
    assert(!strcmp(last_mark, "xom-guard-fail") && (mark_a & FW1060_PAGE_XOTEXT) && mark_b == TEXT);
    assert(!strcmp(last_flight, "xom-guard-fail") && notifies == 1 && strstr(last_notice, "hypervisor defeat (byepervisor) not run this boot"));
    assert(text_reads == 0);

    /* 2. text readable: pass, ack carries the first leaf, still no text read */
    reset();
    assert(loader_xom_guard(-1) == 0);
    assert(!strcmp(last_mark, "xom-guard-ok") && !(mark_a & FW1060_PAGE_XOTEXT) && (mark_a & FW1060_PAGE_PRESENT) && mark_b >= 3);
    assert(notifies == 0 && text_reads == 0);

    /* 3. a single stale page is enough to refuse: the last text page, and the CFI thunk page */
    reset(); xo_only_va = TEXT + TEXT_BYTES - 0x1000;
    assert(loader_xom_guard(-1) == LOADER_XOM_STATUS_ACTIVE && mark_b == TEXT + TEXT_BYTES - 0x1000 && text_reads == 0);
    reset(); xo_only_va = TEXT + g_fw1060_profile.cfi_pairs[0].thunk_offset;
    assert(loader_xom_guard(-1) == LOADER_XOM_STATUS_ACTIVE && text_reads == 0);

    /* 4. fail closed: a leaf that cannot be walked, is not present, or a pmap that cannot be found */
    reset(); walk_fail = 1;
    assert(loader_xom_guard(-1) == LOADER_XOM_STATUS_UNKNOWN && !strcmp(last_mark, "xom-guard-unreadable") && text_reads == 0);
    reset(); nonpresent = 1;
    assert(loader_xom_guard(-1) == LOADER_XOM_STATUS_UNKNOWN && !strcmp(last_mark, "xom-guard-unreadable") && text_reads == 0);
    reset(); vmspace_fail = 1;
    assert(loader_xom_guard(-1) == LOADER_XOM_STATUS_UNKNOWN && walks == 0 && text_reads == 0 && notifies == 1 && strstr(last_notice, "Run byepervisor, rest and resume"));

    /* 5. the diagnostic read of one address: readable page passes, execute-only or unreadable refuses (and marks) */
    reset();
    assert(loader_xom_text_ok(TEXT + 0x2b6a38) == 1 && marks == 0);
    reset(); xo_all = 1;
    assert(loader_xom_text_ok(TEXT + 0x2b6a38) == 0 && !strcmp(last_mark, "xom-guard-fail-address") && mark_b == TEXT + 0x2b6a38);
    reset(); walk_fail = 1;
    assert(loader_xom_text_ok(TEXT + 0x2b6a38) == 0);

    /* 5b. readable-looking PTEs are not enough: byepervisor must have completed its post-resume check (oracle DONE, 16/16 VMCBs, armed state cleared) */
    for (int s = 1; s <= 3; ++s) {
        reset(); hv_state = s;
        assert(loader_xom_guard(-1) == LOADER_XOM_STATUS_ACTIVE && !strcmp(last_mark, "xom-guard-hv-not-defeated"));
        assert(walks == 0 && text_reads == 0 && notifies == 1 && strstr(last_notice, "not completed this boot"));
    }

    /* 5c. DONE but state still ARMED: its own reason (run byepervisor again, no rest); other incomplete oracles keep the rest-and-resume text */
    reset(); hv_state = 4;
    assert(loader_xom_guard(-1) == LOADER_XOM_STATUS_ACTIVE && !strcmp(last_mark, "xom-guard-hv-cleanup-pending") && !strcmp(last_flight, "xom-guard-hv-cleanup-pending"));
    assert(walks == 0 && text_reads == 0 && notifies == 1 && strstr(last_notice, "Run byepervisor again (no rest needed)") && !strstr(last_notice, "rest and resume"));
    for (int s = 5; s <= 8; ++s) {
        reset(); hv_state = s;
        assert(loader_xom_guard(-1) == LOADER_XOM_STATUS_ACTIVE && !strcmp(last_mark, "xom-guard-hv-not-defeated"));
        assert(walks == 0 && text_reads == 0 && notifies == 1 && strstr(last_notice, "rest and resume") && !strstr(last_notice, "no rest needed"));
    }

    /* 6. the statuses cannot collide with the loader's existing ones */
    assert(LOADER_XOM_STATUS_ACTIVE == 75 && LOADER_XOM_STATUS_UNKNOWN == 76);
    puts("ps5-loader-xom-guard-host: PASS");
    return 0;
}
