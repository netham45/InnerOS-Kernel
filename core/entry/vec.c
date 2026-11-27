/*
 * vec.c - sysentvec cloning (plan 2.0 step 3.3).
 *
 * A blob vector is a byte-for-byte clone of the native vector the INIT caller
 * runs on, with sv_table pointing at a cloned sysent table.  Both live in
 * static blob storage (.lkl_keep), so a process whose p_sysent points at one
 * is found by the loader's [base, base+total_size) scan and nothing is
 * allocated that unload would have to chase.
 *
 *   lkl_ctl_vec:     clone + slot sys_ctl_num -> lkl_ctl_entry (narg 2).
 *   lkl_linux64_vec: clone, then core/vec's lkl_vec_linux64_finish(): sv_size = 1, the
 *                    lkl_dispatch entry, and the fetch/retval/sendsig/sv_trap overrides.
 *
 * Every other syscall keeps working in a ctl-vector process because the
 * native sv_fetch_syscall_args and the rest of the table are unchanged.
 * The sysent table is a snapshot: a syscall (de)registered after INIT is not
 * visible in the clones.
 */
#include "lkl_keep.h"
#include "lkl_vec.h"

static inline lkl_u8 *rd_ptr(const lkl_u8 *base, lkl_u32 off)
{
    return *(lkl_u8 *const *)(base + off);
}

static void vec_clone(struct lkl_vecmem *m, const lkl_u8 *native, const lkl_u8 *table, lkl_u32 n)
{
    lkl_copy(m->vec, native, kab->sizeof_sysentvec);
    lkl_copy(m->table, table, (lkl_u64)n * kab->sizeof_sysent);
    *(lkl_u8 **)(m->vec + kab->sysentvec_sv_table) = m->table;
}

int lkl_vec_build(void *td, lkl_u32 sys_ctl_num)
{
    const lkl_u8 *proc, *native, *table;
    lkl_u8 *slot;
    lkl_s32 n;

    if (!td)
        return LKL_REJECT(2);
    proc = rd_ptr(td, kab->thread_td_proc);
    if (!proc)
        return LKL_REJECT(2);
    native = rd_ptr(proc, kab->proc_p_sysent);
    if (!native)
        return LKL_REJECT(2);
    n = *(const lkl_s32 *)(native + kab->sysentvec_sv_size);
    table = rd_ptr(native, kab->sysentvec_sv_table);
    if (n <= 0 || n > (lkl_s32)LKL_VEC_MAX_ENTRIES || !table ||
        sys_ctl_num == 0 || sys_ctl_num >= (lkl_u32)n)
        return LKL_REJECT(2);
    /* the INIT caller must not already run on one of our vectors */
    if ((lkl_u64)(unsigned long)native == (lkl_u64)(unsigned long)lkl_keep.ctl_mem.vec ||
        (lkl_u64)(unsigned long)native == (lkl_u64)(unsigned long)lkl_keep.linux64_mem.vec)
        return LKL_REJECT(2);

    vec_clone(&lkl_keep.ctl_mem, native, table, (lkl_u32)n);
    vec_clone(&lkl_keep.linux64_mem, native, table, (lkl_u32)n);
    /* The Linux vector: fetch/retval/sendsig/sv_trap overrides and the single dispatcher entry. */
    if (lkl_vec_linux64_finish(lkl_keep.linux64_mem.vec, lkl_keep.linux64_mem.table, (lkl_u32)n))
        return LKL_REJECT(4);

    slot = lkl_keep.ctl_mem.table + (lkl_u64)sys_ctl_num * kab->sizeof_sysent;
    lkl_zero(slot, kab->sizeof_sysent);
    *(void **)(slot + kab->sysent_sy_call) = (void *)&lkl_ctl_entry;
    slot[kab->sysent_sy_narg] = 2;      /* op, arg: two register_t slots (little endian: low byte of a 1- or 4-byte field) */
    /* SY_THR_STATIC: syscall_thread_enter/exit leave the entry alone.  The PS5 10.60 kernel's syscall_thread_enter has no dynamic-entry path at all (sy_thrcnt & 7 == 0 reaches a panic), so a zeroed
     * thrcnt is the first-use crash of slot 210 (console 2026-11-20, p6-attach); FreeBSD takes either value (the Linux dispatcher slot, core/vec/vec_build.c, already sets it). */
    *(lkl_u32 *)(slot + kab->sysent_sy_thrcnt) = (lkl_u32)kab->k_SY_THR_STATIC;

    lkl_keep.native_vec = (lkl_u64)(unsigned long)native;
    lkl_keep.ctl_vec = (lkl_u64)(unsigned long)lkl_keep.ctl_mem.vec;
    lkl_keep.linux64_vec = (lkl_u64)(unsigned long)lkl_keep.linux64_mem.vec;
    lkl_keep.sys_ctl_num = sys_ctl_num;
    return 0;
}

/* Install lkl_ctl_vec on the caller's process.  Idempotent.  The p_sysent
 * read and store happen under PROC_LOCK (the same lock exec and the loader's
 * unload scan take), through the imported mtx entry points. */
int lkl_vec_attach(void *td, lkl_u32 *already)
{
    lkl_u8 *proc;
    void *lw;
    lkl_u64 cur;
    int e = 0;

    if (!td)
        return LKL_REJECT(2);
    proc = rd_ptr(td, kab->thread_td_proc);
    if (!proc)
        return LKL_REJECT(2);
    lw = proc + kab->proc_p_mtx + kab->mtx_mtx_lock;
    *already = 0;
    lki->mtx_lock_flags_(lw, 0, "lkl", 0);
    cur = (lkl_u64)(unsigned long)rd_ptr(proc, kab->proc_p_sysent);
    if (cur == lkl_keep.ctl_vec)
        *already = 1;
    else if (cur == lkl_keep.native_vec)
        __atomic_store_n((lkl_u64 *)(proc + kab->proc_p_sysent), lkl_keep.ctl_vec, __ATOMIC_SEQ_CST);
    else
        e = LKL_EINVAL;                 /* a different native ABI: not cloned */
    lki->mtx_unlock_flags_(lw, 0, "lkl", 0);
    return e;
}

/* Put the caller's p_sysent back (LKL_CTL_DETACH): the inverse of lkl_vec_attach, same lock.  0 with *was_attached 0 when the process already runs the native vector. */
int lkl_vec_detach(void *td, lkl_u32 *was_attached)
{
    lkl_u8 *proc;
    void *lw;
    lkl_u64 cur;
    int e = 0;

    if (!td)
        return LKL_REJECT(2);
    proc = rd_ptr(td, kab->thread_td_proc);
    if (!proc)
        return LKL_REJECT(2);
    lw = proc + kab->proc_p_mtx + kab->mtx_mtx_lock;
    *was_attached = 0;
    lki->mtx_lock_flags_(lw, 0, "lkl", 0);
    cur = (lkl_u64)(unsigned long)rd_ptr(proc, kab->proc_p_sysent);
    if (cur == lkl_keep.ctl_vec) {
        *was_attached = 1;
        __atomic_store_n((lkl_u64 *)(proc + kab->proc_p_sysent), lkl_keep.native_vec, __ATOMIC_SEQ_CST);
    } else if (cur != lkl_keep.native_vec) {
        e = LKL_EINVAL;                 /* some other vector: not ours to restore */
    }
    lki->mtx_unlock_flags_(lw, 0, "lkl", 0);
    return e;
}
