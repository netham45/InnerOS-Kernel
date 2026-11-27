#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* K7 trace check: does a failing open, a fork+execve of /bin/true, a failing execve, a fork whose child dies of a NULL write (SIGSEGV) and a
 * clock_gettime, and prints what the guest itself saw so `lklctl trace` can be compared with it. */
int main(void)
{
    int open_errno = 0, exec_fail_errno = 0, st_true = -1, st_segv = -1;
    pid_t c1, c2, c3;
    struct timespec ts;
    int fd = open("/nonexistent/trace-probe", O_RDONLY);

    if (fd < 0) open_errno = errno;
    c1 = fork();
    if (c1 == 0) { execl("/bin/true", "true", (char *)NULL); _exit(127); }
    waitpid(c1, &st_true, 0);
    c3 = fork();
    if (c3 == 0) { execl("/nonexistent/exec-probe", "x", (char *)NULL); _exit(errno); }
    { int st; waitpid(c3, &st, 0); exec_fail_errno = WIFEXITED(st) ? WEXITSTATUS(st) : -1; }
    c2 = fork();
    if (c2 == 0) { signal(SIGSEGV, SIG_DFL); *(volatile int *)0 = 1; _exit(0); }
    waitpid(c2, &st_segv, 0);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    printf("{\"fixture\":\"trace_probe\",\"pid\":%d,\"open_errno\":%d,\"c_true\":%d,\"st_true\":%d,\"c_execfail\":%d,\"exec_fail_errno\":%d,\"c_segv\":%d,\"st_segv\":%d}\n",
        getpid(), open_errno, c1, st_true, c3, exec_fail_errno, c2, st_segv);
    return 0;
}
