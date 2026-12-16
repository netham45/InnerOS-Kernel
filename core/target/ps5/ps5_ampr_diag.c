/* Read-only 10.60 A53MM process snapshot. Never inspect a core kproc: only a
 * frontend user control syscall pins the BigApp proc for this entire call.
 * In particular, WaitCompletion holds the A53MM mutex across its unbounded
 * sleep (0x82f9a2, 0x82fa22, 0x82fa36), so this diagnostic MUST try-lock it. */
#include "ps5_ampr_diag.h"
#include "ps5_ampr_diag_layout.h"
#include "ps5_fw.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) LKL_HIDDEN;

/* Offsets verified in kernel_1060.bin. The validated FW table supplies the
 * process/lock offsets and limits this read-only probe to precisely 10.60. */
#define AMPR_MUTEX_OFF 0x38e4320u  /* 0x7c5b36 / 0x82a256 */
#define AMPR_LIST_OFF  0x38e4418u  /* 0x82a2a4 */
#define GPU_SLOT_INDEX_OFF 0x3a5c700u /* 0xab25b8: 1-based GPU VM slot */
#define MTX_TRYLOCK_OFF 0x4ef8e0u /* native _mtx_trylock_flags_, returns 1 on success */
#define AMPR_PERIOD_MS 30000ull
/* Window-boundary heartbeat locks (kernel_1060.bin raw offsets). tidhash_lock is the rwlock tdfind takes shared and then PROC_LOCK under
 * (0xb8a5ae -> 0xb8a62b); thread_exit takes it exclusive first (0x92b5da).  0x38e4618 is a53mm_context.current_owner (a pid, 0x7c7e91);
 * 0x38e4338.. are the three TSC words the A53MM future wait rotates (0x7c7df0..0x7c7e71).  The gbase GPU VM sx lock (gbase_set_prt_aperture
 * 0x9e8cb0 and ~50 other gbase VM paths take it exclusive) is the struct sx at 0x3a12458: its lock_object (name pointer, flags, witness) is 0x18
 * bytes, so the sx_lock word is at +0x18 = 0x3a12470 (kernel_1060.bin: 0x3a12458 holds a name pointer, 0x3a12470 holds 1 = SX_LOCK_UNLOCKED). */
#define HB_TIDHASH_OFF  0x3be2018u
#define HB_A53_OWNER_OFF 0x38e4618u
#define HB_A53_TSC_OFF  0x38e4338u
#define HB_GBASE_OFF    0x3a12470u

typedef int (*ampr_trylock_fn)(void *, int, const char *, int);

static ps5_u64 diag_text;
static ps5_u64 diag_last_ms;
static ps5_u64 diag_proc;     /* the BigApp proc, remembered from the last frontend control syscall; only dereferenced read-only by the heartbeat */

void ps5_ampr_diag_bind(const struct ps5_bases *bases)
{
    diag_text = 0;
    __atomic_store_n(&diag_proc, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&diag_last_ms, 0, __ATOMIC_RELAXED);
    if (!bases || !ps5_ampr_kernel_ptr(bases->text) ||
        ps5_fw(PS5_FW_PS5_FUNC_TDFIND) != 0xb8a5a0 ||
        ps5_fw(PS5_FW_PS5_OFF_PROC_P570) != 0x570 ||
        ps5_fw(PS5_FW_PS5_OFF_PROC_LOCK_WORD) != 0x148 ||
        ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_PID) != 0xbc ||
        ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC) != 8)
        return;
    diag_text = bases->text;
}

static ps5_u64 now_ms(void)
{
    struct { long long sec, nsec; } ts = { 0, 0 };

    lki->nanouptime(&ts);
    return (ps5_u64)ts.sec * 1000 + (ps5_u64)ts.nsec / 1000000;
}

