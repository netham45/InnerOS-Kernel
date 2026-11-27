#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "syscall_names.h"

#define MAX_ITERATIONS 32U
#define TARGET_NS UINT64_C(5000000)

struct skip_entry {
    unsigned int number;
    const char *reason;
};

/* These calls cannot be made harmless merely by supplying invalid handles,
 * pointers, lengths, or flags.  Everything else is issued with six -1
 * arguments, which selects an immediate validation/error path while still
 * crossing the Linux syscall boundary. */
static const struct skip_entry skips[] = {
    {15, "returns_through_forged_signal_frame"},       /* rt_sigreturn */
    {34, "blocks_until_signal"},                       /* pause */
    {56, "creates_process_or_thread"},                 /* clone */
    {57, "creates_process"},                           /* fork */
    {58, "creates_process_and_suspends_parent"},       /* vfork */
    {59, "replaces_process_image"},                    /* execve */
    {60, "terminates_process"},                        /* exit */
    {62, "signals_processes"},                         /* kill */
    {95, "changes_process_umask"},                     /* umask */
    {101, "controls_or_stops_processes"},              /* ptrace */
    {112, "changes_process_session"},                  /* setsid */
    {130, "blocks_until_signal"},                      /* rt_sigsuspend */
    {152, "changes_memory_lock_state"},                /* munlockall */
    {153, "hangs_up_controlling_terminal"},            /* vhangup */
    {155, "changes_root_mount"},                       /* pivot_root */
    {162, "global_filesystem_flush"},                  /* sync */
    {165, "changes_mount_table"},                      /* mount */
    {166, "changes_mount_table"},                      /* umount2 */
    {167, "changes_swap_configuration"},              /* swapon */
    {168, "changes_swap_configuration"},              /* swapoff */
    {169, "reboots_system"},                           /* reboot */
    {175, "loads_kernel_module"},                      /* init_module */
    {176, "removes_kernel_module"},                    /* delete_module */
    {200, "signals_thread"},                           /* tkill */
    {219, "restarts_interrupted_syscall"},             /* restart_syscall */
    {231, "terminates_process_group"},                 /* exit_group */
    {234, "signals_thread"},                           /* tgkill */
    {246, "replaces_running_kernel"},                  /* kexec_load */
    {272, "changes_namespaces"},                       /* unshare */
    {308, "changes_namespace"},                        /* setns */
    {313, "loads_kernel_module"},                      /* finit_module */
    {320, "replaces_running_kernel"},                  /* kexec_file_load */
    {322, "replaces_process_image"},                   /* execveat */
    {424, "signals_process_via_pidfd"},                /* pidfd_send_signal */
    {429, "changes_mount_table"},                      /* move_mount */
    {431, "changes_mount_configuration"},              /* fsconfig */
    {432, "creates_mount"},                            /* fsmount */
    {435, "creates_process_or_thread"},                /* clone3 */
    {442, "changes_mount_attributes"},                 /* mount_setattr */
    {446, "irreversibly_restricts_process"},           /* landlock_restrict_self */
};

static uint64_t
nanoseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &now) != 0)
        abort();
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) +
        (uint64_t)now.tv_nsec;
}

static const char *
skip_reason(unsigned int number)
{
    for (size_t i = 0; i < sizeof(skips) / sizeof(skips[0]); i++)
        if (skips[i].number == number)
            return skips[i].reason;
    return NULL;
}

static long
invoke(unsigned int number)
{
    /* inotify_init(2) ignores arguments and creates an fd.  At most 32 are
     * retained; process exit releases them without contaminating close(2)
     * timing under the benchmark comm. */
    if (number == 253)
        return syscall(number);
    /* IPC lookup without IPC_CREAT cannot allocate persistent objects. */
    if (number == 29 || number == 64)
        return syscall(number, -1L, 0L, 0L);
    if (number == 68)
        return syscall(number, -1L, 0L);
    /* alarm(-1) would arm a timer; alarm(0) is the harmless disarm/query. */
    if (number == 37)
        return syscall(number, 0L);
    /* set_tid_address(-1) would leave a bad clear_child_tid pointer. */
    if (number == 218)
        return syscall(number, NULL);
    return syscall(number, -1L, -1L, -1L, -1L, -1L, -1L);
}

int
main(void)
{
    static uint64_t sums[SYSCALL_MAX + 1];
    static uint64_t minima[SYSCALL_MAX + 1];
    static unsigned int iteration_counts[SYSCALL_MAX + 1];
    static int result_errnos[SYSCALL_MAX + 1];

    (void)prctl(PR_SET_NAME, "sweep-setup", 0L, 0L, 0L);
    FILE *out = fopen("/dev/kmsg", "we");
    if (out == NULL)
        out = stdout;
    setvbuf(out, NULL, _IOLBF, 0);
    (void)prctl(PR_SET_NAME, "ps5-syscall-sw", 0L, 0L, 0L);

    const uint64_t total_start = nanoseconds();
    unsigned int measured = 0;
    unsigned int skipped = 0;
    for (unsigned int number = 0; number <= SYSCALL_MAX; number++) {
        if (skip_reason(number) != NULL) {
            skipped++;
            continue;
        }

        uint64_t sum = 0;
        uint64_t minimum = UINT64_MAX;
        unsigned int iterations = 0;
        int result_errno = 0;
        do {
            errno = 0;
            uint64_t before = nanoseconds();
            long result = invoke(number);
            uint64_t elapsed = nanoseconds() - before;
            if (elapsed < minimum)
                minimum = elapsed;
            sum += elapsed;
            iterations++;
            result_errno = result == -1 ? errno : 0;
        } while (iterations < MAX_ITERATIONS && sum < TARGET_NS);

        sums[number] = sum;
        minima[number] = minimum;
        iteration_counts[number] = iterations;
        result_errnos[number] = result_errno;
        measured++;
    }
    const uint64_t total_elapsed = nanoseconds() - total_start;

    /* Keep setup and logging syscalls out of the benchmark comm aggregates. */
    (void)prctl(PR_SET_NAME, "sweep-log", 0L, 0L, 0L);
    for (unsigned int number = 0; number <= SYSCALL_MAX; number++) {
        const char *name = syscall_names[number] != NULL ?
            syscall_names[number] : "unused";
        const char *reason = skip_reason(number);
        if (reason != NULL) {
            fprintf(out, "sweep_skip nr=%u name=%s reason=%s\n",
                number, name, reason);
            continue;
        }
        fprintf(out, "sweep nr=%u name=%s iters=%u ns_per_op=%" PRIu64
            " min_ns=%" PRIu64 " ret=%d\n", number, name,
            iteration_counts[number], sums[number] / iteration_counts[number],
            minima[number], result_errnos[number]);
    }
    fprintf(out, "sweep_total max_nr=%u measured=%u skipped=%u elapsed_ns=%"
        PRIu64 "\n", SYSCALL_MAX, measured, skipped, total_elapsed);
    if (out != stdout)
        fclose(out);
    return 0;
}
