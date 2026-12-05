/*
 * ps5_p3_sigaction_scratch.c - host reproducer of audit finding F1 (docs/ps5_p3/endpoint_readiness.md): on the PS5 every endpoint start fails at
 * catch_all_signals() with ENOSYS because kern_sigaction's scratch page is never supplied.
 *
 *   core/proc/proc_start.c:59-80   catch_all_signals(): VI->kern_sigaction(td, sig, act, NULL, 0) for sig 1..126 except 9 and 17; the first error ends it
 *   core/proc/proc_start.c:180-182 ep_start(): any error -> PS_SIGNALS failure -> lkl_endpoint_start's failure path (exit1, creator gets the errno)
 *   core/target/ps5/ps5_tables.c:219  ps5_ad_signal_bind(b, 0)          (scratch = NULL)
 *   core/target/ps5/ps5_ad_signal.c:151-152  act != NULL with no scratch -> sigaction_refuse(...) = LKL_ENOSYS, the Sony body is never called
 *   nobody calls ps5_ad_signal_set_scratch() (scanned below).
 *
 * This runs the REAL adapter source (core/target/ps5/ps5_ad_signal.c) with a scripted Sony body, exactly the call sequence the core makes, and scans the core
 * sources for the two facts above.  Host-only: no kernel, no console.
 *
 *   default            exits 0 when the bug is PRESENT (the documented state), 1 when it is not reproduced
 *   --expect-fixed     exits 0 only when a scratch is supplied (bind with a non-NULL scratch or a set_scratch caller outside the adapter) and the whole loop
 *                      (124 raw calls) completes through a model scratch; exits 1 while the bug is still there
 *
 * Build and run (from the repository root):
 *   nice -n 19 gcc -O1 -std=gnu11 -Wall -Wextra -Werror -DPS5_HOST_TEST=1 -DLKL_TARGET_PS5=1 -fno-builtin-printf \
 *       -Itests -Icore/include -Icore/entry -Icore/host -Icore/target/ps5 -Ikernel/arch/lkl/include \
 *       core/target/ps5/ps5_ad_signal.c core/target/ps5/ps5_fw.c tests/ps5_p3_sigaction_scratch.c -o build/ps5core-p3/sigaction_scratch
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_signal.h"
#include "lkl_keep.h"
#include "ps5_fw_golden.h"

int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }
void *ps5_host_curthread;

#define P_SIGKILL   9
#define P_SIGSTOP   17
#define P_SIGRTMAX  126

static int raw_calls;
static int model_sigaction(void *td, struct ps5_sig_uap *uap)
{
    (void)td;
    (void)uap;
    raw_calls++;
    return 0;
}
static void model_tdsignal(void *td, int sig) { (void)td; (void)sig; }

/* a model scratch: any 16 KiB page, same offset for kva and uva (what the adapter's geometry gate demands) */
static unsigned char *page;
static int maps, unmaps;
static int m_map(void *ctx, void **kva, ps5_u64 *uva)
{
    (void)ctx;
    maps++;
    *kva = page;
    *uva = 0x7fffffff8000ull;
    return 0;
}
static void m_unmap(void *ctx) { (void)ctx; unmaps++; }

/* proc_start.c catch_all_signals(), same loop, same arguments (sigaction layout: handler @0, flags @8 = SA_NODEFER 0x10, mask 0) */
static int catch_all_signals(void *td, int *first_failing_sig)
{
    unsigned long long act[8];
    unsigned i;
    int sig, err;

    for (i = 0; i < sizeof(act) / sizeof(act[0]); i++)
        act[i] = 0;
    act[0] = 0x1000;                              /* handler >= 2 */
    ((unsigned *)act)[2] = 0x10;                  /* sa_flags at +8 */
    for (sig = 1; sig <= P_SIGRTMAX; sig++) {
        if (sig == P_SIGKILL || sig == P_SIGSTOP)
            continue;
        err = ps5_ki_kern_sigaction(td, sig, act, NULL, 0);
        if (err != 0) {
            *first_failing_sig = sig;
            return err;
        }
    }
    return 0;
}

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *b;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    if (b)
        b[n] = 0;
    fclose(f);
    return b;
}

