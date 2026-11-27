#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct iface_context {
    uint32_t abi_version, size;
    uint64_t generation, module_base, image_size, allowed_operations;
};
int iface_init(struct iface_context *, uintptr_t, void *);
int iface_dispatch(struct iface_context *, unsigned, void *, const uint64_t *);

int main(void)
{
    struct iface_context ctx = {1, sizeof(ctx), 0x0000000300000001ULL, 0, 0, 4};
    uint64_t thread[0x1200 / sizeof(uint64_t)] = {0};
    uint64_t args[6] = {2, 0, 0, 0, 0, 0};
    uint64_t result;
    if (iface_init(&ctx, 0, NULL) || iface_dispatch(&ctx, 2, thread, args))
        return 1;
    result = thread[0x408 / 8];
    if (result != (0x4946410000000000ULL | 3ULL << 32 | 1ULL)) {
        fprintf(stderr, "unbound ID falsely counted as implemented: %llx\n",
                (unsigned long long)result);
        return 2;
    }
    args[2] = PS5_NANOUPTIME_INDEX;
    if (iface_dispatch(&ctx, 2, thread, args) ||
        thread[0x408 / 8] != (0x4946410000000000ULL | 2ULL << 32 | 1ULL << 16 | 1ULL))
        return 3;
    args[2] = PS5_SYMBOL_HZ_INDEX;
    args[1] = 0xffff000000000000ULL;
    if (iface_dispatch(&ctx, 2, thread, args) ||
        thread[0x408 / 8] != (0x4946410000000000ULL | 2ULL << 32 | 1ULL << 16 | 1ULL))
        return 5;
    args[2] = PS5_LAYOUT_PROC_PID_INDEX;
    args[4] = 1234; /* independent user PID; an absent kernel proc must fail safely */
    if (iface_dispatch(&ctx, 2, thread, args) ||
        thread[0x408 / 8] != (0x4946410000000000ULL | 2ULL << 32 |
                             1ULL << 16 | 1ULL))
        return 6;
    args[2] = PS5_LAYOUT_THREAD_FRAME_INDEX;
    if (iface_dispatch(&ctx, 2, thread, args) ||
        thread[0x408 / 8] != (0x4946410000000000ULL | 2ULL << 32 |
                             1ULL << 16 | 1ULL))
        return 7;
    ctx.generation = 0;
    if (iface_dispatch(&ctx, 2, thread, args) != 22) return 4;
    puts("PS5 interface ABI host checks: unbound=NOT_IMPLEMENTED failure, invalid live-object=FAIL without dereference, missing TEXT/DATA bases=FAIL, wrong generation=EINVAL");
    return 0;
}
