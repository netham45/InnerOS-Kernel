/* ps5_cfi_fake_tu.c - the fake kernel of tests/ps5_cfi_fake.h as its own translation unit, for tests/ps5_shim_host.c (ROUTE stage): setup, and read-only views of the fake's physical memory. */
#include "ps5_cfi_fake.h"

void cfi_fake_setup(unsigned long long text)
{
    cfi_fake_rebase(text);
    build();
    ps5_cfi_set_env(&env);
}

void cfi_fake_unset(void)
{
    ps5_cfi_set_env(NULL);
}

/* 1 = the landing of route `id` holds `movabs rax, imm; jmp rax; int3...` (handler in *handler), 2 = 32 x int3, 0 = something else */
int cfi_fake_landing(unsigned id, unsigned long long *handler)
{
    const uint8_t *ld = phys + pa_of(ps5_cfi_route_specs[id].landing_offset);
    unsigned i;

    if (ld[0] == 0x48 && ld[1] == 0xb8 && ld[10] == 0xff && ld[11] == 0xe0) {
        memcpy(handler, ld + 2, 8);
        for (i = 12; i < 32; i++)
            if (ld[i] != 0xcc)
                return 0;
        return 1;
    }
    for (i = 0; i < 32; i++)
        if (ld[i] != 0xcc)
            return 0;
    return 2;
}

/* The landings' 2 MiB leaf is execute-only (stock) again: 1, else 0 */
int cfi_fake_mapping_stock(void)
{
    return entry_at(PD_PA + 8 * ((TEXT >> 21) & 0x1ff)) == HUGE_LEAF;
}

/* Corrupt the stock thunk of route `id` (not `e9`): the next install must refuse. */
void cfi_fake_break_thunk(unsigned id)
{
    phys[pa_of(ps5_cfi_route_specs[id].thunk_offset)] = 0xe8;
}