void ps5_ampr_diag_tick(void *td, int boot)
{
    struct ps5_ampr_proc_snapshot p = { 0 };
    struct ps5_ampr_context_snapshot c = { 0 };
    ps5_u64 last, now, node, proc;
    void *proc_lock, *ampr_lock;
    unsigned scanned = 0;
    int result = 0; /* 0=none, 1=found, 2=busy, 3=bad-list */

    if (!diag_text || !td || !lki->nanouptime ||
        !lki->mtx_lock_flags_ || !lki->mtx_unlock_flags_)
        return;
    __atomic_store_n(&diag_proc, ps5_ampr_read64(td, lkl_core_kabi.thread_td_proc), __ATOMIC_RELAXED);
    now = now_ms();
    if (!boot) {
        last = __atomic_load_n(&diag_last_ms, __ATOMIC_RELAXED);
        if (now < last || now - last < AMPR_PERIOD_MS ||
            !__atomic_compare_exchange_n(&diag_last_ms, &last, now, 0,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return;
    } else {
        __atomic_store_n(&diag_last_ms, now, __ATOMIC_RELAXED);
    }
    proc = ps5_ampr_read64(td, lkl_core_kabi.thread_td_proc);
    if (!ps5_ampr_kernel_ptr(proc)) {
        lkl_printf("ps5: ampr proc=invalid\n");
        return;
    }
    /* Native proc lock is a lock-word, not the start of struct mtx. The
     * frontend's active syscall already pins proc; never hold both locks. */
    proc_lock = (void *)(ps5_u64)(proc + ps5_fw(PS5_FW_PS5_OFF_PROC_LOCK_WORD));
    lki->mtx_lock_flags_(proc_lock, 0, "lkl", 0);
    ps5_ampr_proc_snapshot((void *)(ps5_u64)proc, lkl_core_kabi.proc_p_pid,
                           ps5_ampr_read32((const void *)(ps5_u64)(diag_text + GPU_SLOT_INDEX_OFF), 0), &p);
    lki->mtx_unlock_flags_(proc_lock, 0, "lkl", 0);

    ampr_lock = (void *)(ps5_u64)(diag_text + AMPR_MUTEX_OFF);
    if (!((ampr_trylock_fn)(ps5_u64)(diag_text + MTX_TRYLOCK_OFF))
             (ampr_lock, 0, "lkl", 0)) {
        result = 2;
    } else {
        node = ps5_ampr_read64((const void *)(ps5_u64)(diag_text + AMPR_LIST_OFF), 0);
        while (node && scanned++ < 128) {
            if (!ps5_ampr_kernel_ptr(node)) {
                result = 3;
                break;
            }
            /* 0x82a250 compares PID from node+8; use identity of our pinned
             * proc instead to exclude another process with a reused PID. */
            if (ps5_ampr_read64((const void *)(ps5_u64)node, 8) == proc) {
                ps5_ampr_context_snapshot((const void *)(ps5_u64)node, &c);
                result = 1;
                break;
            }
            node = ps5_ampr_read64((const void *)(ps5_u64)node, 0);
        }
        if (node && scanned >= 128 && result != 1)
            result = 3;
        lki->mtx_unlock_flags_(ampr_lock, 0, "lkl", 0);
    }

    lkl_printf("ps5: ampr pid=%u gate=%08x vm=%llx state=%08x slot[%u]=%llx slot_root=%llx,%llx,%llx ctx=%s wait_lock_sleep=held\n",
               p.pid, p.gate, p.vm, p.vm_state, p.gpu_slot_index, p.gpu_slot,
               p.slot_words[0], p.slot_words[1], p.slot_words[2],
               result == 1 ? "present" : result == 2 ? "busy" : result == 3 ? "bad-list" : "none");
    if (result == 1)
        lkl_printf("ps5: ampr pid=%u config=%llx,%llx,%llx,%llx,%llx pt_root=%llx current_slot_root=%llx pt_match=%s pending_first=%llx pending_free=%llx\n",
                   p.pid, c.config[0], c.config[1], c.config[2], c.config[3], c.config[4],
                   c.config[5], p.slot_words[1],
                   !p.gpu_slot ? "unavailable" : c.config[5] == p.slot_words[1] ? "yes" : "no",
                   c.pending_first, c.pending_free);
}

/* Heartbeat helpers.  Thread, proc and lock words are only read through pointers that pass ps5_ampr_kernel_ptr; the thread and proc zones are
 * type-stable (THREAD is created with UMA_ZONE_NOFREE, 0xb88270), so a racing exit can make a field stale but never unmapped. */
struct hb_out {
    char *p;
    unsigned long left;
};

static void hb_tag(struct hb_out *o, const char *tag)
{
    int n;

    if (o->left < 2)
        return;
    n = host_snprintf(o->p, o->left, " %s=", tag);
    if (n < 0)
        return;
    if ((unsigned long)n >= o->left)
        n = (int)o->left - 1;
    o->p += n;
    o->left -= (unsigned long)n;
}

static void hb_put(struct hb_out *o, const char *fmt, ps5_u64 a, ps5_u64 b, ps5_u64 c, ps5_u64 d)
{
    int n;

    if (o->left < 2)
        return;
    n = host_snprintf(o->p, o->left, fmt, a, b, c, d);
    if (n < 0)
        return;
    if ((unsigned long)n >= o->left)
        n = (int)o->left - 1;
    o->p += n;
    o->left -= (unsigned long)n;
}

/* ">tid.state.cpu" of the thread a lock word names, "-" for none/unreadable. */
static void hb_thread(struct hb_out *o, ps5_u64 td)
{
    if (!ps5_ampr_kernel_ptr(td)) {
        hb_put(o, "-", 0, 0, 0, 0);
        return;
    }
    hb_put(o, ">%llu.%llu.%lld", ps5_ampr_read32((const void *)td, lkl_core_kabi.thread_td_tid),
           ps5_ampr_read32((const void *)td, lkl_core_kabi.thread_td_state),
           (long long)(int)ps5_ampr_read32((const void *)td, lkl_core_kabi.thread_td_oncpu), 0);
}

/* A sleep mutex word: owner td | MTX_RECURSED(1) | MTX_CONTESTED(2); 4 = MTX_UNOWNED. */
static void hb_mtx(struct hb_out *o, const char *tag, ps5_u64 addr)
{
    ps5_u64 w;

    if (!ps5_ampr_kernel_ptr(addr))
        return;
    w = ps5_ampr_read64((const void *)addr, 0);
    hb_tag(o, tag);
    hb_put(o, "%llx", w, 0, 0, 0);
    if (w == 4 || (w & ~(ps5_u64)7) == 0)
        hb_put(o, ">free", 0, 0, 0, 0);
    else
        hb_thread(o, w & ~(ps5_u64)7);
}

/* An rwlock / sx word: bit0 set = shared (readers in bits 4+), else the owner td with flag bits 0..3 (waiters). */
static void hb_rw(struct hb_out *o, const char *tag, ps5_u64 addr)
{
    ps5_u64 w = ps5_ampr_read64((const void *)addr, 0);

    hb_tag(o, tag);
    hb_put(o, "%llx", w, 0, 0, 0);
    if (w & 1)
        hb_put(o, ">R%llu", w >> 4, 0, 0, 0);
    else
        hb_thread(o, w & ~(ps5_u64)0xf);
}

int ps5_ampr_diag_hb(char *buf, unsigned long len, ps5_u64 sampler_td)
{
    struct hb_out o = { buf, len };
    const ps5_u32 lock_off = ps5_fw(PS5_FW_PS5_OFF_PROC_LOCK_WORD);
    ps5_u64 text = diag_text, proc, big = __atomic_load_n(&diag_proc, __ATOMIC_RELAXED);

    if (!text || !buf || len < 64)
        return 0;
    buf[0] = '\0';
    if (ps5_ampr_kernel_ptr(sampler_td)) {
        proc = ps5_ampr_read64((const void *)sampler_td, lkl_core_kabi.thread_td_proc);
        if (ps5_ampr_kernel_ptr(proc)) {
            hb_put(&o, " sp=%llu", ps5_ampr_read32((const void *)proc, lkl_core_kabi.proc_p_pid), 0, 0, 0);
            hb_mtx(&o, "pm", proc + lock_off);
        }
    }
    if (ps5_ampr_kernel_ptr(big))
        hb_mtx(&o, "bm", big + lock_off);
    hb_rw(&o, "th", text + HB_TIDHASH_OFF);
    hb_mtx(&o, "am", text + AMPR_MUTEX_OFF);
    hb_put(&o, " ao=%llu", ps5_ampr_read32((const void *)(text + HB_A53_OWNER_OFF), 0), 0, 0, 0);
    hb_put(&o, " at=%llx", ps5_ampr_read64((const void *)(text + HB_A53_TSC_OFF), 0), 0, 0, 0);
    hb_rw(&o, "gb", text + HB_GBASE_OFF);
    return (int)(o.p - buf);
}
