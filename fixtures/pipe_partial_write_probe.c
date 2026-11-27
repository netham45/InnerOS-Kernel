/* pipe_partial_write_probe: Wine's ntdll send_request() writev()s a request (header + data, up to hundreds of KiB) to a BLOCKING pipe and treats any short count as a fatal
 * protocol error ("wine client error: partial write 65536" = exactly one pipe buffer).  On Linux a blocking pipe write returns short only when a signal that is NOT blocked
 * interrupts it after some bytes were written; Wine blocks its signals around server calls.  This probe: a writer thread blocks SIGUSR1/SIGUSR2/SIGALRM/SIGCHLD/SIGIO/SIGHUP/SIGINT
 * (Wine's server_block_set) and writev()s big requests; a reader drains slowly (the pipe fills, the writer sleeps in pipe_write); a pinger thread sends the BLOCKED signals to the
 * writer (tgkill) at a high rate, like wineserver's SIGUSR1 APC/suspend kicks.  Any short writev is a parity bug.
 * usage: pipe_partial_write_probe [seconds=20] [pingers=1] [kib=256]  prints counts and PIPEPARTIAL_RESULT PASS|FAIL.   build: gcc -O2 -pthread -o pipe_partial_write_probe pipe_partial_write_probe.c */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
static int fds[2]; static atomic_int stop, rstop, wtid; static atomic_long writes, partials, errors, pings;
static size_t total;
static void noop(int s) { (void)s; }
static void *writer(void *a)
{
    (void)a; sigset_t set; sigemptyset(&set);
    int sigs[] = { SIGUSR1, SIGUSR2, SIGALRM, SIGCHLD, SIGIO, SIGHUP, SIGINT };
    for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) { sigaddset(&set, sigs[i]); signal(sigs[i], noop); }
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    atomic_store(&wtid, (int)syscall(SYS_gettid));
    char *hdr = calloc(1, 64), *data = calloc(1, total - 64);
    while (!atomic_load(&stop)) {
        struct iovec v[2] = { { hdr, 64 }, { data, total - 64 } };
        ssize_t r = writev(fds[1], v, 2);
        atomic_fetch_add(&writes, 1);
        if (r != (ssize_t)total) {
            if (r < 0) atomic_fetch_add(&errors, 1); else { atomic_fetch_add(&partials, 1); if (atomic_load(&partials) <= 3) fprintf(stderr, "PARTIAL writev returned %zd of %zu\n", r, total); }
            /* resynchronise the stream: write the rest so the reader keeps framing */
            if (r > 0) { size_t left = total - (size_t)r; char *rest = calloc(1, left); size_t off = 0; while (off < left) { ssize_t w = write(fds[1], rest + off, left - off); if (w > 0) off += (size_t)w; else if (w < 0 && errno != EINTR) break; } free(rest); }
        }
    }
    return NULL;
}
static void *reader(void *a)
{
    (void)a; char buf[4096];
    while (!atomic_load(&rstop)) { ssize_t r = read(fds[0], buf, sizeof buf); if (r <= 0) break; struct timespec ts = { 0, 60000 }; nanosleep(&ts, NULL); }
    return NULL;
}
static void *pinger(void *a)
{
    (void)a; while (!atomic_load(&wtid)) usleep(100);
    int sigs[] = { SIGUSR1, SIGUSR2, SIGALRM, SIGCHLD }; unsigned i = 0;
    while (!atomic_load(&stop)) { syscall(SYS_tgkill, getpid(), atomic_load(&wtid), sigs[i++ % 4]); atomic_fetch_add(&pings, 1); struct timespec ts = { 0, 50000 }; nanosleep(&ts, NULL); }
    return NULL;
}
int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 20, np = argc > 2 ? atoi(argv[2]) : 1; total = (argc > 3 ? atol(argv[3]) : 256) * 1024;
    signal(SIGPIPE, SIG_IGN);
    if (pipe(fds)) { perror("pipe"); return 2; }
    pthread_t w, r, p[4]; pthread_create(&w, NULL, writer, NULL); pthread_create(&r, NULL, reader, NULL);
    for (int i = 0; i < np && i < 4; i++) pthread_create(&p[i], NULL, pinger, NULL);
    sleep((unsigned)secs); atomic_store(&stop, 1);
    for (int i = 0; i < np && i < 4; i++) pthread_join(p[i], NULL);
    pthread_join(w, NULL); atomic_store(&rstop, 1); close(fds[1]); pthread_join(r, NULL);
    printf("writes=%ld partial=%ld errors=%ld blocked-signal pings=%ld total_bytes_per_write=%zu\n", (long)writes, (long)partials, (long)errors, (long)pings, total);
    printf("PIPEPARTIAL_RESULT %s\n", partials || errors ? "FAIL" : "PASS");
    return partials || errors ? 1 : 0;
}
