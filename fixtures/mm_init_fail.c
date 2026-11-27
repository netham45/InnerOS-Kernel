#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

/* Fork loop for a kernel built with -DLKL_MM_INIT_FAIL_TEST=N (mm_init() fails after init_new_context() on every Nth call by a task whose comm starts "mmf_"):
 * the task names itself "mmf_loop", forks ROUNDS times (children _exit(0)), and counts successes and ENOMEM failures.  usage: mm_init_fail [ROUNDS]
 * Exit 0 = every fork either succeeded or failed with ENOMEM, and at least one of each happened when N <= ROUNDS (a plain kernel: no failures, still 0). */
int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 400, ok = 0, enomem = 0, other = 0;

    prctl(PR_SET_NAME, "mmf_loop", 0, 0, 0);
    for (int i = 0; i < rounds; i++) {
        pid_t p = fork();

        if (p == 0)
            _exit(0);
        if (p < 0) {
            if (errno == ENOMEM) enomem++; else other++;
            continue;
        }
        int st;
        if (waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0) ok++; else other++;
    }
    printf("{\"fixture\":\"mm_init_fail\",\"rounds\":%d,\"ok\":%d,\"enomem\":%d,\"other\":%d}\n", rounds, ok, enomem, other);
    return other == 0 ? 0 : 1;
}
