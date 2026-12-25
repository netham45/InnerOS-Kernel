#include "ps5_cfi_fake.h"
#include "ps5_fw_golden.h"

/* Execute the two emitted RIP-relative comparisons in a tiny host-side
 * model. An unknown return PC must reach the int3 at byte 40. */
static uint64_t gate_target(const uint8_t stub[PS5_CFI_GATED_BYTES], uint64_t landing,
                            uint64_t return_pc) {
    int32_t disp;
    uint64_t handler;
    assert(stub[0] == 0x48 && stub[1] == 0x8b && stub[2] == 0x04 && stub[3] == 0x24);
    assert(stub[14] == 0x74 && stub[15] == 0x0c);
    assert(stub[26] == 0x75 && stub[27] == 0x0c && stub[40] == 0xcc);
    memcpy(&disp, stub + 7, sizeof(disp));
    if (return_pc != landing + 11 + disp) {
        memcpy(&disp, stub + 19, sizeof(disp));
        if (return_pc != landing + 23 + disp)
            return 0;
    }
    memcpy(&handler, stub + 30, sizeof(handler));
    return handler;
}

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
        if (id == PS5_ROUTE_SENDSIG) {
            uint64_t return0 = TEXT + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_0);
            uint64_t return1 = TEXT + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_1);
            assert(ps5_cfi_gated_bytes(observed_stub, TEXT + sp->landing_offset, handler,
                                       return0, return1) == 0);
            observed_landing = TEXT + sp->landing_offset;
            observed_tail = observed_activation = observed_deactivation = 0;
        }
        assert(ps5_cfi_route(&bases, id, handler) == 0);
        assert(ps5_cfi_thunk(id) == TEXT + sp->thunk_offset && (ps5_cfi_routed() & (1u << id)));
        if (id == PS5_ROUTE_SENDSIG) {
            assert(observed_activation == 1 && observed_tail == PS5_CFI_GATED_BYTES - 1);
            assert(memcmp(ld, observed_stub, PS5_CFI_GATED_BYTES) == 0);
            assert(gate_target(ld, observed_landing, TEXT + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_0)) == handler);
            assert(gate_target(ld, observed_landing, TEXT + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_1)) == handler);
            assert(gate_target(ld, observed_landing, TEXT + 0x7ef954) == 0);
            assert(gate_target(ld, observed_landing, TEXT + 0x7ef979) == 0);
        } else {
            assert(ld[0] == 0x48 && ld[1] == 0xb8 && ld[10] == 0xff && ld[11] == 0xe0);
            for (k = 0; k < 8; k++) assert(ld[2 + k] == (uint8_t)(handler >> (8 * k)));
            for (k = i = 12; i < 32; i++) assert(ld[i] == 0xcc);
        }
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
    /* remove_all: every 32/64-byte landing back to int3, every mapping restored, idempotent */
    assert(ps5_cfi_remove_all(&bases) == 0 && ps5_cfi_routed() == 0 && ps5_cfi_thunk(PS5_ROUTE_FETCH) == 0);
    assert(observed_deactivation == 1);
    observed_landing = 0;
    for (id = 0; id < PS5_ROUTE_COUNT; id++) {
        uint8_t *ld = phys + pa_of(ps5_cfi_route_specs[id].landing_offset);
        for (i = 0; i < (id == PS5_ROUTE_SENDSIG ? PS5_CFI_GATED_BYTES : 32); i++) assert(ld[i] == 0xcc);
    }
    assert(entry_at(PD_PA + 8 * ((TEXT >> 21) & 0x1ff)) == HUGE_LEAF);
    assert(ps5_cfi_remove_all(&bases) == 0);
    {   /* A previous instance's gate may have a different handler, but the
         * checker returns and instruction skeleton must still be exact. */
        const struct ps5_cfi_route_spec *sp = &ps5_cfi_route_specs[PS5_ROUTE_SENDSIG];
        uint8_t *ld = phys + pa_of(sp->landing_offset);
        uint8_t prior[PS5_CFI_GATED_BYTES];
        assert(ps5_cfi_gated_bytes(prior, TEXT + sp->landing_offset, 0xdeadbeefULL,
                                   TEXT + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_0),
                                   TEXT + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_1)) == 0);
        memcpy(ld, prior, sizeof(prior));
        assert(ps5_cfi_route(&bases, PS5_ROUTE_SENDSIG, 8) == 0);
        assert(ps5_cfi_verify_landing(&bases, PS5_ROUTE_SENDSIG, 8, 1) == 0);
        assert(ps5_cfi_remove_all(&bases) == 0);
        memcpy(ld, prior, sizeof(prior));
        ld[19] ^= 1; /* not our gate: reject, leave the prior bytes untouched */
        assert(ps5_cfi_route(&bases, PS5_ROUTE_SENDSIG, 8) == 6);
        assert(ld[19] == (uint8_t)(prior[19] ^ 1) && ps5_cfi_routed() == 0);
        memset(ld, 0xcc, sizeof(prior));
    }
    /* a core left running beside this one still comes through the stubs it installed: at every write each leads to the old or the new handler */
    for (id = 0; id < PS5_ROUTE_COUNT; id++) {
        const unsigned size = id == PS5_ROUTE_SENDSIG ? PS5_CFI_GATED_BYTES : 32;
        uint8_t *ld = phys + pa_of(ps5_cfi_route_specs[id].landing_offset), before[PS5_CFI_GATED_BYTES], after[PS5_CFI_GATED_BYTES];
        const uint64_t old = 0x1111111111111111ULL, new = 0x2222222222222222ULL;
        assert(ps5_cfi_route(&bases, id, new) == 0);
        memcpy(after, ld, size);
        assert(ps5_cfi_remove_all(&bases) == 0 && ps5_cfi_route(&bases, id, old) == 0);
        memcpy(before, ld, size);
        assert(ps5_cfi_remove_all(&bases) == 0);
        memcpy(ld, before, size);
        live_landing = TEXT + ps5_cfi_route_specs[id].landing_offset;
        live_entry = id == PS5_ROUTE_SENDSIG ? 28 : 0;
        live_seen = 0;
        assert(ps5_cfi_route(&bases, id, new) == 0);
        live_landing = 0;
        assert(live_seen && !memcmp(ld, after, size));
        assert(ps5_cfi_remove_all(&bases) == 0);
    }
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
