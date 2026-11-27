#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static unsigned base_calls, base_fail_op;
static long iface_test_sysarch(unsigned number, unsigned operation,
                               uint64_t *output)
{
    if (number != 165 || !output || operation == base_fail_op)
        return -1;
    if (operation == 0x80)
        *output = UINT64_C(0x00007fffabcdf020);
    else if (operation == 0x82)
        *output = UINT64_C(0x0000000000000018);
    else
        return -1;
    ++base_calls;
    return 0;
}
#define IFACE_WITNESS_SYSCALL iface_test_sysarch
#include "../ps5/iface/runtime_witness_user.h"

int main(void)
{
    sigset_t baseline, selected, before, observed;
    struct iface_runtime_witness_v1 record = {
        .magic = IFACE_WITNESS_MAGIC,
        .version = IFACE_WITNESS_VERSION,
        .size = sizeof(record),
        .index = 31,
        .token = 31u ^ 0x1face10a5eULL
    };
    int failed = 0;
    if (sigprocmask(SIG_SETMASK, NULL, &baseline) ||
        sigemptyset(&selected) || sigaddset(&selected, SIGUSR2) ||
        sigprocmask(SIG_SETMASK, &selected, NULL))
        return 1;
    if (iface_prepare_sigmask_witness(&record, &before)) {
        failed = 1;
        goto restore;
    }
    if (sigprocmask(SIG_SETMASK, NULL, &observed)) {
        fputs("witness mask query failed\n", stderr); failed = 1;
    }
    if (sigismember(&observed, SIGUSR1) != 1 ||
        sigismember(&observed, SIGUSR2) != 1 ||
        sigismember(&before, SIGUSR1) != 0 ||
        sigismember(&before, SIGUSR2) != 1) {
        fputs("witness did not set and preserve independent signals\n", stderr);
        failed = 1;
    }
    if (!(record.flags & IFACE_WITNESS_SIGMASK) || record.index != 31) {
        fputs("witness metadata mismatch\n", stderr); failed = 1;
    }
    if (memcmp(record.mask_before, &before, 8) ||
        memcmp(record.mask_installed, &observed, 8)) {
        fputs("witness kernel-visible mask words mismatch\n", stderr);
        failed = 1;
    }
    if (iface_restore_sigmask_witness(&before) ||
        sigprocmask(SIG_SETMASK, NULL, &observed) ||
        sigismember(&observed, SIGUSR1) != 0 ||
        sigismember(&observed, SIGUSR2) != 1) {
        fputs("witness restoration failed\n", stderr); failed = 1;
    }
restore:
    if (sigprocmask(SIG_SETMASK, &baseline, NULL))
        failed = 1;
    {
        struct iface_runtime_extra_v1 extra = {0};
        record.flags = 0;
        base_calls = 0;
        if (iface_prepare_base_witness(&record, &extra,
                IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE) ||
            base_calls != 2 ||
            (record.flags & (IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE)) !=
                (IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE) ||
            extra.user_fsbase != UINT64_C(0x00007fffabcdf020) ||
            extra.user_gsbase != UINT64_C(0x0000000000000018)) {
            fputs("base witness returned wrong independently queried values\n", stderr);
            failed = 1;
        }
        record.flags = 0;
        base_fail_op = 0x82;
        if (iface_prepare_base_witness(&record, &extra,
                IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE) != -1 ||
            (record.flags & (IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE))) {
            fputs("failed sysarch base query must not publish a witness\n", stderr);
            failed = 1;
        }
    }
    if (failed) {
        fputs("PS5 signal witness preparation or restoration failed\n", stderr);
        return 1;
    }
    puts("PS5 user signal witness and restoration PASS");
    return 0;
}
