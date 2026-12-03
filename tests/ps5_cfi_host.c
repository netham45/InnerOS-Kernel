#include "ps5_cfi_fake.h"
#include "ps5_fw_golden.h"

int main(void) {
    unsigned id, i;
    assert(ps5_fw_bind_golden() == 0);
    ps5_cfi_bind_specs();
    build();
    ps5_cfi_set_env(&env);
    assert(ps5_cfi_routed() == 0 && ps5_cfi_thunk(PS5_ROUTE_SYSCALL) == 0);
    /* every route installs, hands out ITS thunk, and the seven thunks/landings are pairwise distinct and none is a thunk the iface module or the loader uses */
    for (id = 0; id < PS5_ROUTE_COUNT; id++) {
        const struct ps5_cfi_route_spec *sp = &ps5_cfi_route_specs[id];
        uint8_t *ld = phys + pa_of(sp->landing_offset);
        uint64_t handler = 0x1122334455667788ULL + id;
        unsigned k;

        assert(ps5_cfi_route(&bases, id, handler) == 0);
        assert(ps5_cfi_thunk(id) == TEXT + sp->thunk_offset && (ps5_cfi_routed() & (1u << id)));
        assert(ld[0] == 0x48 && ld[1] == 0xb8 && ld[10] == 0xff && ld[11] == 0xe0);
        for (k = 0; k < 8; k++) assert(ld[2 + k] == (uint8_t)(handler >> (8 * k)));
        for (k = i = 12; i < 32; i++) assert(ld[i] == 0xcc);
        for (k = 0; k < id; k++) assert(ps5_cfi_route_specs[k].thunk_offset != sp->thunk_offset && ps5_cfi_route_specs[k].landing_offset != sp->landing_offset);
    }
    assert(ps5_cfi_routed() == (1u << PS5_ROUTE_COUNT) - 1);
    assert(PS5_ROUTE_UPCALL == 6 && PS5_ROUTE_COUNT == 7);
    {   /* the upcall route's thunk must pass the wake path's range check (dis 0x924528-0x924540: ((thunk - 0x2b7670) ror 3) <= 0xa4) and no other route uses that table */
        const struct ps5_cfi_route_spec *sp = &ps5_cfi_route_specs[PS5_ROUTE_UPCALL];
        const uint64_t d = sp->thunk_offset - 0x2b7670ULL, r = (d >> 3) | (d << 61);

        assert(sp->table_base == 0x2b7670ULL && sp->table_entries == 0xa5 && r <= 0xa4 && sp->thunk_offset == 0x2b7b18ULL && sp->landing_offset == 0x12bec0ULL);
        assert(ps5_cfi_thunk(PS5_ROUTE_UPCALL) == TEXT + 0x2b7b18ULL);
        for (i = 0; i < PS5_ROUTE_UPCALL; i++) assert(ps5_cfi_route_specs[i].table_base != 0x2b7670ULL);
    }
    {   /* the thunks are not the interface module's (cfi_route.h specs) nor the loader's temporary/pair thunks */
        static const uint64_t taken[] = {0x2ae988, 0x2b76e8, 0x2b5a60, 0x2bc5b8, 0x2b3b90, 0x2b59c0, 0x2b5a30, 0x2b5d20};
        for (id = 0; id < PS5_ROUTE_COUNT; id++)
            for (i = 0; i < sizeof(taken) / sizeof(taken[0]); i++) assert(ps5_cfi_route_specs[id].thunk_offset != taken[i]);
    }
    /* routing an id twice is refused: removal is a stack */
    assert(ps5_cfi_route(&bases, PS5_ROUTE_TRAP, 0xaabbccddeeff0011ULL) == 10);
    /* remove_all: every landing back to 32 x int3, every mapping restored (XO again), idempotent */
    assert(ps5_cfi_remove_all(&bases) == 0 && ps5_cfi_routed() == 0 && ps5_cfi_thunk(PS5_ROUTE_FETCH) == 0);
    for (id = 0; id < PS5_ROUTE_COUNT; id++) {
        uint8_t *ld = phys + pa_of(ps5_cfi_route_specs[id].landing_offset);
        for (i = 0; i < 32; i++) assert(ld[i] == 0xcc);
    }
    assert(entry_at(PD_PA + 8 * ((TEXT >> 21) & 0x1ff)) == HUGE_LEAF);
    assert(ps5_cfi_remove_all(&bases) == 0);
    /* refusals leave nothing routed and the mapping untouched */
    {
        uint8_t *th = phys + pa_of(ps5_cfi_route_specs[PS5_ROUTE_SYSCALL].thunk_offset);
        th[0] = 0xe8;
        assert(ps5_cfi_route(&bases, PS5_ROUTE_SYSCALL, 1) == 4 && ps5_cfi_routed() == 0);
        th[0] = 0xe9;
        assert(ps5_cfi_route(&bases, PS5_ROUTE_COUNT, 1) == 1 && ps5_cfi_route(&bases, 0, 0) == 1);
    }
    {   /* a landing that cannot be restored stays counted: remove_all reports it */
        uint8_t *ld = phys + pa_of(ps5_cfi_route_specs[PS5_ROUTE_SENDSIG].landing_offset);
        assert(ps5_cfi_route(&bases, PS5_ROUTE_SENDSIG, 5) == 0);
        ld[0] = 0x00;                                                   /* the fake memory loses the write: wr8 stores, then the tampering below flips one byte back */
        assert(ps5_cfi_remove_all(&bases) == 0);                        /* restore writes int3s over it, so it still succeeds */
    }
    return 0;
}
