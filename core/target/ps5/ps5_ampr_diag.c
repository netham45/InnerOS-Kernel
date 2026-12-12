/* Read-only 10.60 A53MM process snapshot. Never inspect a core kproc: only a
 * frontend user control syscall pins the BigApp proc for this entire call.
 * In particular, WaitCompletion holds the A53MM mutex across its unbounded
 * sleep (0x82f9a2, 0x82fa22, 0x82fa36), so this diagnostic MUST try-lock it. */
#include "ps5_ampr_diag.h"
#include "ps5_ampr_diag_layout.h"
#include "ps5_fw.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

/* Offsets verified in kernel_1060.bin. The validated FW table supplies the
 * process/lock offsets and limits this read-only probe to precisely 10.60. */
#define AMPR_MUTEX_OFF 0x38e4320u  /* 0x7c5b36 / 0x82a256 */
#define AMPR_LIST_OFF  0x38e4418u  /* 0x82a2a4 */
#define GPU_SLOT_INDEX_OFF 0x3a5c700u /* 0xab25b8: 1-based GPU VM slot */
#define MTX_TRYLOCK_OFF 0x4ef8e0u /* native _mtx_trylock_flags_, returns 1 on success */
#define AMPR_PERIOD_MS 30000ull

typedef int (*ampr_trylock_fn)(void *, int, const char *, int);

static ps5_u64 diag_text;
static ps5_u64 diag_last_ms;

void ps5_ampr_diag_bind(const struct ps5_bases *bases)
{
    diag_text = 0;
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
