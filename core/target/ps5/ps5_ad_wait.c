/*
 * ps5_ad_wait.c - see ps5_ad_wait.h and docs/ps5_ad/wait.md.  Position independent, no libc, no recursion, no kernel call except through `raw`.
 */
#include "ps5_ad_wait.h"
#include "ps5_fw.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#ifdef PS5_HOST_TEST
/* the host harnesses define the stand-in for %gs:0 themselves; weak for a link that also contains ps5_adapt.c */
__attribute__((weak)) void *ps5_host_curthread;
#endif

static struct ps5_ad_wait_raw raw;
static struct ps5_ad_wait_stats stats;

#define STAT(f) __atomic_add_fetch(&stats.f, 1, __ATOMIC_RELAXED)

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;

void ps5_ad_wait_bind(const struct ps5_bases *b)
{
    raw.kern_wait6 = (int (*)(void *, int, long long, int *, int, void *, void *))ps5_fw_text(PS5_FW_KIMPORTS_KERN_WAIT6, b);
    raw.vm_map_remove = (int (*)(void *, ps5_u64, ps5_u64))ps5_fw_text(PS5_FW_KIMPORTS_VM_MAP_REMOVE, b);
}

void ps5_ad_wait_bind_raw(const struct ps5_ad_wait_raw *r)
{
    raw = *r;
}

const struct ps5_ad_wait_raw *ps5_ad_wait_raw_get(void)
{
    return &raw;
}

void ps5_ad_wait_stats(struct ps5_ad_wait_stats *out)
{
    out->wait6_calls = __atomic_load_n(&stats.wait6_calls, __ATOMIC_RELAXED);
    out->wait6_refused = __atomic_load_n(&stats.wait6_refused, __ATOMIC_RELAXED);
    out->vmrm_calls = __atomic_load_n(&stats.vmrm_calls, __ATOMIC_RELAXED);
    out->vmrm_refused = __atomic_load_n(&stats.vmrm_refused, __ATOMIC_RELAXED);
}

static void *curthread(void)
{
#ifdef PS5_HOST_TEST
    return ps5_host_curthread;
#else
    void *td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
#endif
}

/*
 * kern_wait6.  Every refusal answers EINVAL (22), never ECHILD: the reaper (core/proc/proc_core.c reap_main) reconciles the live list on ECHILD under
 * DEAD/HALT, and a refusal must not be mistaken for "no child left".
 */
int ps5_ki_kern_wait6(lki_ptr td, int idtype, lkl_s64 id, int *status, int options, void *wrusage, void *siginfo)
{
    const char *why;

    if (td == 0 || td != curthread())
        why = "td is not curthread";
    else if ((options & ~(ps5_fw(PS5_FW_PS5_CONST_WEXITED) | ps5_fw(PS5_FW_PS5_CONST_WNOHANG) |
                          ps5_fw(PS5_FW_PS5_CONST_WNOWAIT))) != 0 ||
             (options & ps5_fw(PS5_FW_PS5_CONST_WEXITED)) == 0)
        why = "options are not WEXITED [| WNOHANG | WNOWAIT]";      /* 0xbd9165-0xbd9184 answers EINVAL itself for bits outside 0x3f or without an event bit; the other events are not proven */
    else if (idtype != (int)ps5_fw(PS5_FW_PS5_CONST_P_PID) && idtype != (int)ps5_fw(PS5_FW_PS5_CONST_P_ALL))
        why = "idtype is neither P_PID nor P_ALL";
    else if (idtype == (int)ps5_fw(PS5_FW_PS5_CONST_P_PID) && (id <= 0 || id > 0x7fffffffll))
        why = "P_PID id is not a positive pid (0 means the own process group on this kernel, 0xbd9118-0xbd915b)";
    else if (wrusage != 0)
        why = "wrusage is not NULL (layout not proven)";
    else
        why = 0;
    if (why != 0) {
        STAT(wait6_refused);
        lkl_printf("ps5: kern_wait6 refused: %s (idtype=%d id=%lld options=%x)\n", why, idtype, (long long)id, options);
        return PS5_EINVAL;
    }
    STAT(wait6_calls);
    return raw.kern_wait6(td, idtype, (long long)id, status, options, 0, siginfo);
}

/*
 * vm_map_remove.  KERN_SUCCESS is 0; the Sony deletion engine's own failure answer is 4 (0x31634f, 0x316375, 0x3163dd), which is also what the adapter returns
 * for a refused request.  An empty range (start >= end after both are aligned) is a no-op in the Sony function too (0x31d862-0x31d884 clamp the bounds and
 * 0x3162fa returns 0 before touching an entry), so it is answered without entering it.
 */
int ps5_ki_vm_map_remove(lki_ptr map, lkl_u64 start, lkl_u64 end)
{
    if (map == 0 || ((start | end) & (ps5_fw(PS5_FW_PS5_SIZE_VM_GROUP_BYTES) - 1)) != 0) {
        STAT(vmrm_refused);
        lkl_printf("ps5: vm_map_remove refused map=%p %llx..%llx (bounds must be 16 KiB aligned)\n", map, (unsigned long long)start, (unsigned long long)end);
        return ps5_fw(PS5_FW_PS5_CONST_KERN_INVALID_ARGUMENT);
    }
    if (start >= end)
        return 0;
    STAT(vmrm_calls);
    return raw.vm_map_remove(map, start, end);
}

void ps5_ad_wait_install(struct lkl_kimports *imp)
{
    *(ps5_u64a *)&imp->kern_wait6 = (ps5_u64)ps5_ki_kern_wait6;
    *(ps5_u64a *)&imp->vm_map_remove = (ps5_u64)ps5_ki_vm_map_remove;
}
