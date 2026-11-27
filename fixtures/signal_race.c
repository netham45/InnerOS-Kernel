#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* K3/K4 regression: a Linux signal sent to a fork child immediately after fork(), i.e. possibly before the child's native
 * endpoint exists, must still be delivered to a child that only spins in user mode (no syscall, no fault).
 * The handler is installed before fork (inherited); the child spins; the parent kills it at once and expects exit status 7.
 * usage: signal_race [ITERATIONS] [kill|term]    prints one JSON line. */
static void handler(int sig) { (void)sig; _exit(7); }

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 200, delivered = 0, lost = 0, bad = 0;
    int sig = argc > 2 && !strcmp(argv[2], "term") ? SIGTERM : SIGUSR1;
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigaction(sig, &sa, NULL);
    for (int i = 0; i < n; i++) {
        pid_t c = fork();

        if (c < 0) { bad++; continue; }
        if (c == 0) {
            volatile unsigned long x = 0;
            for (;;) x++;                       /* user mode only: no syscall, no fault */
        }
        kill(c, sig);                           /* immediately: the child may not have started natively yet */
        int st = 0, waited = 0;
        for (int t = 0; t < 400; t++) {         /* up to 4 s */
            pid_t r = waitpid(c, &st, WNOHANG);
            if (r == c) { waited = 1; break; }
            struct timespec ts = { 0, 10 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
        if (!waited) { lost++; kill(c, SIGKILL); waitpid(c, &st, 0); continue; }
        if (WIFEXITED(st) && WEXITSTATUS(st) == 7) delivered++; else bad++;
    }
    printf("{\"fixture\":\"signal_race\",\"event\":\"done\",\"iterations\":%d,\"delivered\":%d,\"lost\":%d,\"bad\":%d,\"ok\":%s}\n",
        n, delivered, lost, bad, lost == 0 && bad == 0 ? "true" : "false");
    return lost || bad ? 1 : 0;
}
