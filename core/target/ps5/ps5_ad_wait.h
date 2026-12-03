/*
 * ps5_ad_wait.h - PS5 (retail 10.60) adapters for the process-exit-path imports `kern_wait6` and `vm_map_remove` (package "wait").
 * Evidence table and console questions: docs/ps5_ad/wait.md.  Position independent, no libc, no kernel call except through `struct ps5_ad_wait_raw`.
 *
 * Both Sony entries keep the FreeBSD 11 argument shape; what differs is the contract the caller must meet, and the adapters enforce it instead of
 * trusting the caller (a request outside the proven contract is REFUSED: one ring line, the import's own failure value, nothing called):
 *
 *   kern_wait6(td, idtype, id, status, options, wrusage, siginfo)    0xbd90b0, seven direct arguments (rdi, esi, rdx, rcx, r8d, r9, stack)
 *     - td must be curthread (the sleep, the proc lock and the sleeping thread come from `%gs:0`/td->td_proc, the pid is stored into td+0x408);
 *     - only the idtypes the core uses (P_PID = 0 with a positive pid, P_ALL = 7) and only the zombie-reaping options WEXITED [| WNOHANG | WNOWAIT];
 *     - options outside 0x3f or without an event bit answer EINVAL (22) in the Sony code itself (0xbd9165-0xbd9184): the adapter answers the same without
 *       entering it, which is also why the interface fixtures that pass WNOHANG alone see 22, not ECHILD;
 *     - wrusage must be NULL (struct __wrusage fill layout not proven), siginfo may be a kernel 0x50-byte buffer (zeroed, si_signo = SIGCHLD, si_code,
 *       si_pid, si_uid, si_status at the FreeBSD offsets: 0xbd9e20-0xbd9e93).
 *     The success value is NOT the return value: the pid is in td+0x408 (kabi thread_td_retval, which core/proc already reads through VK).
 *   vm_map_remove(map, start, end)                                   0x31d7f0
 *     - both bounds 16 KiB aligned, else KERN_INVALID_ARGUMENT (4) and nothing is called: the deletion engine's pmap range call overruns on an unaligned end.
 *     - the map lock is taken and released inside the Sony function (sx +0x170, or mutex word +0x1a8 for a system map): the caller must NOT hold it.
 */
#ifndef PS5_AD_WAIT_H
#define PS5_AD_WAIT_H

#include "ps5_abi.h"
#include "lkl_kimports.h"


#define PS5_EINVAL              22

struct ps5_ad_wait_raw {
    int (*kern_wait6)(void *td, int idtype, long long id, int *status, int options, void *wrusage, void *siginfo);
    int (*vm_map_remove)(void *map, ps5_u64 start, ps5_u64 end);
};

struct ps5_ad_wait_stats {
    ps5_u32 wait6_calls;        /* requests that reached the Sony entry */
    ps5_u32 wait6_refused;
    ps5_u32 vmrm_calls;
    ps5_u32 vmrm_refused;
};

void ps5_ad_wait_bind(const struct ps5_bases *b);               /* text + raw offsets */
void ps5_ad_wait_bind_raw(const struct ps5_ad_wait_raw *raw);   /* host tests bind a scripted model */
const struct ps5_ad_wait_raw *ps5_ad_wait_raw_get(void);        /* what is bound (host tests check the raw addresses) */
void ps5_ad_wait_install(struct lkl_kimports *imp);             /* stores kern_wait6 and vm_map_remove */
void ps5_ad_wait_stats(struct ps5_ad_wait_stats *out);

/* lkl_kimports.h signatures */
int ps5_ki_kern_wait6(lki_ptr td, int idtype, lkl_s64 id, int *status, int options, void *wrusage, void *siginfo);
int ps5_ki_vm_map_remove(lki_ptr map, lkl_u64 start, lkl_u64 end);

#endif
