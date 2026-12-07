/* Compile the actual patched cache loader and profile against fake kernel memory. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ps5/kernel.h>
#include "firmware_profile1060.h"
#include "kdlsym.h"
#include "paging.h"

const intptr_t KERNEL_ADDRESS_TEXT_BASE = (intptr_t)UINT64_C(0xffffffff9bc50000);
const intptr_t KERNEL_ADDRESS_DATA_BASE = (intptr_t)UINT64_C(0xffffffff9c910000);
const off_t KERNEL_OFFSET_PROC_P_VMSPACE = 0x200;
const off_t KERNEL_OFFSET_VMSPACE_VM_PMAP = 0x1d8;
static const uint64_t PROC = UINT64_C(0xffff800000010000);
static const uint64_t VM = UINT64_C(0xffff800000020000);
static const uint64_t PMAP = UINT64_C(0xffff800000030000);
static const char build[] = "r222754/releases/10.60 Jan 16 2025 02:17:16";
static int corrupt_build;
static int executable_page, outside_image, kernel_page_reads;
uint32_t kernel_get_fw_version(void) { return UINT32_C(0x10600006); }
intptr_t kernel_get_proc(pid_t pid) { return pid == 0 ? (intptr_t)PROC : 0; }
int find_mapping_leaf(uint64_t pmap, uint64_t address, uint64_t *leaf_address,
                      uint64_t *leaf, unsigned *levels)
{
    if (pmap != PMAP || address != (uint64_t)KERNEL_ADDRESS_TEXT_BASE +
            (outside_image ? 0x5000000 : 0x8000))
        return -1;
    *leaf_address = address;
    *leaf = 3 | (executable_page ? 0 : FW1060_PAGE_NX);
    *levels = 4;
    return 0;
}
int32_t kernel_copyout(intptr_t source, void *destination, size_t count)
{
    uint64_t addr = (uint64_t)source, value;
    if (addr == PROC + (uint64_t)KERNEL_OFFSET_PROC_P_VMSPACE) value = VM;
    else if (addr == VM + (uint64_t)KERNEL_OFFSET_VMSPACE_VM_PMAP) value = PMAP;
    else if (addr == PMAP + 0x20) value = UINT64_C(0xffff800000100000);
    else if (addr == PMAP + 0x28) value = UINT64_C(0x100000);
    else if (addr == (uint64_t)KERNEL_ADDRESS_TEXT_BASE +
                     (outside_image ? 0x5000000 : 0x8000) && count == 4096) {
        kernel_page_reads++;
        if (executable_page) return -1; /* an XO text read must never be attempted */
        memset(destination, 0, count);
        memcpy((uint8_t *)destination + 32, build, sizeof(build));
        if (corrupt_build) ((uint8_t *)destination)[32] = 'x';
        return 0;
    } else return -1;
    if (count != sizeof(value)) return -1;
    memcpy(destination, &value, count);
    return 0;
}
int loader_fw_table_open(uint32_t, uint32_t, uint8_t **, size_t *);
int main(int argc, char **argv)
{
    uint8_t *table = NULL;
    size_t size = 0;
    int result;
    assert(argc == 2);
    corrupt_build = !strcmp(argv[1], "wrong-kernel-build");
    executable_page = !strcmp(argv[1], "exec-only");
    outside_image = !strcmp(argv[1], "outside-image");
    result = loader_fw_table_open(kernel_get_fw_version(), UINT32_C(0x840f80), &table, &size);
    if (strcmp(argv[1], "valid") == 0) {
        assert(!result && table && size <= PS5_FW_TABLE_BYTES_MAX);
        assert(ps5_fw_table_validate(table, size) == 0);
        assert(p3_fw_value(PS5_FW_LOADER_PROFILE_CPU_COUNT) == 16);
        assert(g_fw1060_profile.syscall_count == 734);
        assert(g_fw1060_profile.td_proc_offset == 8);
        assert(g_fw1060_profile.sy_thrcnt_offset == 44);
        assert(g_fw1060_profile.sy_thrcnt_static == 1);
        assert(g_fw1060_profile.sysent_offset == 0x1ad120);
        assert(g_fw1060_profile.sysentvec_offset == 0xdba6d8);
        assert(g_fw1060_profile.cfi_pairs[0].thunk_offset == 0x2b5a30);
        for (unsigned i = 0; i < FW1060_CFI_PAIR_COUNT; i++)
            assert(!fw1060_verify_cfi_pair(&g_fw1060_profile.cfi_pairs[i],
                  g_fw1060_profile.cfi_pairs[i].thunk_bytes,
                  g_fw1060_profile.cfi_pairs[i].landing_bytes));
        free(table);
    } else assert(result && !table);
    if (executable_page || outside_image) assert(kernel_page_reads == 0);
    puts("ps5-fw-loader-host: PASS");
    return 0;
}
