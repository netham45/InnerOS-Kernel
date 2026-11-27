#define _GNU_SOURCE
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* K6 regression: posix_spawn (CLONE_VM|CLONE_VFORK) in a loop. A vfork child's exit (or exec) must release the parent
 * even though the zombie is only reaped by that same parent afterwards.
 * usage: vfork_loop [COUNT] [PROGRAM] [--exit]   (--exit: the child exits itself without exec: PROGRAM "/nonexistent") */
extern char **environ;

int main(int argc, char **argv)
{
    int count = argc > 1 ? atoi(argv[1]) : 1000;
    const char *prog = argc > 2 ? argv[2] : "/usr/bin/busybox";
    int fail = 0;

    for (int i = 0; i < count; i++) {
        pid_t pid;
        char *args[] = { (char *)prog, "true", NULL };
        int err = posix_spawn(&pid, prog, NULL, NULL, args, environ);
        int status = 0;

        if (err != 0) {
            /* posix_spawn reports a failing exec through the vfork child's exit: the parent must still wake up */
            if (fail < 3) printf("{\"fixture\":\"vfork_loop\",\"iteration\":%d,\"spawn_errno\":%d}\n", i, err);
            fail++;
            continue;
        }
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            fail++;
    }
    printf("{\"fixture\":\"vfork_loop\",\"event\":\"done\",\"count\":%d,\"failures\":%d,\"ok\":%s}\n", count, fail, fail ? "false" : "true");
    return fail ? 1 : 0;
}
