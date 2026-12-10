/*
 * keep.c - state that survives RESET, the state machine, INIT table
 * validation and the RESET image restore.
 */
#include "lkl_keep.h"
#include "lkl_host.h"

struct lkl_keep lkl_keep LKL_KEEP_SECTION("state") __attribute__((aligned(64)));
struct lkl_kimports lkl_core_imports LKL_KEEP_SECTION("imports") __attribute__((aligned(64)));
struct lkl_kabi lkl_core_kabi LKL_KEEP_SECTION("kabi") __attribute__((aligned(64)));

_Static_assert(__builtin_offsetof(struct lkl_keep, reloc_state) == 0, "entry.S gate word");

/* ------------------------------------------------------------------ *
 * State machine: NONE -> BOOTING (INIT) -> RUNNING (K1 BOOT) -> HALTING
 * -> HALTED -> BOOTING (RESET); any -> DEAD; BOOTING/HALTED/DEAD <-> SEALED.
 * Transitions are single compare-and-swaps, so concurrent callers cannot
 * both win the same edge.
 * ------------------------------------------------------------------ */
int lkl_state_cas(lkl_u32 from, lkl_u32 to)
{
    return lkl_cas32(&lkl_keep.state, from, to);
}

void lkl_core_set_dead(lkl_u32 reason)
{
    lkl_u32 s;

    if (reason == 0)
        reason = 1;
    for (;;) {
        s = lkl_ld32(&lkl_keep.state);
        if (s == LKL_STATE_NONE || s == LKL_STATE_DEAD || s == LKL_STATE_SEALED)
            return;
        if (lkl_state_cas(s, LKL_STATE_DEAD)) {
            lkl_st32(&lkl_keep.dead_reason, reason);
            lkl_guard_report();                     /* once: are the boot-time tables still what BOOT left (ring "core: GUARD ...") */
            if (lkl_ld32(&lkl_keep.host_up))
                lkl_host_dead_nounwind(reason);     /* wake every LKL sleeper */
            return;
        }
    }
}

/* ------------------------------------------------------------------ *
 * Table validation (INIT).  Pure over its arguments; no state change.
 * ------------------------------------------------------------------ */
#define KABI_STRUCT_LIMIT 65536u

int lkl_tables_validate(const struct lkl_kimports *imp, const struct lkl_kabi *kb)
{
    lkl_u32 vecsz, sysz;

    lkl_keep.init_why_str = 0;

    if (imp->magic != LKL_KIMPORTS_MAGIC || imp->version != LKL_KIMPORTS_VERSION ||
        imp->size < sizeof(struct lkl_kimports))
        return LKL_REJECT(1);
    if (kb->magic != LKL_KABI_MAGIC || kb->version != LKL_KABI_VERSION ||
        kb->size < sizeof(struct lkl_kabi))
        return LKL_REJECT(1);

    {
        /* every import except those in LKL_KIMPORTS_OPTIONAL: a NULL one would jump to address 0 later */
        const char *missing = lkl_kimports_first_missing(imp);

        if (missing) {
            lkl_keep.init_why_str = missing;
            return LKL_REJECT(1);
        }
    }

    /* sb_lowat occupies its original ABI slot, but exact readiness is
     * optional: a failed PS5 sopoll scan must use native poll, not fail INIT.
     * The offsetof comparison is constant-folded for every offset below. */
#define X(s, f) if (kb->s##_##f >= KABI_STRUCT_LIMIT && \
    (kb->s##_##f != LKL_KABI_ABSENT || \
     __builtin_offsetof(struct lkl_kabi, s##_##f) != \
     __builtin_offsetof(struct lkl_kabi, sockbuf_sb_lowat))) { \
    lkl_keep.init_why_str = "kabi." #s "_" #f; return LKL_REJECT(1); }
    LKL_KABI_OFFSETS(X)
#undef X
#define X(s) if (kb->sizeof_##s == 0 || kb->sizeof_##s >= KABI_STRUCT_LIMIT) { lkl_keep.init_why_str = "kabi.sizeof_" #s; return LKL_REJECT(1); }
    LKL_KABI_SIZES(X)
#undef X
    /* Optional offsets: absent (0xffffffff) or in range. */
#define X(s, f) if (kb->s##_##f != LKL_KABI_ABSENT && kb->s##_##f >= KABI_STRUCT_LIMIT) { lkl_keep.init_why_str = "kabi." #s "_" #f; return LKL_REJECT(1); }
    LKL_KABI_OPTIONAL_OFFSETS(X)
#undef X
    /* capabilities: unknown bits are refused; without STACK_SYSCALL_ARGS the syscall arguments are found through the embedded td_sa, which must then exist */
    if (kb->capabilities & ~LKL_KABI_CAP_ALL) { lkl_keep.init_why_str = "kabi.capabilities"; return LKL_REJECT(1); }
    if (!(kb->capabilities & LKL_KABI_CAP_STACK_SYSCALL_ARGS) && kb->thread_td_sa == LKL_KABI_ABSENT) { lkl_keep.init_why_str = "kabi.thread_td_sa"; return LKL_REJECT(1); }

    vecsz = kb->sizeof_sysentvec;
    sysz = kb->sizeof_sysent;
    if (vecsz < 64 || vecsz > LKL_VEC_MAX_SIZE || sysz < 16 || sysz > LKL_VEC_MAX_SYSENT)
        return LKL_REJECT(1);
    /* every sysentvec/sysent field the core touches lies inside its struct */
#define VF(f, w) if (kb->sysentvec_##f + (w) > vecsz) { lkl_keep.init_why_str = "kabi.sysentvec_" #f; return LKL_REJECT(1); }
    VF(sv_size, 4) VF(sv_table, 8) VF(sv_sendsig, 8) VF(sv_fetch_syscall_args, 8)
    VF(sv_set_syscall_retval, 8) VF(sv_flags, 4) VF(sv_trap, 8)
#undef VF
    if ((kb->k_SYSENT_NARG_SIZE != 1 && kb->k_SYSENT_NARG_SIZE != 4) ||
        (kb->k_SYSENT_FLAGS_SIZE != 1 && kb->k_SYSENT_FLAGS_SIZE != 4))
        return LKL_REJECT(1);
    if (kb->sysent_sy_call + 8 > sysz || kb->sysent_sy_narg + kb->k_SYSENT_NARG_SIZE > sysz ||
        kb->sysent_sy_flags + kb->k_SYSENT_FLAGS_SIZE > sysz ||
        kb->sysent_sy_thrcnt + 4 > sysz || kb->sysent_sy_thrcnt % 4 != 0)
        return LKL_REJECT(1);
    if (kb->sysentvec_sv_table % 8 != 0 || kb->sysent_sy_call % 8 != 0 || kb->sysentvec_sv_size % 4 != 0)
        return LKL_REJECT(1);
    if (kb->proc_p_sysent % 8 != 0 || kb->thread_td_proc % 8 != 0)
        return LKL_REJECT(1);
    return 0;
}
