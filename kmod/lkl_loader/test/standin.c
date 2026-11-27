/* Loader-only test image: no Linux, no host threads, no BOOT implementation.
 * Use the real core for milestone qualification. This image isolates placement,
 * the bootstrap syscall, native vector cloning and unload accounting.
 */
#include "lkl_core_abi.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"

struct lkl_blob_header lkl_blob_header __attribute__((section(".lkl_header"), used)) = {
    .magic = LKL_BLOB_MAGIC,
    .version = LKL_CORE_ABI_VERSION,
    .size = sizeof(struct lkl_blob_header),
    .flags = LKL_BLOB_F_CORE_TEST,
    .kimports_version = LKL_KIMPORTS_VERSION,
    .kabi_version = LKL_KABI_VERSION,
    .align = LKL_BLOB_ALIGN,
};
struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
char lkl_core_log[16];
static lkl_u8 vector[1024], table[1024 * 64];
static void *native_vector;
static lkl_u32 state, previous_state, ctl_number;

static void bytes(void *dst, const void *src, unsigned long n)
{
    lkl_u8 *d = dst;
    const lkl_u8 *s = src;
    while (n--) *d++ = *s++;
}
static void *pointer(void *p, unsigned off)
{
    void *v;
    bytes(&v, (char *)p + off, sizeof(v));
    return v;
}
static unsigned number(void *p, unsigned off)
{
    unsigned v;
    bytes(&v, (char *)p + off, sizeof(v));
    return v;
}
int lkl_ctl_entry(void *, struct lkl_sys_ctl_args *);

int lkl_blob_ctl(void *td, unsigned op, void *arg, unsigned flags)
{
    struct lkl_ctl_init_args *init = arg;
    struct lkl_ctl_lifecycle_args *lc = arg;
    struct lkl_ctl_state_args *st = arg;
    void *proc, *old, *old_table;
    unsigned count;
    lkl_u8 *entry;
    void *handler = (void *)lkl_ctl_entry;
    unsigned narg = 2;
    if (flags != LKL_CALL_KERNEL || arg == 0) return LKL_EINVAL;
    switch (op) {
    case LKL_CTL_INIT:
        if (init->size != sizeof(*init) || init->magic != LKL_INIT_ARGS_MAGIC ||
            init->version != LKL_CORE_ABI_VERSION || !init->kimports || !init->kabi ||
            init->kimports->magic != LKL_KIMPORTS_MAGIC ||
            init->kimports->version != LKL_KIMPORTS_VERSION ||
            init->kimports->size != sizeof(lkl_core_imports) ||
            init->kabi->magic != LKL_KABI_MAGIC || init->kabi->version != LKL_KABI_VERSION ||
            init->kabi->size != sizeof(lkl_core_kabi)) return LKL_EINVAL;
        if (lkl_kimports_first_missing(init->kimports)) return LKL_EINVAL;
        if (state != LKL_STATE_NONE) return LKL_EALREADY;
        if (init->kabi->sizeof_sysentvec > sizeof(vector) ||
            init->kabi->sizeof_sysent > 64 || init->sys_ctl_num >= 1024) return LKL_EINVAL;
        bytes(&lkl_core_imports, init->kimports, sizeof(lkl_core_imports));
        bytes(&lkl_core_kabi, init->kabi, sizeof(lkl_core_kabi));
        proc = pointer(td, lkl_core_kabi.thread_td_proc);
        old = pointer(proc, lkl_core_kabi.proc_p_sysent);
        count = number(old, lkl_core_kabi.sysentvec_sv_size);
        if (count > 1024 || init->sys_ctl_num >= count) return LKL_EINVAL;
        native_vector = old;
        ctl_number = init->sys_ctl_num;
        old_table = pointer(old, lkl_core_kabi.sysentvec_sv_table);
        bytes(vector, old, lkl_core_kabi.sizeof_sysentvec);
        bytes(table, old_table, count * lkl_core_kabi.sizeof_sysent);
        old_table = table;
        bytes(vector + lkl_core_kabi.sysentvec_sv_table, &old_table, sizeof(old_table));
        entry = table + ctl_number * lkl_core_kabi.sizeof_sysent;
        for (unsigned n = 0; n < lkl_core_kabi.sizeof_sysent; n++) entry[n] = 0;
        bytes(entry + lkl_core_kabi.sysent_sy_call, &handler, sizeof(handler));
        bytes(entry + lkl_core_kabi.sysent_sy_narg, &narg, lkl_core_kabi.k_SYSENT_NARG_SIZE);
        state = LKL_STATE_BOOTING;
        lkl_blob_header.relocated_base = (lkl_u64)&lkl_blob_header;
        init->out_state = state;
        return 0;
    case LKL_CTL_STATE:
        if (st->size != sizeof(*st)) return LKL_EINVAL;
        st->state = state;
        return 0;
    case LKL_CTL_LIFECYCLE:
        if (lc->size != sizeof(*lc)) return LKL_EINVAL;
        lc->state = state;
        lc->unload_ok = state == LKL_STATE_NONE || state == LKL_STATE_HALTED || state == LKL_STATE_SEALED;
        lc->nproc_vec = lc->nkthread = lc->ncallout = lc->nupcall = lc->nin_blob = 0;
        lc->mem_wired_bytes = 0;
        if ((lc->flags & LKL_LC_SEAL) && !lc->unload_ok) return LKL_EBUSY;
        if ((lc->flags & LKL_LC_SEAL) && state != LKL_STATE_SEALED) {
            previous_state = state;
            state = LKL_STATE_SEALED;
        }
        if (lc->flags & LKL_LC_UNSEAL) state = previous_state;
        return 0;
    default:
        break;
    }
    if (state == LKL_STATE_NONE || state == LKL_STATE_SEALED) return LKL_ENXIO;
    switch (op) {
    case LKL_CTL_ATTACH:
        if (((struct lkl_ctl_attach_args *)arg)->size != sizeof(struct lkl_ctl_attach_args)) return LKL_EINVAL;
        proc = pointer(td, lkl_core_kabi.thread_td_proc);
        old = pointer(proc, lkl_core_kabi.proc_p_sysent);
        if (old != native_vector && old != vector) return LKL_EINVAL;
        old = vector;
        bytes((char *)proc + lkl_core_kabi.proc_p_sysent, &old, sizeof(old));
        return 0;
    case LKL_CTL_HALT:
        state = LKL_STATE_HALTED;
        return 0;
    case LKL_CTL_RESET:
        if (state != LKL_STATE_HALTED) return LKL_EBUSY;
        state = LKL_STATE_BOOTING;
        return 0;
    default:
        return LKL_ENOSYS;
    }
}

int lkl_ctl_entry(void *td, struct lkl_sys_ctl_args *uap)
{
    union {
        struct lkl_ctl_state_args state;
        struct lkl_ctl_reset_args reset;
        struct lkl_ctl_halt_args halt;
    } a;
    unsigned long size;
    void *user;
    int error;
    switch (uap->op) {
    case LKL_CTL_STATE: size = sizeof(a.state); break;
    case LKL_CTL_RESET: size = sizeof(a.reset); break;
    case LKL_CTL_HALT: size = sizeof(a.halt); break;
    default: return LKL_ENOSYS;
    }
    user = (void *)uap->arg;
    error = lkl_core_imports.copyin(user, &a, size);
    if (error) return error;
    error = lkl_blob_ctl(td, uap->op, &a, LKL_CALL_KERNEL);
    if (error) return error;
    return lkl_core_imports.copyout(&a, user, size);
}
