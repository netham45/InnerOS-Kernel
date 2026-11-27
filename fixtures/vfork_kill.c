#define _GNU_SOURCE
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* K6 regression: the vfork PARENT is killed while its vfork CHILD is alive and has not exec'd.  The child stays inside the
 * vfork window (sleeping in the shared address space), so the parent is parked in the deferred vfork wait. */
int main(void)
{
    pid_t pid = vfork();

    if (pid == 0) {
        struct timespec ts = { 1000, 0 };

        for (;;)
            syscall(SYS_nanosleep, &ts, NULL);      /* never returns: no libc state touched in the vfork child */
    }
    printf("{\"fixture\":\"vfork_kill\",\"event\":\"parent_resumed\",\"child\":%d}\n", (int)pid);
    return 0;
}
