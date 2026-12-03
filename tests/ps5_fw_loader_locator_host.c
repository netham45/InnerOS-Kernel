/* Exercise the actual boot-keyed file locator against fake kernel records. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "phase2_router1060.h"
#include "phase3_module1060.h"
#define PHASE3_MODULE_OFFSET 0x600ULL

static const uint64_t scratch = UINT64_C(0xffff800000040000);
static const uint64_t global_address = UINT64_C(0xffff800000050000);
static const uint64_t state_address = UINT64_C(0xffff800000060000);
const intptr_t KERNEL_ADDRESS_TEXT_BASE = (intptr_t)UINT64_C(0xffffffff9bc50000);
static phase2_locator_t kernel_locator;
static phase2_router_global_t kernel_global;
static phase3_module_state_t kernel_module;
static long boot_seconds = 12345678;
static unsigned reads;
int sysctlbyname(const char *name, void *data, size_t *n, const void *new_value, size_t new_size)
{
    struct timeval t = {.tv_sec = boot_seconds, .tv_usec = 4387};
    assert(!strcmp(name, "kern.boottime") && !new_value && !new_size);
    if (*n < sizeof(t)) return -1;
    memcpy(data, &t, sizeof(t)); *n = sizeof(t);
    return 0;
}
int32_t kernel_copyout(intptr_t source, void *destination, size_t count)
{
    uint64_t address = (uint64_t)source;
    ++reads;
    if (address == scratch + PHASE2_LOCATOR_OFFSET && count == sizeof(kernel_locator))
        memcpy(destination, &kernel_locator, count);
    else if (address == global_address && count == sizeof(kernel_global))
        memcpy(destination, &kernel_global, count);
    else if (address == state_address + PHASE3_MODULE_OFFSET && count == sizeof(kernel_module))
        memcpy(destination, &kernel_module, count);
    else return -1;
    return 0;
}
#include "loader_fw_locator1060.inc"

int main(void)
{
    uint64_t candidate = 0;
    phase2_locator_t found = {0};
    assert(loader_fw_locator_read(&candidate, &found) == 0 && reads == 0);
    kernel_locator.magic = PHASE2_LOCATOR_MAGIC;
    kernel_locator.generation = PHASE2_GENERATION;
    kernel_locator.global_address = global_address;
    kernel_locator.global_size = PHASE2_STATE_SIZE;
    kernel_locator.checksum = phase2_locator_checksum(&kernel_locator);
    kernel_global.magic = PHASE2_GLOBAL_MAGIC;
    kernel_global.generation = PHASE2_GENERATION;
    kernel_global.code_address = UINT64_C(0xffff800000070000);
    kernel_global.code_size = PHASE2_CODE_SIZE;
    kernel_global.state_address = state_address;
    kernel_global.state_size = PHASE2_STATE_SIZE;
    kernel_global.clone_address = UINT64_C(0xffff800000080000);
    kernel_global.clone_size = PHASE2_CLONE_SIZE;
    kernel_global.owner_magic = PHASE2_OWNER_MAGIC;
    kernel_global.state = PHASE2_ROUTER_LIVE;
    kernel_global.immutable_checksum = phase2_global_immutable_checksum(&kernel_global);
    kernel_module.magic = UINT64_C(0x33454c55444f4d50);
    kernel_module.generation = PHASE3_GENERATION;
    kernel_module.context.scratch_base = scratch;
    kernel_module.context.scratch_size = 0x1a000;
    assert(loader_fw_locator_write(scratch, &kernel_locator) == 0);
    assert(loader_fw_locator_read(&candidate, &found) == 1 && candidate == scratch);
    assert(!memcmp(&found, &kernel_locator, sizeof(found)));
    reads = 0; boot_seconds++;
    assert(loader_fw_locator_read(&candidate, &found) == 0 && reads == 0);
    boot_seconds--;
    kernel_module.generation++;
    assert(loader_fw_locator_read(&candidate, &found) == 0);
    kernel_module.generation--;
    kernel_locator.checksum ^= 1;
    assert(loader_fw_locator_read(&candidate, &found) == 0);
    kernel_locator.checksum ^= 1;
    assert(loader_fw_locator_read(&candidate, &found) == 1);
    assert(!unlink(PHASE3_FW_LOCATOR_PATH));
    puts("ps5-fw-loader-locator-host: PASS");
    return 0;
}