/* callers of ps5_ad_signal_set_scratch( outside the adapter itself */
static int set_scratch_callers(void)
{
    FILE *p = popen("grep -rn 'ps5_ad_signal_set_scratch(' core --include=*.c --include=*.h --include=*.inc", "r");
    char line[1024];
    int n = 0;

    if (!p)
        return -1;
    while (fgets(line, sizeof(line), p)) {
        if (strstr(line, "ps5_ad_signal.c:") || strstr(line, "ps5_ad_signal.h:"))
            continue;
        n++;
    }
    pclose(p);
    return n;
}

int main(int argc, char **argv)
{
    int expect_fixed = argc > 1 && strcmp(argv[1], "--expect-fixed") == 0;
    struct ps5_sig_raw r = { model_tdsignal, model_sigaction };
    struct ps5_sig_scratch sc = { m_map, m_unmap, 0 };
    char *tables = slurp("core/target/ps5/ps5_tables.c"), *start = slurp("core/proc/proc_start.c");
    int bind_null = 0, ep_start_propagates = 0, callers, err, sig = 0, bug, fixed_ok = 0;
    if (ps5_fw_bind_golden() != 0 ||
        posix_memalign((void **)&page, ps5_fw(PS5_FW_PS5_SIZE_SIG_PAGE),
                       2 * ps5_fw(PS5_FW_PS5_SIZE_SIG_PAGE)) != 0) {
        fprintf(stderr, "firmware golden table unavailable or scratch allocation failed\n");
        return 2;
    }

    if (!tables || !start) {
        printf("run from the repository root (core/target/ps5/ps5_tables.c, core/proc/proc_start.c not readable)\n");
        return 2;
    }
    bind_null = strstr(tables, "ps5_ad_signal_bind(b, 0);") != NULL;
    ep_start_propagates = strstr(start, "err = catch_all_signals(td);\n    if (err != 0)\n        return proc_start_failed(PS_SIGNALS, err);") != NULL;
    callers = set_scratch_callers();
    printf("scan: ps5_tables.c binds the signal adapter with scratch=NULL: %s; set_scratch callers outside the adapter: %d; ep_start propagates catch_all_signals errors: %s\n",
           bind_null ? "yes" : "no", callers, ep_start_propagates ? "yes" : "no");

    /* behaviour exactly as ps5_tables_build leaves the adapter */
    ps5_ad_signal_bind_raw(&r, bind_null ? NULL : &sc);
    if (callers > 0)
        ps5_ad_signal_set_scratch(&sc);
    raw_calls = 0;
    err = catch_all_signals((void *)0x1000, &sig);
    printf("catch_all_signals: err=%d (LKL_ENOSYS=%d) first failing signal=%d raw Sony body calls=%d (a full run is 124) scratch maps=%d\n", err, LKL_ENOSYS, sig, raw_calls, maps);

    bug = (err == LKL_ENOSYS && raw_calls == 0 && sig == 1);
    if (!expect_fixed) {
        if (bug && bind_null && callers == 0 && ep_start_propagates) {
            printf("BUG CONFIRMED (F1): the first kern_sigaction of the first endpoint start returns ENOSYS; ep_start fails with PS_SIGNALS before the Linux task is bound.\n");
            return 0;
        }
        printf("not reproduced: the finding no longer holds (run with --expect-fixed to assert the fix)\n");
        return 1;
    }
    fixed_ok = !bug && err == 0 && raw_calls == 124 && maps == unmaps;
    if (!(bind_null == 0 || callers > 0)) {
        printf("FIX MISSING: no scratch is supplied anywhere in core/\n");
        return 1;
    }
    /* with the fix the adapter in the real build must complete the loop: model it with the scratch supplied */
    if (!fixed_ok) {
        maps = unmaps = raw_calls = 0;
        ps5_ad_signal_set_scratch(&sc);
        err = catch_all_signals((void *)0x1000, &sig);
        fixed_ok = err == 0 && raw_calls == 124 && maps == 124 && unmaps == 124;
    }
    printf("%s\n", fixed_ok ? "FIXED: a scratch is supplied and all 124 registrations reach the Sony body" : "FIX INCOMPLETE");
    return fixed_ok ? 0 : 1;
}
