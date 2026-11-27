#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

/* Process-lifecycle microbenchmark: N x (fork + child exit) [MODE 0] or N x (fork + exec TARGET + exit) [MODE 1], parent waits each.  The harness times the
 * whole run (lklctl spawn ... ; wait) from outside; the exit status is 0 only if every child ended 0.  usage: forkbench MODE N [TARGET]   */
int main(int argc, char **argv)
{
    int mode = argc > 1 ? atoi(argv[1]) : 0, n = argc > 2 ? atoi(argv[2]) : 1000, bad = 0;
    const char *target = argc > 3 ? argv[3] : "/mnt/fault_loop";

    for (int i = 0; i < n; i++) {
        pid_t p = fork();
        int st;

        if (p == 0) {
            if (mode == 1) { char *const a[] = { (char *)target, "0", NULL }; execv(target, a); _exit(127); }
            _exit(0);
        }
        if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 0) bad++;
    }
    return bad ? 1 : 0;
}
